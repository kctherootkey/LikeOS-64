/* The real programs against the kernel's wireless stack (host/test-wifi.sh
 * wpa): wpa_supplicant 2.12 and hostapd 2.12 with libnl 3.12, built from
 * the ports' sources (ports/hostap-2.12, ports/libnl-3.12.0) with the
 * ports' configurations, run unmodified -- their own main(), event loop,
 * nl80211 driver, libnl message parsing -- against the real af_netlink,
 * generic netlink, rtnetlink, nl80211, cfg80211, net80211 and hwsim code
 * (host/wifi/test_wpa_k.c, hsock.c, wpa_shim.c).
 *
 * hostapd runs an access point on radio 0; wpa_supplicant is started on
 * radio 1 exactly as netmgrd starts it (user/sbin/netmgrd/wifi.c: the
 * same command line and configuration) and driven over its control
 * interface the way netmgrd and wpa_cli drive it:
 *   wpa-init     the supplicant comes up: its control socket appears,
 *                ATTACH and PING answer (netmgrd's readiness)
 *   wpa-scan     SCAN, CTRL-EVENT-SCAN-RESULTS, the AP in SCAN_RESULTS;
 *                netmgrd's way: the event through its parser, the table
 *                through "BSS RANGE=" chunks and its parser, the AP with
 *                its security class (what the taskbar's list shows)
 *   wpa-psk      WPA2-PSK as netmgrd adds a network (SSID and PMK in hex),
 *                SELECT_NETWORK, CTRL-EVENT-CONNECTED, wpa_state=COMPLETED,
 *                the station associated, authorized and keyed at the AP,
 *                data through the keys both ways
 *   wpa-sae      WPA3-SAE (sae_password, PMF required), the same checks
 *   wpa-cli      a second client as wpa_cli connects (its own socket
 *                name), STATUS and SIGNAL_POLL
 *   iw           iw 6.17 (ports/iw-6.17): dev, phy <phy> channels (the
 *                name through /sys/class/ieee80211/<phy>/index), phy info,
 *                reg get, scan dump, link, station dump
 *   wpa-stop     TERMINATE: both programs leave their main() with 0
 * A program that waits for an answer the kernel never sends stops the run
 * with what it asked last (wpa_shim.c).
 *
 * Copyright (C) 2026 The LikeOS Project */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <getopt.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <openssl/evp.h>

#include "wpa_shim.h"
#include "wpaparse.h" /* netmgrd's parsers (user/sbin/netmgrd) */
#include "netmgr/proto.h"

int k_twpa_boot(char names[2][16]);
int k_twpa_ap_station_state(void);
uint64_t k_twpa_rx_count(int i);
int k_twpa_send_eth(int from, int len);
int k_twpa_warnings(void);
int k_twpa_cb_mark(void);
int k_twpa_cb_check(void);
extern unsigned long long k_hs_hangs;

static const char *g_dir;
static char g_if[2][16];
static int g_fail, g_pass;
static const char *SSID = "LikeOS-hwsim";
static const char *PASS = "correct horse battery";

#define CHECK(c, ...)                                                   \
	do {                                                            \
		if (!(c)) {                                             \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);                   \
			fprintf(stderr, "\n");                          \
			return 1;                                       \
		}                                                       \
	} while (0)

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void path_of(char *out, size_t cap, const char *fmt, ...)
{
	va_list ap;
	int n = snprintf(out, cap, "%s/", g_dir);

	va_start(ap, fmt);
	vsnprintf(out + n, cap - (size_t)n, fmt, ap);
	va_end(ap);
}

static int write_file(const char *name, const char *text)
{
	char p[512];
	FILE *f;

	path_of(p, sizeof(p), "%s", name);
	f = fopen(p, "w");
	if (!f)
		return -1;
	fputs(text, f);
	fclose(f);
	return 0;
}

/* ---- the programs ---- */

struct prog {
	const char *name;
	void *dl;
	int (*main)(int, char **);
	int argc;
	char *argv[16];
	pthread_t th;
	volatile int done;
	int rc;
};

