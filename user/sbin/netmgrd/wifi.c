/*
 * netmgrd: Wi-Fi -- one wpa_supplicant per wireless interface, its
 * control interface, saved networks, connection attempts.
 *
 * The supplicant runs unmodified ("-i <if> -D nl80211 -c <conf>") as a
 * child of netmgrd, with a configuration netmgrd writes at every start
 * (control socket directory, no saved networks, update_config=0).  When it
 * exits it is started again after 1, 2, 4 ... 60 s.  netmgrd talks to it
 * over two datagram sockets: one for commands (request/reply, 3 s
 * deadline) and one ATTACHed for its events.
 *
 * Networks: every saved network is added with ADD_NETWORK/SET_NETWORK
 * (SSID in hex, the PMK in hex for PSK, the SAE password in hex), enabled
 * when it may connect automatically, with a priority that orders them by
 * the user's priority and then by when they were last used -- so the
 * supplicant itself picks the best network in range (and the strongest
 * access point of it).  A connection the user asks for is SELECT_NETWORK
 * of that network; new credentials are tried first and saved only when the
 * connection works ("trial"), otherwise the old ones are put back.
 *
 * Nothing secret is logged; secrets are wiped after use.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "netmgrd.h"
#include "psk.h"

struct known_net *g_known;
struct radio_state g_radio = { 1, 0 };
int g_rfkill_present;
int g_wifi_hard_blocked;

static void fail_attempt(struct iface *i, int reason);
static void supp_stop(struct wifi *w);

/* ---- saved networks ----------------------------------------------------------------- */

struct known_net *known_find(const uint8_t *ssid, int len)
{
	for (struct known_net *k = g_known; k; k = k->next)
		if (k->ssid_len == len && !memcmp(k->ssid, ssid, (size_t)len))
			return k;
	return NULL;
}

void wifi_load_known(void)
{
	struct known_net *l = NULL;
	int n = store_load_all(NETMGR_NET_DIR, &l);

	store_free_all(g_known);
	g_known = l;
	if (n >= 0)
		log_info("%d saved Wi-Fi network(s)", n);
}

int wifi_radio_on(void)
{
	return g_radio.wifi_enabled && !g_wifi_hard_blocked;
}

/* ---- the control interface ----------------------------------------------------------- */

static void local_path(const struct wifi *w, char kind, char *out, size_t cap)
{
	snprintf(out, cap, NETMGR_RUN_DIR "/wpa-%s-%c", w->ifc->name, kind);
}

static int ctrl_socket(const struct wifi *w, char kind)
{
	struct sockaddr_un local, dst;
	int fd;

	memset(&local, 0, sizeof(local));
	local.sun_family = AF_UNIX;
	local_path(w, kind, local.sun_path, sizeof(local.sun_path));
	memset(&dst, 0, sizeof(dst));
	dst.sun_family = AF_UNIX;
	if ((size_t)snprintf(dst.sun_path, sizeof(dst.sun_path), WPA_RUN_DIR "/%s",
			     w->ifc->name) >= sizeof(dst.sun_path))
		return -ENAMETOOLONG;
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	(void)unlink(local.sun_path);
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
	    connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
		int e = errno;

		close(fd);
		(void)unlink(local.sun_path);
		return -e;
	}
	return fd;
}

static void close_sockets(struct wifi *w)
{
	char p[108];

	if (w->ctrl_fd >= 0) {
		close(w->ctrl_fd);
		w->ctrl_fd = -1;
		local_path(w, 'c', p, sizeof(p));
		(void)unlink(p);
	}
	if (w->mon.fd >= 0) {
		ev_del(&w->mon);
		close(w->mon.fd);
		w->mon.fd = -1;
		local_path(w, 'm', p, sizeof(p));
		(void)unlink(p);
	}
}

/* One request on a datagram socket: the reply (NUL-terminated) or -errno. */
static long dgram_request(int fd, const char *cmd, char *reply, size_t cap)
{
	uint64_t deadline = now_ms() + WPA_CMD_TIMEOUT_MS;

	if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0)
		return -errno;
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		uint64_t now = now_ms();
		ssize_t n;

		if (now >= deadline)
			return -ETIMEDOUT;
		if (poll(&p, 1, (int)(deadline - now)) <= 0)
			continue;
		n = recv(fd, reply, cap - 1, MSG_DONTWAIT | MSG_TRUNC);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		if ((size_t)n >= cap) {
			reply[0] = '\0';
			return -EMSGSIZE;
		}
		reply[n] = '\0';
		if (n > 0 && reply[0] == '<')
			continue; /* an event: not the reply */
		return n;
	}
}

/* A command to the supplicant.  The command text is never logged (some
 * carry secrets). */
static long wpa_cmd(struct wifi *w, const char *cmd, char *reply, size_t cap)
{
	long r;

	if (w->hung)
		return -EIO;
	if (w->ctrl_fd < 0) {
		int fd = ctrl_socket(w, 'c');

		if (fd < 0)
			return fd;
		w->ctrl_fd = fd;
	}
	r = dgram_request(w->ctrl_fd, cmd, reply, cap);
	if (r == -ETIMEDOUT && w->pid > 0 && w->ready) {
		/* a supplicant that does not answer for seconds is stuck:
		 * restart it rather than block every request on it */
		log_warn("%s: the supplicant does not answer; restarting it",
			 w->ifc->name);
		w->hung = 1;
		kill(w->pid, SIGKILL);
	}
	if (r == -ETIMEDOUT || r == -EMSGSIZE || r == -ECONNREFUSED) {
		/* a late reply would be taken for the next one: start over */
		char p[108];

		close(w->ctrl_fd);
		w->ctrl_fd = -1;
		local_path(w, 'c', p, sizeof(p));
		(void)unlink(p);
	}
	return r;
}

static int wpa_ok(struct wifi *w, const char *cmd)
{
	char r[64];
	long n = wpa_cmd(w, cmd, r, sizeof(r));

	return n > 0 && wpa_reply_ok(r, (size_t)n) ? 0 : -1;
}

static int wpa_okf(struct wifi *w, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static int wpa_okf(struct wifi *w, const char *fmt, ...)
{
	char cmd[512];
	va_list ap;
	int n, r;

	va_start(ap, fmt);
	n = vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(cmd))
		return -1;
	r = wpa_ok(w, cmd);
	psk_wipe(cmd, sizeof(cmd));
	return r;
}

/* ---- networks in the supplicant ------------------------------------------------------------ */

static struct wnet *wnet_find(struct wifi *w, const uint8_t *ssid, int len)
{
	for (struct wnet *n = w->nets; n; n = n->next)
		if (n->ssid_len == len && !memcmp(n->ssid, ssid, (size_t)len))
			return n;
	return NULL;
}

static struct wnet *wnet_by_id(struct wifi *w, int id)
{
	for (struct wnet *n = w->nets; n; n = n->next)
		if (n->id == id)
			return n;
	return NULL;
}

static void wnet_drop(struct wifi *w, struct wnet *x)
{
	for (struct wnet **p = &w->nets; *p; p = &(*p)->next)
		if (*p == x) {
			*p = x->next;
			free(x);
			return;
		}
}

static void wnet_free_all(struct wifi *w)
{
	while (w->nets) {
		struct wnet *n = w->nets->next;

		free(w->nets);
		w->nets = n;
	}
}

/* The supplicant priority of a saved network: networks sorted by (user
 * priority, last used); equal keys get equal priorities. */
static int wpa_priority(const struct known_net *k)
{
	int rank = 0;

	for (struct known_net *o = g_known; o; o = o->next) {
		if (o == k)
			continue;
		if (o->priority < k->priority ||
		    (o->priority == k->priority &&
		     o->last_connected < k->last_connected))
			rank++;
	}
	return rank; /* higher = preferred */
}

/* Write a network's settings (credentials included) into supplicant
 * network `id'. */
static int set_fields(struct wifi *w, int id, const struct known_net *k)
{
	char hex[2 * STORE_SAE_MAX + 1];
	const char *sec = k->security;
	int r = 0;

	wpa_hex(k->ssid, (size_t)k->ssid_len, hex);
	r |= wpa_okf(w, "SET_NETWORK %d ssid %s", id, hex);
	r |= wpa_okf(w, "SET_NETWORK %d scan_ssid %d", id, k->hidden ? 1 : 0);
	if (!strcmp(sec, NMP_SEC_OPEN)) {
		r |= wpa_okf(w, "SET_NETWORK %d key_mgmt NONE", id);
	} else if (!strcmp(sec, NMP_SEC_OWE)) {
		r |= wpa_okf(w, "SET_NETWORK %d key_mgmt OWE", id);
		r |= wpa_okf(w, "SET_NETWORK %d ieee80211w 2", id);
	} else if (!strcmp(sec, NMP_SEC_WPA2)) {
		r |= wpa_okf(w, "SET_NETWORK %d key_mgmt WPA-PSK WPA-PSK-SHA256",
			     id);
		r |= wpa_okf(w, "SET_NETWORK %d ieee80211w 1", id);
		r |= wpa_okf(w, "SET_NETWORK %d psk %s", id, k->psk);
	} else if (!strcmp(sec, NMP_SEC_WPA3)) {
		wpa_hex(k->sae, (size_t)k->sae_len, hex);
		r |= wpa_okf(w, "SET_NETWORK %d key_mgmt SAE", id);
		r |= wpa_okf(w, "SET_NETWORK %d ieee80211w 2", id);
		r |= wpa_okf(w, "SET_NETWORK %d sae_password %s", id, hex);
	} else if (!strcmp(sec, NMP_SEC_WPA2_WPA3)) {
		wpa_hex(k->sae, (size_t)k->sae_len, hex);
		r |= wpa_okf(w,
			     "SET_NETWORK %d key_mgmt WPA-PSK WPA-PSK-SHA256 SAE",
			     id);
		r |= wpa_okf(w, "SET_NETWORK %d ieee80211w 1", id);
		r |= wpa_okf(w, "SET_NETWORK %d psk %s", id, k->psk);
		r |= wpa_okf(w, "SET_NETWORK %d sae_password %s", id, hex);
	} else {
		r = -1;
	}
	psk_wipe(hex, sizeof(hex));
	r |= wpa_okf(w, "SET_NETWORK %d priority %d", id, wpa_priority(k));
	return r ? -1 : 0;
}

static int add_network(struct wifi *w, const struct known_net *k, int trial)
{
	char rep[32];
	long n = wpa_cmd(w, "ADD_NETWORK", rep, sizeof(rep));
	struct wnet *x;
	int id;

	if (n <= 0 || (id = wpa_parse_id(rep, (size_t)n)) < 0)
		return -EIO;
	if (set_fields(w, id, k) < 0) {
		(void)wpa_okf(w, "REMOVE_NETWORK %d", id);
		return -EIO;
	}
	x = calloc(1, sizeof(*x));
	if (!x) {
		(void)wpa_okf(w, "REMOVE_NETWORK %d", id);
		return -ENOMEM;
	}
	memcpy(x->ssid, k->ssid, (size_t)k->ssid_len);
	x->ssid_len = k->ssid_len;
	x->id = id;
	x->trial = trial;
	x->next = w->nets;
	w->nets = x;
	return id;
}

static void sync_priorities(struct wifi *w)
{
	for (struct wnet *x = w->nets; x; x = x->next) {
		struct known_net *k = known_find(x->ssid, x->ssid_len);

		if (k && !x->trial)
			(void)wpa_okf(w, "SET_NETWORK %d priority %d", x->id,
				      wpa_priority(k));
	}
}

/* Enable the saved networks that may connect automatically.  With
 * `no_connect' (while connected) the supplicant does not start a
 * reselection. */