static void *prog_thread(void *arg)
{
	struct prog *p = arg;

	shim_set_program(p->name);
	/* getopt()'s position is the C library's, shared by both programs
	 * (one process here): each main() starts its parsing afresh */
	optind = 1;
	p->rc = p->main(p->argc, p->argv);
	__atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static int prog_start(struct prog *p, const char *so)
{
	p->dl = dlopen(so, RTLD_NOW | RTLD_LOCAL);
	if (!p->dl) {
		fprintf(stderr, "dlopen %s: %s\n", so, dlerror());
		return -1;
	}
	p->main = (int (*)(int, char **))dlsym(p->dl, "main");
	if (!p->main)
		return -1;
	return pthread_create(&p->th, NULL, prog_thread, p);
}

static void dump_log(const char *name, int lines)
{
	char p[512], cmd[700];

	path_of(p, sizeof(p), "%s", name);
	snprintf(cmd, sizeof(cmd), "tail -n %d '%s' >&2", lines, p);
	if (system(cmd) < 0)
		perror("system");
}

/* ---- control interface clients (netmgrd's and wpa_cli's way) ---- */

struct ctrl {
	int fd;
	char local[108];
};

static int ctrl_open(struct ctrl *c, const char *server, const char *local)
{
	struct sockaddr_un a, d;

	memset(&a, 0, sizeof(a));
	memset(&d, 0, sizeof(d));
	a.sun_family = d.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", local);
	snprintf(d.sun_path, sizeof(d.sun_path), "%s", server);
	snprintf(c->local, sizeof(c->local), "%s", local);
	c->fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (c->fd < 0)
		return -1;
	unlink(local);
	if (bind(c->fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    connect(c->fd, (struct sockaddr *)&d, sizeof(d)) < 0) {
		close(c->fd);
		unlink(local);
		c->fd = -1;
		return -1;
	}
	return 0;
}

static void ctrl_close(struct ctrl *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		unlink(c->local);
		c->fd = -1;
	}
}

/* A request and its reply (events skipped), within `ms'. */
static int ctrl_req(struct ctrl *c, const char *cmd, char *rep, size_t cap,
		    int ms)
{
	uint64_t end = now_ms() + (uint64_t)ms;

	if (send(c->fd, cmd, strlen(cmd), 0) < 0)
		return -errno;
	for (;;) {
		struct pollfd p = { .fd = c->fd, .events = POLLIN };
		uint64_t t = now_ms();
		ssize_t n;

		if (t >= end)
			return -ETIMEDOUT;
		if (poll(&p, 1, (int)(end - t)) <= 0)
			continue;
		n = recv(c->fd, rep, cap - 1, 0);
		if (n < 0)
			return -errno;
		rep[n] = 0;
		if (n > 0 && rep[0] == '<')
			continue;
		return (int)n;
	}
}

/* Wait for an event starting with `ev' on an attached socket. */
static int ctrl_wait_event(struct ctrl *c, const char *ev, char *out,
			   size_t cap, int ms)
{
	uint64_t end = now_ms() + (uint64_t)ms;
	char buf[4096];

	for (;;) {
		struct pollfd p = { .fd = c->fd, .events = POLLIN };
		uint64_t t = now_ms();
		ssize_t n;

		if (t >= end)
			return -ETIMEDOUT;
		if (poll(&p, 1, (int)(end - t)) <= 0)
			continue;
		n = recv(c->fd, buf, sizeof(buf) - 1, 0);
		if (n <= 0)
			continue;
		buf[n] = 0;
		/* "<N>EVENT ..." */
		{
			const char *m = buf[0] == '<' ? strchr(buf, '>') : NULL;

			m = m ? m + 1 : buf;
			if (!strncmp(m, ev, strlen(ev))) {
				/* the whole message, "<N>" level included,
				 * as netmgrd's parser takes it */
				if (out)
					snprintf(out, cap, "%s", buf);
				return 0;
			}
		}
	}
}

static int ok(const char *rep)
{
	return !strncmp(rep, "OK", 2);
}

/* ---- the test ---- */

static struct prog g_hapd = { .name = "hostapd" };
static struct prog g_wpa = { .name = "wpa_supplicant" };
static struct ctrl g_cmd = { -1, "" }, g_mon = { -1, "" };
static char g_wpa_sock[256];

static int wait_path(const char *p, int ms, struct prog *pr)
{
	uint64_t end = now_ms() + (uint64_t)ms;
	struct stat st;

	while (now_ms() < end) {
		if (!stat(p, &st))
			return 0;
		if (pr && __atomic_load_n(&pr->done, __ATOMIC_ACQUIRE))
			return -1;
		usleep(20000);
	}
	return -1;
}

static int t_hostapd(const char *hapd_so)
{
	char conf[1024], p[256], rep[2048];
	struct ctrl c = { -1, "" };
	uint64_t end;

	snprintf(conf, sizeof(conf),
		 "interface=%s\ndriver=nl80211\nctrl_interface=%s/hostapd\n"
		 "ssid=%s\nhw_mode=g\nchannel=6\nieee80211n=1\n"
		 "wpa=2\nwpa_key_mgmt=WPA-PSK SAE\nrsn_pairwise=CCMP\n"
		 "wpa_passphrase=%s\nsae_password=%s\nieee80211w=1\n"
		 "sae_pwe=2\n",
		 g_if[0], g_dir, SSID, PASS, PASS);
	CHECK(!write_file("hostapd.conf", conf), "hostapd.conf");
	path_of(p, sizeof(p), "hostapd.conf");
	g_hapd.argc = 0;
	g_hapd.argv[g_hapd.argc++] = "hostapd";
	g_hapd.argv[g_hapd.argc++] = "-dd";
	g_hapd.argv[g_hapd.argc++] = "-f";
	g_hapd.argv[g_hapd.argc++] = strdup(strcat(strcpy(rep, g_dir), "/hostapd.log"));
	g_hapd.argv[g_hapd.argc++] = strdup(p);
	g_hapd.argv[g_hapd.argc] = NULL;
	CHECK(!prog_start(&g_hapd, hapd_so), "hostapd does not load");
	snprintf(p, sizeof(p), "%s/hostapd/%s", g_dir, g_if[0]);
	if (wait_path(p, 15000, &g_hapd)) {
		dump_log("hostapd.log", 60);
		CHECK(0, "hostapd's control socket %s never appeared (%s)", p,
		      g_hapd.done ? "hostapd exited" : "hostapd hangs");
	}
	path_of(rep, sizeof(rep), "hapd-test");
	CHECK(!ctrl_open(&c, p, rep), "hostapd control socket: %s",
	      strerror(errno));
	end = now_ms() + 15000;
	for (;;) {
		int n = ctrl_req(&c, "STATUS", rep, sizeof(rep), 3000);

		if (n > 0 && strstr(rep, "state=ENABLED"))
			break;
		if (now_ms() > end) {
			dump_log("hostapd.log", 60);
			ctrl_close(&c);
			CHECK(0, "the access point never got enabled: %s", rep);
		}
		usleep(100000);
	}
	ctrl_close(&c);
	return 0;
}

static int t_init(const char *wpa_so)
{
	char p[256], conf[512], rep[256], lg[300];
	uint64_t t0;
	int n;

	/* netmgrd's configuration (wifi.c write_config) */
	snprintf(conf, sizeof(conf),
		 "# Written by netmgrd at every start of the supplicant;\n"
		 "ctrl_interface=%s/wpa_supplicant\n"
		 "update_config=0\nap_scan=1\nsae_pwe=2\nfast_reauth=1\n",
		 g_dir);
	CHECK(!write_file("wpa_supplicant-wlan.conf", conf), "conf");
	path_of(p, sizeof(p), "wpa_supplicant-wlan.conf");
	path_of(lg, sizeof(lg), "wpa_supplicant.log");
	g_wpa.argc = 0;
	g_wpa.argv[g_wpa.argc++] = "wpa_supplicant";
	g_wpa.argv[g_wpa.argc++] = "-i";
	g_wpa.argv[g_wpa.argc++] = g_if[1];
	g_wpa.argv[g_wpa.argc++] = "-D";
	g_wpa.argv[g_wpa.argc++] = "nl80211";
	g_wpa.argv[g_wpa.argc++] = "-c";
	g_wpa.argv[g_wpa.argc++] = strdup(p);
	g_wpa.argv[g_wpa.argc++] = "-dd";
	g_wpa.argv[g_wpa.argc++] = "-f";
	g_wpa.argv[g_wpa.argc++] = strdup(lg);
	g_wpa.argv[g_wpa.argc] = NULL;
	t0 = now_ms();
	CHECK(!prog_start(&g_wpa, wpa_so), "wpa_supplicant does not load");
	snprintf(g_wpa_sock, sizeof(g_wpa_sock), "%s/wpa_supplicant/%s", g_dir,
		 g_if[1]);
	/* netmgrd gives it SUPP_ATTACH_MS (10 s) */
	if (wait_path(g_wpa_sock, 10000, &g_wpa)) {
		dump_log("wpa_supplicant.log", 80);
		CHECK(0, "the supplicant's control socket never appeared (%s)",
		      g_wpa.done ? "it exited" : "it hangs");
	}
	fprintf(stderr, "  control socket after %llu ms\n",
		(unsigned long long)(now_ms() - t0));
	path_of(p, sizeof(p), "wpa-%s-m", g_if[1]);
	CHECK(!ctrl_open(&g_mon, g_wpa_sock, p), "monitor socket: %s",
	      strerror(errno));
	n = ctrl_req(&g_mon, "ATTACH", rep, sizeof(rep), 3000);
	CHECK(n > 0 && ok(rep), "ATTACH: %d %s", n, rep);
	path_of(p, sizeof(p), "wpa-%s-c", g_if[1]);
	CHECK(!ctrl_open(&g_cmd, g_wpa_sock, p), "command socket");
	n = ctrl_req(&g_cmd, "PING", rep, sizeof(rep), 3000);
	CHECK(n > 0 && !strncmp(rep, "PONG", 4), "PING: %d %s", n, rep);
	n = ctrl_req(&g_cmd, "REMOVE_NETWORK all", rep, sizeof(rep), 3000);
	CHECK(n > 0 && ok(rep), "REMOVE_NETWORK all: %s", rep);
	return 0;
}

static int netmgrd_scan_table(void);

static int t_scan(void)
{
	char rep[8192];
	int n;

	for (int tries = 0; tries < 3; tries++) {
		n = ctrl_req(&g_cmd, "SCAN", rep, sizeof(rep), 3000);
		CHECK(n > 0, "SCAN: %d", n);
		if (ok(rep))
			break;
		usleep(500000);
	}
	CHECK(ok(rep), "SCAN: %s", rep);
	{
		char ev[512];
		struct wpa_event pe;

		if (ctrl_wait_event(&g_mon, "CTRL-EVENT-SCAN-RESULTS", ev,
				    sizeof(ev), 20000)) {
			dump_log("wpa_supplicant.log", 60);
			CHECK(0, "no CTRL-EVENT-SCAN-RESULTS");
		}
		CHECK(!wpa_parse_event(ev, strlen(ev), &pe) &&
			      pe.type == WPA_EV_SCAN_RESULTS,
		      "netmgrd's parser on \"%s\"", ev);
	}
	n = ctrl_req(&g_cmd, "SCAN_RESULTS", rep, sizeof(rep), 3000);
	CHECK(n > 0 && strstr(rep, SSID), "the AP is not in SCAN_RESULTS:\n%s",
	      rep);
	fprintf(stderr, "  %s", strchr(rep, '\n') ? strchr(rep, '\n') + 1 : rep);
	return netmgrd_scan_table();
}


/* The scan table as netmgrd fetches it (wifi.c fetch_scan): "BSS RANGE="
 * chunks parsed by its own parser, until the end marker. */
static int netmgrd_scan_table(void)
{
	static char rep[8192];
	static struct wpa_bss list[64];
	int n = 0, next = 0, end = 0, rounds = 0, found = 0;

	while (!end && n < 64 && rounds++ < 64) {
		char cmd[64];
		int r, last = next - 1;

		snprintf(cmd, sizeof(cmd), "BSS RANGE=%d- MASK=" WPA_BSS_MASK,
			 next);
		r = ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000);
		CHECK(r >= 0, "%s: %d", cmd, r);
		if (r == 0)
			break;
		CHECK(strncmp(rep, "FAIL", 4) && strncmp(rep, "UNKNOWN", 7),
		      "%s: %s", cmd, rep);
		n += wpa_parse_bss_chunk(rep, (size_t)r, list + n, 64 - n,
					 &last, &end);
		if (last < next)
			break;
		next = last + 1;
	}
	for (int k = 0; k < n; k++)
		if (list[k].ssid_len == (int)strlen(SSID) &&
		    !memcmp(list[k].ssid, SSID, strlen(SSID))) {
			found = 1;
			CHECK(!strcmp(list[k].security, NMP_SEC_WPA2_WPA3),
			      "the AP's security as netmgrd sees it: %s",
			      list[k].security);
			CHECK(list[k].freq == 2437 && list[k].level < 0,
			      "freq %d level %d", list[k].freq, list[k].level);
		}
	CHECK(found, "the AP is not in netmgrd's scan table (%d entries)", n);
	return 0;
}