static void enable_auto(struct wifi *w, int no_connect)
{
	if (w->user_off)
		return;
	for (struct wnet *x = w->nets; x; x = x->next) {
		struct known_net *k = known_find(x->ssid, x->ssid_len);

		if (!k || x->trial)
			continue;
		if (k->autoconnect)
			(void)wpa_okf(w, "ENABLE_NETWORK %d%s", x->id,
				      no_connect ? " no-connect" : "");
	}
}

/* ---- the supplicant process ------------------------------------------------------------ */

static int write_config(struct wifi *w, char *path, size_t cap)
{
	char name[64], text[512];
	int n;

	snprintf(name, sizeof(name), "wpa_supplicant-%s.conf", w->ifc->name);
	if ((size_t)snprintf(path, cap, NETMGR_WIFI_DIR "/%s", name) >= cap)
		return -ENAMETOOLONG;
	n = snprintf(text, sizeof(text),
		     "# Written by netmgrd at every start of the supplicant;\n"
		     "# changes here are lost.  Saved networks are in\n"
		     "# " NETMGR_NET_DIR " and added at run time.\n"
		     "ctrl_interface=" WPA_RUN_DIR "\n"
		     "update_config=0\n"
		     "ap_scan=1\n"
		     "sae_pwe=2\n"
		     "fast_reauth=1\n");
	return file_write_atomic(NETMGR_WIFI_DIR, name, text, (size_t)n, 0600);
}

/* A supplicant still running for this interface (netmgrd restarted
 * while it lived on): ask it to quit. */
static void stop_leftover(struct wifi *w)
{
	char rep[16];
	int fd = ctrl_socket(w, 'c');

	if (fd < 0)
		return;
	if (dgram_request(fd, "PING", rep, sizeof(rep)) > 0 &&
	    !strncmp(rep, "PONG", 4)) {
		log_info("%s: stopping a supplicant left from before",
			 w->ifc->name);
		(void)dgram_request(fd, "TERMINATE", rep, sizeof(rep));
		for (int k = 0; k < 20; k++) {
			struct pollfd p = { .fd = -1 };

			(void)poll(&p, 0, 100);
			if (dgram_request(fd, "PING", rep, sizeof(rep)) <= 0)
				break;
		}
	}
	close(fd);
	{
		char p[108];

		local_path(w, 'c', p, sizeof(p));
		(void)unlink(p);
	}
}

static void supp_start(struct wifi *w)
{
	char conf[256];
	char *argv[10];
	pid_t pid;
	int a = 0, r;

	if (w->pid > 0)
		return;
	w->restart_at = 0;
	r = write_config(w, conf, sizeof(conf));
	if (r < 0) {
		log_err("%s: cannot write the supplicant configuration: %s",
			w->ifc->name, strerror(-r));
		w->restart_at = now_ms() + 30000;
		return;
	}
	stop_leftover(w);
	argv[a++] = "wpa_supplicant";
	argv[a++] = "-i";
	argv[a++] = w->ifc->name;
	argv[a++] = "-D";
	argv[a++] = "nl80211";
	argv[a++] = "-c";
	argv[a++] = conf;
	if (g_log_level >= LOG_DEBUG)
		argv[a++] = "-d";
	argv[a] = NULL;
	pid = fork();
	if (pid < 0) {
		log_err("%s: fork: %s", w->ifc->name, strerror(errno));
		w->restart_at = now_ms() + 5000;
		return;
	}
	if (pid == 0) {
		static char *const envp[] = {
			"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL
		};
		sigset_t all;
		int fd = open("/dev/null", O_RDWR);

		sigemptyset(&all);
		sigprocmask(SIG_SETMASK, &all, NULL);
		signal(SIGPIPE, SIG_DFL);
		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			if (g_log_level < LOG_DEBUG)
				dup2(fd, 2);
			if (fd > 2)
				close(fd);
		}
		execve(WPA_BIN, argv, envp);
		_exit(127);
	}
	w->pid = pid;
	w->ready = 0;
	w->attach_by = now_ms() + SUPP_ATTACH_MS;
	w->attach_next = now_ms() + 200;
	log_info("%s: supplicant started (pid %d)", w->ifc->name, (int)pid);
}

static void mon_readable(struct watch *wt, uint32_t ev);

/* Attach to a freshly started supplicant and give it the networks. */
static int supp_attach(struct wifi *w)
{
	char rep[64];
	int fd;
	long n;

	fd = ctrl_socket(w, 'm');
	if (fd < 0)
		return fd;
	n = dgram_request(fd, "ATTACH", rep, sizeof(rep));
	if (n <= 0 || !wpa_reply_ok(rep, (size_t)n)) {
		char p[108];

		close(fd);
		local_path(w, 'm', p, sizeof(p));
		(void)unlink(p);
		return -EAGAIN;
	}
	w->mon.fd = fd;
	w->mon.fn = mon_readable;
	w->mon.ctx = w->ifc;
	{
		int fl = fcntl(fd, F_GETFL);

		if (fl >= 0)
			fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	}
	if (ev_add(&w->mon, 0x001) < 0) {
		close_sockets(w);
		return -EIO;
	}
	(void)wpa_ok(w, "REMOVE_NETWORK all");
	wnet_free_all(w);
	for (struct known_net *k = g_known; k; k = k->next)
		if (add_network(w, k, 0) < 0)
			log_warn("%s: cannot hand the network \"%s\" to the "
				 "supplicant",
				 w->ifc->name, ssidstr(k->ssid, k->ssid_len));
	enable_auto(w, 0);
	(void)wpa_ok(w, "SCAN");
	w->ready = 1;
	w->restarts = 0;
	log_info("%s: supplicant ready", w->ifc->name);
	iface_set_state(w->ifc, NM_STATE_DISCONNECTED);
	schedule_policy();
	return 0;
}

static void supp_stop(struct wifi *w)
{
	if (w->pid > 0) {
		char rep[16];

		if (w->ctrl_fd >= 0)
			(void)wpa_cmd(w, "TERMINATE", rep, sizeof(rep));
		kill(w->pid, SIGTERM);
		/* reaped by the SIGCHLD path; the pid is forgotten there */
	}
}

/* ---- events -------------------------------------------------------------------------------- */

static void lease_name_for(struct iface *i, const uint8_t *ssid, int len,
			   char *out, size_t cap)
{
	char hex[65];

	wpa_hex(ssid, (size_t)len, hex);
	snprintf(out, cap, "%s-%s.lease", i->name, hex);
}

static void refresh_status(struct wifi *w)
{
	char rep[4096];
	long n = wpa_cmd(w, "STATUS", rep, sizeof(rep));

	if (n > 0 && wpa_parse_status(rep, (size_t)n, &w->st) == 0)
		w->wpa_completed = !strcmp(w->st.state, "COMPLETED");
}

static const struct wpa_bss *bss_by_bssid(const struct wifi *w,
					  const uint8_t *b)
{
	for (int k = 0; k < w->nbss; k++)
		if (!memcmp(w->bss[k].bssid, b, 6))
			return &w->bss[k];
	return NULL;
}

static void poll_signal(struct wifi *w)
{
	char rep[512];
	long n = wpa_cmd(w, "SIGNAL_POLL", rep, sizeof(rep));
	const char *p;

	if (n <= 0)
		return;
	p = strstr(rep, "RSSI=");
	if (p) {
		long v = strtol(p + 5, NULL, 10);

		if (v < 0 && v > -150) {
			int old = nmp_signal_bars(w->signal);

			w->signal = (int)v;
			if (nmp_signal_bars(w->signal) != old)
				event_state(w->ifc);
		}
	}
}

static void on_connected(struct iface *i)
{
	struct wifi *w = i->wifi;
	const struct wpa_bss *b;
	struct known_net *k;
	char lease[128];

	refresh_status(w);
	if (!w->wpa_completed || w->st.ssid_len <= 0)
		return;
	b = w->st.have_bssid ? bss_by_bssid(w, w->st.bssid) : NULL;
	w->signal = b ? b->level : 0;
	k = known_find(w->st.ssid, w->st.ssid_len);
	snprintf(w->security, sizeof(w->security), "%s",
		 k ? k->security : (w->trial ? w->trial->security : ""));
	log_info("%s: associated with \"%s\" (%d MHz)", i->name,
		 ssidstr(w->st.ssid, w->st.ssid_len), w->st.freq);

	/* a new password that works: save it now */
	if (w->attempt && w->trial && w->att_len == w->st.ssid_len &&
	    !memcmp(w->att_ssid, w->st.ssid, (size_t)w->att_len)) {
		struct known_net *t = w->trial;
		struct wnet *x = wnet_find(w, t->ssid, t->ssid_len);

		w->trial = NULL;
		if (k) {
			/* replace the record, keep its place in the list */
			struct known_net *next = k->next;

			*k = *t;
			k->next = next;
			store_free(t);
		} else {
			t->next = g_known;
			g_known = t;
			k = t;
		}
		if (x)
			x->trial = 0;
		snprintf(w->security, sizeof(w->security), "%s", k->security);
		event_simple("known", NULL);
	}
	if (w->attempt)
		w->attempt = 0;
	if (k) {
		k->last_connected = wall_s();
		if (store_save(NETMGR_NET_DIR, k) < 0)
			log_warn("%s: cannot save the network \"%s\"", i->name,
				 ssidstr(k->ssid, k->ssid_len));
		sync_priorities(w);
	}
	enable_auto(w, 1);
	w->signal_poll_at = now_ms() + 10000;

	lease_name_for(i, w->st.ssid, w->st.ssid_len, lease, sizeof(lease));
	if (i->dhcp_on && !strcmp(lease, i->lease_name) &&
	    i->dhcp.state != DHCP_STOPPED) {
		/* roamed within the same network: the lease stays */
	} else {
		iface_dhcp_start(i, lease);
	}
	schedule_policy();
}

static void on_disconnected(struct iface *i)
{
	struct wifi *w = i->wifi;

	w->wpa_completed = 0;
	w->signal = 0;
	if (i->dhcp_on)
		iface_dhcp_stop(i, 0);
	/* networks whose automatic connection was switched off meanwhile */
	for (struct wnet *x = w->nets; x; x = x->next) {
		struct known_net *k = known_find(x->ssid, x->ssid_len);

		if (k && !k->autoconnect && !x->trial &&
		    !(w->attempt && x->ssid_len == w->att_len &&
		      !memcmp(x->ssid, w->att_ssid, (size_t)w->att_len)))
			(void)wpa_okf(w, "DISABLE_NETWORK %d", x->id);
	}
	schedule_policy();
}

/* Up to MAX_BSS access points through "BSS RANGE=", or SCAN_RESULTS when
 * the supplicant does not take that.  A supplicant that does not answer
 * (stuck, being restarted) leaves the list as it was: the networks in
 * range did not go away, and the next scan results replace it. */