static void hex(char *out, const unsigned char *in, size_t n)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", in[i]);
}

/* A network as netmgrd adds it: id or -1. */
static int add_network(int sae)
{
	char rep[256], cmd[512], h[256];
	unsigned char pmk[32];
	int id;

	if (ctrl_req(&g_cmd, "ADD_NETWORK", rep, sizeof(rep), 3000) <= 0)
		return -1;
	id = atoi(rep);
	hex(h, (const unsigned char *)SSID, strlen(SSID));
	snprintf(cmd, sizeof(cmd), "SET_NETWORK %d ssid %s", id, h);
	if (ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) <= 0 || !ok(rep))
		return -1;
	if (sae) {
		hex(h, (const unsigned char *)PASS, strlen(PASS));
		snprintf(cmd, sizeof(cmd), "SET_NETWORK %d key_mgmt SAE", id);
		if (ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) <= 0 || !ok(rep))
			return -1;
		snprintf(cmd, sizeof(cmd), "SET_NETWORK %d sae_password \"%s\"",
			 id, PASS);
		if (ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) <= 0 || !ok(rep))
			return -1;
		snprintf(cmd, sizeof(cmd), "SET_NETWORK %d ieee80211w 2", id);
	} else {
		if (!PKCS5_PBKDF2_HMAC_SHA1(PASS, (int)strlen(PASS),
					    (const unsigned char *)SSID,
					    (int)strlen(SSID), 4096,
					    sizeof(pmk), pmk))
			return -1;
		hex(h, pmk, sizeof(pmk));
		snprintf(cmd, sizeof(cmd), "SET_NETWORK %d key_mgmt WPA-PSK", id);
		if (ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) <= 0 || !ok(rep))
			return -1;
		snprintf(cmd, sizeof(cmd), "SET_NETWORK %d psk %s", id, h);
	}
	if (ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) <= 0 || !ok(rep))
		return -1;
	return id;
}

static int connect_and_check(int sae)
{
	char rep[2048], cmd[64];
	uint64_t rx0;
	int id, st = 0;

	id = add_network(sae);
	CHECK(id >= 0, "adding the network");
	k_twpa_cb_mark();
	snprintf(cmd, sizeof(cmd), "SELECT_NETWORK %d", id);
	CHECK(ctrl_req(&g_cmd, cmd, rep, sizeof(rep), 3000) > 0 && ok(rep),
	      "SELECT_NETWORK: %s", rep);
	if (ctrl_wait_event(&g_mon, "CTRL-EVENT-CONNECTED", rep, sizeof(rep),
			    30000)) {
		dump_log("wpa_supplicant.log", 120);
		dump_log("hostapd.log", 60);
		CHECK(0, "no CTRL-EVENT-CONNECTED (%s)", sae ? "SAE" : "PSK");
	}
	{
		struct wpa_event pe;

		CHECK(!wpa_parse_event(rep, strlen(rep), &pe) &&
			      pe.type == WPA_EV_CONNECTED,
		      "netmgrd's parser on \"%s\"", rep);
	}
	{
		int n = ctrl_req(&g_cmd, "STATUS", rep, sizeof(rep), 3000);
		struct wpa_status st;

		CHECK(n > 0 && strstr(rep, "wpa_state=COMPLETED"), "STATUS: %s",
		      rep);
		CHECK(!wpa_parse_status(rep, (size_t)n, &st) &&
			      !strcmp(st.state, "COMPLETED") &&
			      st.ssid_len == (int)strlen(SSID) && st.have_bssid,
		      "netmgrd's STATUS parser: %s", rep);
	}
	CHECK(strstr(rep, sae ? "key_mgmt=SAE" : "key_mgmt=WPA2-PSK"),
	      "STATUS key_mgmt: %s", rep);
	/* the client's driver calls in the original stack's order: EDCA
	 * parameters before the channel, the link's BSSID, basic rates and
	 * beacon interval set when it got it, the AP's station, the
	 * authentication and association */
	CHECK(!k_twpa_cb_check(), "the client driver's calls (%s)",
	      sae ? "SAE" : "PSK");
	for (int i = 0; i < 100 && (st = k_twpa_ap_station_state()) != 7; i++)
		usleep(20000);
	CHECK(st == 7, "the station at the AP: state %d (want associated, "
		       "authorized, keyed)", st);
	rx0 = k_twpa_rx_count(0);
	CHECK(!k_twpa_send_eth(1, 300), "client transmit");
	for (int i = 0; i < 100 && k_twpa_rx_count(0) == rx0; i++)
		usleep(10000);
	CHECK(k_twpa_rx_count(0) > rx0, "a data frame from the client never "
					"reached the AP's stack");
	rx0 = k_twpa_rx_count(1);
	CHECK(!k_twpa_send_eth(0, 300), "AP transmit");
	for (int i = 0; i < 100 && k_twpa_rx_count(1) == rx0; i++)
		usleep(10000);
	CHECK(k_twpa_rx_count(1) > rx0, "a data frame from the AP never "
					"reached the client's stack");
	return 0;
}