static void fetch_scan(struct wifi *w)
{
	static char rep[8192];
	struct wpa_bss *list = calloc(MAX_BSS, sizeof(*list));
	int n = 0, next = 0, rounds = 0, end = 0;

	if (!list)
		return;
	while (!end && n < MAX_BSS && rounds++ < 64) {
		char cmd[64];
		long r;
		int last = next - 1, got;

		snprintf(cmd, sizeof(cmd), "BSS RANGE=%d- MASK=" WPA_BSS_MASK,
			 next);
		r = wpa_cmd(w, cmd, rep, sizeof(rep));
		if (r < 0) {
			log_info("%s: the scan results could not be read; "
				 "the list stays as it was", w->ifc->name);
			free(list);
			return;
		}
		if (r == 0)
			break; /* no (more) BSS */
		if (!strncmp(rep, "FAIL", 4) || !strncmp(rep, "UNKNOWN", 7)) {
			r = wpa_cmd(w, "SCAN_RESULTS", rep, sizeof(rep));
			if (r < 0) {
				free(list);
				return;
			}
			n = r > 0 ? wpa_parse_scan_results(rep, (size_t)r,
							   list, MAX_BSS) :
				    0;
			if (n < 0)
				n = 0;
			break;
		}
		got = wpa_parse_bss_chunk(rep, (size_t)r, list + n,
					  MAX_BSS - n, &last, &end);
		n += got;
		if (last < next)
			break; /* no progress */
		next = last + 1;
	}
	free(w->bss);
	w->bss = list;
	w->nbss = n;
	if (w->wpa_completed && w->st.have_bssid) {
		const struct wpa_bss *b = bss_by_bssid(w, w->st.bssid);

		if (b)
			w->signal = b->level;
	}
}

static int is_attempt_id(struct wifi *w, int id)
{
	struct wnet *x;

	if (!w->attempt)
		return 0;
	x = wnet_find(w, w->att_ssid, w->att_len);
	return x && (id < 0 || x->id == id);
}

static void handle_event(struct iface *i, const struct wpa_event *ev)
{
	struct wifi *w = i->wifi;

	switch (ev->type) {
	case WPA_EV_CONNECTED:
		on_connected(i);
		break;
	case WPA_EV_DISCONNECTED:
		log_info("%s: disconnected (reason %d%s)", i->name, ev->reason,
			 ev->locally ? ", local" : "");
		on_disconnected(i);
		break;
	case WPA_EV_SCAN_RESULTS:
		fetch_scan(w);
		event_simple("scan", i->name);
		break;
	case WPA_EV_TEMP_DISABLED:
		if (is_attempt_id(w, ev->net_id)) {
			const char *sec = w->trial ? w->trial->security : "";
			int reason = NM_FAIL_REJECTED;

			if (ev->reason == WPA_TD_WRONG_KEY ||
			    (ev->reason == WPA_TD_AUTH_FAILED &&
			     (!strcmp(sec, NMP_SEC_WPA3) ||
			      !strcmp(sec, NMP_SEC_WPA2_WPA3))))
				reason = NM_FAIL_WRONG_PASSWORD;
			else if (ev->reason == WPA_TD_CONN_FAILED)
				/* association failed again and again: a
				 * failure, not the network's refusal (no
				 * answer, the adapter restarting ...) */
				reason = NM_FAIL_OTHER;
			fail_attempt(i, reason);
		} else if (ev->reason == WPA_TD_WRONG_KEY) {
			struct wnet *x = wnet_by_id(w, ev->net_id);

			/* a saved password that no longer works */
			if (x)
				event_failed(i, x->ssid, x->ssid_len,
					     NM_FAIL_WRONG_PASSWORD);
		}
		break;
	case WPA_EV_NOT_FOUND:
		if (w->attempt && ++w->att_notfound >= 3)
			fail_attempt(i, NM_FAIL_NOT_FOUND);
		break;
	case WPA_EV_AUTH_REJECT:
	case WPA_EV_ASSOC_REJECT:
		if (w->attempt && ++w->att_rejects >= 3)
			fail_attempt(i, NM_FAIL_REJECTED);
		break;
	case WPA_EV_TERMINATING:
		log_info("%s: the supplicant is stopping", i->name);
		break;
	default:
		break;
	}
	iface_recompute();
}

static void mon_readable(struct watch *wt, uint32_t ev)
{
	struct iface *i = wt->ctx;
	static char buf[4096];

	(void)ev;
	for (int k = 0; k < 64 && i->wifi && i->wifi->mon.fd >= 0; k++) {
		struct wpa_event e;
		ssize_t n = recv(i->wifi->mon.fd, buf, sizeof(buf) - 1,
				 MSG_DONTWAIT);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (n == 0)
			return;
		buf[n] = '\0';
		if (wpa_parse_event(buf, (size_t)n, &e) == 0 &&
		    e.type != WPA_EV_NONE)
			handle_event(i, &e);
	}
}

/* ---- connection attempts ------------------------------------------------------------- */

static void drop_trial(struct wifi *w)
{
	if (w->trial) {
		store_free(w->trial);
		w->trial = NULL;
	}
}

static void fail_attempt(struct iface *i, int reason)
{
	struct wifi *w = i->wifi;
	struct wnet *x;
	struct known_net *k;

	if (!w->attempt)
		return;
	log_info("%s: connecting to \"%s\" failed: %s", i->name,
		 ssidstr(w->att_ssid, w->att_len), nmp_fail_name(reason));
	w->attempt = 0;
	x = wnet_find(w, w->att_ssid, w->att_len);
	k = known_find(w->att_ssid, w->att_len);
	if (x && x->trial) {
		if (k) {
			/* put the saved credentials back */
			if (set_fields(w, x->id, k) < 0)
				log_warn("%s: cannot restore \"%s\"", i->name,
					 ssidstr(k->ssid, k->ssid_len));
			x->trial = 0;
			if (!k->autoconnect)
				(void)wpa_okf(w, "DISABLE_NETWORK %d", x->id);
		} else {
			(void)wpa_okf(w, "REMOVE_NETWORK %d", x->id);
			wnet_drop(w, x);
		}
	} else if (x && k && !k->autoconnect) {
		(void)wpa_okf(w, "DISABLE_NETWORK %d", x->id);
	}
	drop_trial(w);
	event_failed(i, w->att_ssid, w->att_len, reason);
	/* SELECT_NETWORK disabled the others: let them connect again */
	enable_auto(w, 0);
	/* the state is no longer "connecting" (a timeout or a request
	 * has no event of the supplicant behind it to recompute it) */
	schedule_policy();
}