static int t_psk(void)
{
	return connect_and_check(0);
}

static int t_sae(void)
{
	char rep[256];

	CHECK(ctrl_req(&g_cmd, "DISCONNECT", rep, sizeof(rep), 3000) > 0 &&
		      ok(rep),
	      "DISCONNECT: %s", rep);
	(void)ctrl_wait_event(&g_mon, "CTRL-EVENT-DISCONNECTED", NULL, 0, 5000);
	CHECK(ctrl_req(&g_cmd, "REMOVE_NETWORK all", rep, sizeof(rep), 3000) > 0 &&
		      ok(rep),
	      "REMOVE_NETWORK: %s", rep);
	return connect_and_check(1);
}

static int t_cli(void)
{
	struct ctrl c = { -1, "" };
	char local[256], rep[2048];

	/* wpa_cli's client socket: CONFIG_CTRL_IFACE_CLIENT_DIR/
	 * wpa_ctrl_<pid>-<n> */
	path_of(local, sizeof(local), "wpa_ctrl_%d-1", (int)getpid());
	CHECK(!ctrl_open(&c, g_wpa_sock, local), "wpa_cli socket: %s",
	      strerror(errno));
	CHECK(ctrl_req(&c, "STATUS", rep, sizeof(rep), 3000) > 0 &&
		      strstr(rep, "wpa_state=COMPLETED"),
	      "STATUS: %s", rep);
	CHECK(ctrl_req(&c, "SIGNAL_POLL", rep, sizeof(rep), 3000) > 0 &&
		      strstr(rep, "RSSI="),
	      "SIGNAL_POLL: %s", rep);
	ctrl_close(&c);
	return 0;
}

/* iw 6.17 (ports/iw-6.17) as a user runs it: the interface list, a
 * wiphy's channels (its name turned into an index through
 * /sys/class/ieee80211/<phy>/index), the regulatory domain, the scan
 * table, the link and the station of a connected client.  Each command's
 * output is checked for what it must show. */
static const char *g_iw_so;

static int iw_run(char *out, size_t cap, ...)
{
	static void *dl;
	static int (*iw_main)(int, char **);
	char *argv[16], path[512];
	va_list ap;
	int argc = 0, rc, saved, fd;
	FILE *f;
	size_t n;

	if (!dl) {
		dl = dlopen(g_iw_so, RTLD_NOW | RTLD_LOCAL);
		if (!dl) {
			fprintf(stderr, "dlopen %s: %s\n", g_iw_so, dlerror());
			return -1000;
		}
		iw_main = (int (*)(int, char **))dlsym(dl, "main");
		if (!iw_main)
			return -1001;
	}
	argv[argc++] = "iw";
	va_start(ap, cap);
	for (char *a; argc < 15 && (a = va_arg(ap, char *));)
		argv[argc++] = a;
	va_end(ap);
	argv[argc] = NULL;
	path_of(path, sizeof(path), "iw.out");
	fflush(stdout);
	saved = dup(1);
	fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (saved < 0 || fd < 0)
		return -1002;
	dup2(fd, 1);
	close(fd);
	optind = 1;
	shim_set_program("iw");
	rc = iw_main(argc, argv);
	shim_set_program("test");
	fflush(stdout);
	dup2(saved, 1);
	close(saved);
	f = fopen(path, "r");
	n = f ? fread(out, 1, cap - 1, f) : 0;
	if (f)
		fclose(f);
	out[n] = 0;
	return rc;
}