static const char *best_security(struct wifi *w, const uint8_t *ssid, int len)
{
	const struct wpa_bss *best = NULL;

	for (int k = 0; k < w->nbss; k++) {
		const struct wpa_bss *b = &w->bss[k];

		if (b->ssid_len != len || memcmp(b->ssid, ssid, (size_t)len) ||
		    b->mesh_or_ibss)
			continue;
		if (!best || b->level > best->level)
			best = b;
	}
	return best ? best->security : NULL;
}

/* Does this security class need a password? */
static int keyed(const char *sec)
{
	return strcmp(sec, NMP_SEC_OPEN) && strcmp(sec, NMP_SEC_OWE);
}

static int is_hex64(const char *p, size_t n)
{
	if (n != 64)
		return 0;
	for (size_t i = 0; i < 64; i++) {
		char c = p[i];

		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
		      (c >= 'A' && c <= 'F')))
			return 0;
	}
	return 1;
}

/* Fill the credentials of `t' (security already set) from a password. */
static int fill_secret(struct known_net *t, const char *pw, size_t pl,
		       const char **msg)
{
	int need_psk = !strcmp(t->security, NMP_SEC_WPA2) ||
		       !strcmp(t->security, NMP_SEC_WPA2_WPA3);
	int need_sae = !strcmp(t->security, NMP_SEC_WPA3) ||
		       !strcmp(t->security, NMP_SEC_WPA2_WPA3);

	t->psk[0] = '\0';
	t->sae_len = 0;
	if (!need_psk && !need_sae)
		return 0;
	if (!pw || !pl) {
		*msg = "this network needs a password";
		return -EINVAL;
	}
	for (size_t i = 0; i < pl; i++)
		if (pw[i] == '\0') {
			*msg = "the password contains a NUL byte";
			return -EINVAL;
		}
	if (need_psk) {
		if (is_hex64(pw, pl)) {
			for (size_t i = 0; i < 64; i++)
				t->psk[i] = (char)(pw[i] >= 'A' && pw[i] <= 'F' ?
							   pw[i] + 32 :
							   pw[i]);
			t->psk[64] = '\0';
			if (need_sae) {
				/* a raw PMK cannot do SAE: PSK only */
				snprintf(t->security, sizeof(t->security), "%s",
					 NMP_SEC_WPA2);
				need_sae = 0;
			}
		} else if (psk_passphrase_ok(pw, pl)) {
			uint8_t pmk[32];

			if (psk_derive_pmk(pw, pl, t->ssid, (size_t)t->ssid_len,
					   pmk) < 0) {
				*msg = "cannot derive the key";
				return -EINVAL;
			}
			wpa_hex(pmk, 32, t->psk);
			psk_wipe(pmk, sizeof(pmk));
		} else if (need_sae && pl <= STORE_SAE_MAX) {
			/* not a WPA2 passphrase: SAE only */
			snprintf(t->security, sizeof(t->security), "%s",
				 NMP_SEC_WPA3);
		} else {
			*msg = "a WPA2 password has 8 to 63 characters";
			return -EINVAL;
		}
	}
	if (need_sae) {
		if (pl > STORE_SAE_MAX) {
			*msg = "the password is too long";
			return -EINVAL;
		}
		memcpy(t->sae, pw, pl);
		t->sae_len = (int)pl;
	}
	return 0;
}