static int t_iw(void)
{
	static char out[65536];
	char phy[16];
	int rc;

	rc = iw_run(out, sizeof(out), "dev", NULL);
	CHECK(rc == 0 && strstr(out, g_if[0]) && strstr(out, g_if[1]) &&
		      strstr(out, "type managed") && strstr(out, "type AP"),
	      "iw dev: %d\n%s", rc, out);
	{
		/* the client's wiphy name, from "phy#N" above its interface */
		const char *p = strstr(out, g_if[1]);
		const char *h = p;

		while (h > out && strncmp(h, "phy#", 4))
			h--;
		CHECK(!strncmp(h, "phy#", 4), "no phy# before %s", g_if[1]);
		snprintf(phy, sizeof(phy), "phy%d", atoi(h + 4));
	}
	rc = iw_run(out, sizeof(out), "phy", phy, "channels", NULL);
	CHECK(rc == 0 && strstr(out, "2437 MHz [6]"),
	      "iw phy %s channels: %d\n%.2000s", phy, rc, out);
	rc = iw_run(out, sizeof(out), "phy", phy, "info", NULL);
	CHECK(rc == 0 && strstr(out, "Supported interface modes") &&
		      strstr(out, "Supported commands"),
	      "iw phy %s info: %d\n%.2000s", phy, rc, out);
	rc = iw_run(out, sizeof(out), "reg", "get", NULL);
	CHECK(rc == 0 && strstr(out, "country"), "iw reg get: %d\n%s", rc, out);
	rc = iw_run(out, sizeof(out), "dev", g_if[1], "scan", "dump", NULL);
	CHECK(rc == 0 && strstr(out, SSID), "iw scan dump: %d\n%.2000s", rc,
	      out);
	rc = iw_run(out, sizeof(out), "dev", g_if[1], "link", NULL);
	CHECK(rc == 0 && strstr(out, "Connected to") && strstr(out, SSID),
	      "iw link: %d\n%s", rc, out);
	rc = iw_run(out, sizeof(out), "dev", g_if[1], "station", "dump", NULL);
	CHECK(rc == 0 && strstr(out, "Station") && strstr(out, "authorized:\tyes"),
	      "iw station dump: %d\n%s", rc, out);
	rc = iw_run(out, sizeof(out), "phy", "nophy", "channels", NULL);
	CHECK(rc != 0, "iw phy nophy: %d", rc);
	return 0;
}

static int stop_prog(struct prog *p, const char *sock, const char *local)
{
	struct ctrl c = { -1, "" };
	char rep[64], l[256];
	uint64_t end;

	path_of(l, sizeof(l), "%s", local);
	if (!ctrl_open(&c, sock, l)) {
		(void)ctrl_req(&c, "TERMINATE", rep, sizeof(rep), 3000);
		ctrl_close(&c);
	}
	end = now_ms() + 10000;
	while (!__atomic_load_n(&p->done, __ATOMIC_ACQUIRE) && now_ms() < end)
		usleep(20000);
	CHECK(p->done, "%s does not terminate", p->name);
	pthread_join(p->th, NULL);
	CHECK(p->rc == 0, "%s left main() with %d", p->name, p->rc);
	return 0;
}

static int t_stop(void)
{
	char p[256];

	ctrl_close(&g_cmd);
	ctrl_close(&g_mon);
	if (stop_prog(&g_wpa, g_wpa_sock, "stop-wpa"))
		return 1;
	snprintf(p, sizeof(p), "%s/hostapd/%s", g_dir, g_if[0]);
	return stop_prog(&g_hapd, p, "stop-hapd");
}

static void run(const char *name, int (*fn)(void), int *stop)
{
	int w0 = k_twpa_warnings();
	uint64_t t0 = now_ms();

	if (*stop)
		return;
	fprintf(stderr, "RUN  %s\n", name);
	if (fn() || k_twpa_warnings() != w0) {
		fprintf(stderr, "FAIL %s%s\n", name,
			k_twpa_warnings() != w0 ? " (kernel warnings)" : "");
		g_fail++;
		*stop = 1;
		return;
	}
	g_pass++;
	fprintf(stderr, "PASS %s (%llu ms)\n", name,
		(unsigned long long)(now_ms() - t0));
}

static const char *g_hapd_so, *g_wpa_so;
static int t_hapd(void)
{
	return t_hostapd(g_hapd_so);
}
static int t_wpa_init(void)
{
	return t_init(g_wpa_so);
}

int main(int argc, char **argv)
{
	int stop = 0, r;

	if (argc < 4) {
		fprintf(stderr,
			"usage: %s DIR hostapd.so wpa_supplicant.so [iw.so]\n",
			argv[0]);
		return 2;
	}
	g_dir = argv[1];
	g_hapd_so = argv[2];
	g_wpa_so = argv[3];
	g_iw_so = argc > 4 ? argv[4] : NULL;
	setvbuf(stderr, NULL, _IONBF, 0);
	r = k_twpa_boot(g_if);
	if (r) {
		fprintf(stderr, "FAIL boot: test_wpa_k.c:%d\n", r);
		return 1;
	}
	shim_init();
	fprintf(stderr, "radios: %s (AP), %s (client)\n", g_if[0], g_if[1]);
	run("hostapd", t_hapd, &stop);
	run("wpa-init", t_wpa_init, &stop);
	run("wpa-scan", t_scan, &stop);
	run("wpa-psk", t_psk, &stop);
	run("wpa-sae", t_sae, &stop);
	run("wpa-cli", t_cli, &stop);
	if (g_iw_so)
		run("iw", t_iw, &stop);
	run("wpa-stop", t_stop, &stop);
	if (k_hs_hangs) {
		fprintf(stderr, "FAIL: %llu blocking receive(s) waited for "
				"nothing\n", k_hs_hangs);
		g_fail++;
	}
	fprintf(stderr, "%d passed, %d failed\n", g_pass, g_fail);
	if (g_fail) {
		dump_log("wpa_supplicant.log", 40);
		_exit(1);
	}
	_exit(0);
}