int wifi_connect(struct iface *i, const uint8_t *ssid, int ssid_len,
		 const char *pw, size_t pl, const char *security, int hidden,
		 int autoconnect, const char **msg)
{
	struct wifi *w = i->wifi;
	struct known_net *k, *t = NULL;
	struct wnet *x;
	const char *sec;
	int id, r;

	*msg = "";
	if (!w)
		return -ENODEV;
	if (!wifi_radio_on()) {
		*msg = "Wi-Fi is switched off";
		return -ENETDOWN;
	}
	if (!w->ready) {
		*msg = "Wi-Fi is starting; try again in a moment";
		return -EAGAIN;
	}
	if (ssid_len < 1 || ssid_len > 32) {
		*msg = "an SSID has 1 to 32 bytes";
		return -EINVAL;
	}
	k = known_find(ssid, ssid_len);
	sec = security ? security : best_security(w, ssid, ssid_len);
	/* a saved network without a new password: its saved security, as
	 * long as the network in range still wants a key (or still does
	 * not) -- a WPA2 network that also offers WPA3 now still takes the
	 * saved WPA2 key */
	if (k && !pw && !security && (!sec || keyed(sec) == keyed(k->security)))
		sec = k->security;
	if (!sec)
		sec = !pw ? NMP_SEC_OPEN : NMP_SEC_WPA2_WPA3;
	if (!strcmp(sec, NMP_SEC_WEP) || !strcmp(sec, NMP_SEC_ENTERPRISE)) {
		*msg = !strcmp(sec, NMP_SEC_WEP) ?
			       "WEP networks are not supported (insecure)" :
			       "enterprise (802.1X) networks are not supported yet";
		return -EOPNOTSUPP;
	}
	if (strcmp(sec, NMP_SEC_OPEN) && strcmp(sec, NMP_SEC_OWE) &&
	    strcmp(sec, NMP_SEC_WPA2) && strcmp(sec, NMP_SEC_WPA3) &&
	    strcmp(sec, NMP_SEC_WPA2_WPA3)) {
		*msg = "unknown security type";
		return -EINVAL;
	}

	/* new credentials (or a network not saved yet, or another
	 * security class than saved): a trial */
	if (pw || !k || strcmp(k->security, sec)) {
		t = calloc(1, sizeof(*t));
		if (!t)
			return -ENOMEM;
		memcpy(t->ssid, ssid, (size_t)ssid_len);
		t->ssid_len = ssid_len;
		snprintf(t->security, sizeof(t->security), "%s", sec);
		t->autoconnect = k ? k->autoconnect : 1;
		t->priority = k ? k->priority : 0;
		t->hidden = hidden || (k && k->hidden);
		t->last_connected = k ? k->last_connected : 0;
		if (autoconnect >= 0)
			t->autoconnect = autoconnect;
		r = fill_secret(t, pw, pl, msg);
		if (r < 0 || !store_valid(t)) {
			store_free(t);
			if (r == 0) {
				*msg = "this network needs a password";
				r = -EINVAL;
			}
			return r;
		}
	} else if (autoconnect >= 0 && k->autoconnect != autoconnect) {
		k->autoconnect = autoconnect;
		(void)store_save(NETMGR_NET_DIR, k);
		event_simple("known", NULL);
	}

	/* a previous attempt is superseded */
	if (w->attempt)
		fail_attempt(i, NM_FAIL_OTHER);
	x = wnet_find(w, ssid, ssid_len);
	if (t) {
		if (x) {
			if (set_fields(w, x->id, t) < 0) {
				store_free(t);
				*msg = "the supplicant refused the settings";
				return -EIO;
			}
			x->trial = 1;
			id = x->id;
		} else {
			id = add_network(w, t, 1);
			if (id < 0) {
				store_free(t);
				*msg = "the supplicant refused the settings";
				return -EIO;
			}
		}
		w->trial = t;
	} else {
		if (!x) {
			id = add_network(w, k, 0);
			if (id < 0) {
				*msg = "the supplicant refused the settings";
				return -EIO;
			}
		} else {
			id = x->id;
		}
		/* already connected to it: nothing to do */
		if (w->wpa_completed && w->st.ssid_len == ssid_len &&
		    !memcmp(w->st.ssid, ssid, (size_t)ssid_len) &&
		    !w->user_off)
			return 0;
	}
	if (wpa_okf(w, "SELECT_NETWORK %d", id) < 0) {
		w->trial = NULL;
		if (t) {
			x = wnet_find(w, ssid, ssid_len);
			if (x && k)
				(void)set_fields(w, x->id, k);
			else if (x) {
				(void)wpa_okf(w, "REMOVE_NETWORK %d", x->id);
				wnet_drop(w, x);
			}
			if (x)
				x->trial = 0;
			store_free(t);
		}
		*msg = "the supplicant refused to connect";
		return -EIO;
	}
	w->user_off = 0;
	w->attempt = 1;
	memcpy(w->att_ssid, ssid, (size_t)ssid_len);
	w->att_len = ssid_len;
	w->att_deadline = now_ms() + CONNECT_TIMEOUT_MS;
	w->att_notfound = 0;
	w->att_rejects = 0;
	log_info("%s: connecting to \"%s\" (%s)", i->name,
		 ssidstr(ssid, ssid_len), t ? t->security : k->security);
	iface_set_state(i, NM_STATE_CONNECTING);
	return 0;
}

int wifi_disconnect(struct iface *i)
{
	struct wifi *w = i->wifi;

	if (!w || !w->ready)
		return -ENODEV;
	if (w->attempt)
		fail_attempt(i, NM_FAIL_OTHER);
	w->user_off = 1;
	if (wpa_ok(w, "DISCONNECT") < 0)
		return -EIO;
	on_disconnected(i);
	return 0;
}

int wifi_scan(struct iface *i)
{
	struct wifi *w = i->wifi;
	char rep[64];
	long n;

	if (!w)
		return -ENODEV;
	if (!wifi_radio_on())
		return -ENETDOWN;
	if (!w->ready)
		return -EAGAIN;
	n = wpa_cmd(w, "SCAN", rep, sizeof(rep));
	if (n < 0)
		return (int)n;
	/* FAIL-BUSY: a scan is running already -- its results will come */
	return 0;
}

static void for_each_wifi(void (*fn)(struct wifi *w, void *ctx), void *ctx)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->wifi && i->wifi->ready)
			fn(i->wifi, ctx);
}

struct ssid_arg {
	const uint8_t *ssid;
	int len;
	int on;
};

static void forget_one(struct wifi *w, void *ctx)
{
	struct ssid_arg *a = ctx;
	struct wnet *x = wnet_find(w, a->ssid, a->len);
	char name[128];

	if (w->attempt && w->att_len == a->len &&
	    !memcmp(w->att_ssid, a->ssid, (size_t)a->len))
		fail_attempt(w->ifc, NM_FAIL_OTHER);
	if (x) {
		(void)wpa_okf(w, "REMOVE_NETWORK %d", x->id);
		wnet_drop(w, x);
	}
	lease_name_for(w->ifc, a->ssid, a->len, name, sizeof(name));
	{
		char path[256];

		snprintf(path, sizeof(path), NETMGR_LIB_DIR "/%s", name);
		(void)unlink(path);
	}
}

int wifi_forget(const uint8_t *ssid, int len)
{
	struct known_net *k = known_find(ssid, len);
	struct ssid_arg a = { ssid, len, 0 };
	int r;

	if (!k)
		return -ENOENT;
	for_each_wifi(forget_one, &a);
	r = store_remove(NETMGR_NET_DIR, ssid, len);
	for (struct known_net **p = &g_known; *p; p = &(*p)->next)
		if (*p == k) {
			*p = k->next;
			break;
		}
	store_free(k);
	event_simple("known", NULL);
	return r;
}

static void autoconnect_one(struct wifi *w, void *ctx)
{
	struct ssid_arg *a = ctx;
	struct wnet *x = wnet_find(w, a->ssid, a->len);

	if (!x || x->trial)
		return;
	if (a->on) {
		if (!w->user_off)
			(void)wpa_okf(w, "ENABLE_NETWORK %d%s", x->id,
				      w->wpa_completed ? " no-connect" : "");
	} else if (!(w->wpa_completed && w->st.ssid_len == a->len &&
		     !memcmp(w->st.ssid, a->ssid, (size_t)a->len))) {
		/* (the current network stays until it disconnects) */
		(void)wpa_okf(w, "DISABLE_NETWORK %d", x->id);
	}
}

int wifi_set_autoconnect(const uint8_t *ssid, int len, int on)
{
	struct known_net *k = known_find(ssid, len);
	struct ssid_arg a = { ssid, len, on };
	int r;

	if (!k)
		return -ENOENT;
	k->autoconnect = on ? 1 : 0;
	r = store_save(NETMGR_NET_DIR, k);
	for_each_wifi(autoconnect_one, &a);
	event_simple("known", NULL);
	return r;
}

static void prio_one(struct wifi *w, void *ctx)
{
	(void)ctx;
	sync_priorities(w);
}

int wifi_set_priority(const uint8_t *ssid, int len, int prio)
{
	struct known_net *k = known_find(ssid, len);
	int r;

	if (!k)
		return -ENOENT;
	k->priority = prio;
	r = store_save(NETMGR_NET_DIR, k);
	for_each_wifi(prio_one, NULL);
	event_simple("known", NULL);
	return r;
}

/* ---- life cycle ---------------------------------------------------------------------------- */

int wifi_create(struct iface *i)
{
	struct wifi *w = calloc(1, sizeof(*w));

	if (!w)
		return -ENOMEM;
	w->ifc = i;
	w->ctrl_fd = -1;
	w->mon.fd = -1;
	i->wifi = w;
	if (wifi_radio_on())
		supp_start(w);
	return 0;
}

static void reset_runtime(struct wifi *w)
{
	close_sockets(w);
	wnet_free_all(w);
	w->ready = 0;
	w->hung = 0;
	w->wpa_completed = 0;
	w->signal = 0;
	memset(&w->st, 0, sizeof(w->st));
	if (w->ifc->dhcp_on)
		iface_dhcp_stop(w->ifc, 0);
}

void wifi_destroy(struct iface *i)
{
	struct wifi *w = i->wifi;

	if (!w)
		return;
	supp_stop(w);
	reset_runtime(w);
	drop_trial(w);
	free(w->bss);
	defer_free(w);
	i->wifi = NULL;
}

void wifi_child_exited(pid_t pid, int status)
{
	for (struct iface *i = g_ifaces; i; i = i->next) {
		struct wifi *w = i->wifi;
		uint64_t delay;

		if (!w || w->pid != pid)
			continue;
		w->pid = 0;
		if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
			log_err("%s: cannot run " WPA_BIN, i->name);
		else
			log_info("%s: supplicant exited (status %d)", i->name,
				 status);
		if (w->attempt)
			fail_attempt(i, NM_FAIL_SUPPLICANT);
		reset_runtime(w);
		if (!wifi_radio_on()) {
			iface_set_state(i, NM_STATE_UNAVAILABLE);
			schedule_policy();
			return;
		}
		delay = 1000ull << (w->restarts < 6 ? w->restarts : 6);
		if (delay > 60000)
			delay = 60000;
		w->restarts++;
		w->restart_at = now_ms() + delay;
		schedule_policy();
		return;
	}
}

void wifi_radio_changed(void)
{
	for (struct iface *i = g_ifaces; i; i = i->next) {
		struct wifi *w = i->wifi;

		if (!w)
			continue;
		if (wifi_radio_on()) {
			w->user_off = 0;
			if (w->pid <= 0) {
				w->restarts = 0;
				supp_start(w);
			} else if (w->ready) {
				enable_auto(w, 0);
				(void)wpa_ok(w, "SCAN");
			}
		} else if (!g_rfkill_present) {
			/* no kernel radio switch: stop the supplicant */
			w->restart_at = 0;
			supp_stop(w);
		} else if (w->attempt) {
			fail_attempt(i, NM_FAIL_OTHER);
		}
	}
	schedule_policy();
}

int wifi_link_ready(const struct iface *i)
{
	return i->wifi && i->wifi->wpa_completed && i->carrier;
}

void wifi_tick(struct iface *i, uint64_t now)
{
	struct wifi *w = i->wifi;

	if (!w)
		return;
	if (w->pid > 0 && !w->ready && now >= w->attach_next) {
		if (supp_attach(w) < 0) {
			if (now >= w->attach_by) {
				log_warn("%s: the supplicant does not answer; "
					 "restarting it",
					 i->name);
				w->attach_by = UINT64_MAX;
				w->attach_next = UINT64_MAX;
				kill(w->pid, SIGKILL);
			} else {
				w->attach_next = now + 250;
			}
		}
	}
	if (!w->pid && w->restart_at && now >= w->restart_at) {
		w->restart_at = 0;
		if (wifi_radio_on())
			supp_start(w);
	}
	if (w->attempt && now >= w->att_deadline)
		fail_attempt(i, NM_FAIL_TIMEOUT);
	if (w->ready && w->wpa_completed && now >= w->signal_poll_at) {
		poll_signal(w);
		w->signal_poll_at = now + 10000;
	}
}

uint64_t wifi_deadline(const struct iface *i)
{
	const struct wifi *w = i->wifi;
	uint64_t d = UINT64_MAX;

	if (!w)
		return d;
	if (w->pid > 0 && !w->ready && w->attach_next < d)
		d = w->attach_next;
	if (!w->pid && w->restart_at && w->restart_at < d)
		d = w->restart_at;
	if (w->attempt && w->att_deadline < d)
		d = w->att_deadline;
	if (w->ready && w->wpa_completed && w->signal_poll_at < d)
		d = w->signal_poll_at;
	return d;
}

void wifi_shutdown(void)
{
	int left = 0;

	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->wifi && i->wifi->pid > 0) {
			supp_stop(i->wifi);
			left++;
		}
	for (int k = 0; k < 30 && left; k++) {
		int st;
		pid_t p = waitpid(-1, &st, WNOHANG);

		if (p > 0) {
			left--;
			continue;
		}
		{
			struct pollfd pf = { .fd = -1 };

			(void)poll(&pf, 0, 100);
		}
	}
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->wifi)
			close_sockets(i->wifi);
}
