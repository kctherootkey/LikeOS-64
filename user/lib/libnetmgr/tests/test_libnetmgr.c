/*
 * libnetmgr host tests: the API against a fake netmgrd (a thread on a
 * UNIX socket in a scratch directory), events split across writes, error
 * replies, protocol violations, and the record parsers under random
 * mutation.  ASan + UBSan.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "netmgr/netmgr.h"
#include "netmgr/proto.h"
#include "nm_internal.h"

static int g_fail, g_checks;

#define CHECK(c)                                                         \
	do {                                                             \
		g_checks++;                                              \
		if (!(c)) {                                              \
			g_fail++;                                        \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #c);                           \
		}                                                        \
	} while (0)

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)g_rng;
}

/* ---- the fake daemon ----------------------------------------------------------- */

static char g_path[256];
static int g_lfd;
static char g_last_connect[4200];
static int g_mode_bad_len; /* answer the next STATUS with a bad frame */

static int wr_all(int fd, const void *p, size_t n)
{
	const char *c = p;

	while (n) {
		ssize_t w = write(fd, c, n);

		if (w <= 0)
			return -1;
		c += w;
		n -= (size_t)w;
	}
	return 0;
}

static int rd_all(int fd, void *p, size_t n)
{
	char *c = p;

	while (n) {
		ssize_t r = read(fd, c, n);

		if (r <= 0)
			return -1;
		c += r;
		n -= (size_t)r;
	}
	return 0;
}

static void frame(int fd, const char *payload)
{
	uint8_t h[4];

	nmp_put_len(h, (uint32_t)strlen(payload));
	wr_all(fd, h, 4);
	wr_all(fd, payload, strlen(payload));
}

static void sleep_ms(int ms)
{
	struct timespec ts = { 0, ms * 1000000L };

	nanosleep(&ts, NULL);
}

static void *conn_thread(void *arg)
{
	int fd = (int)(intptr_t)arg;

	for (;;) {
		uint8_t h[4];
		char buf[NMP_REQ_MAX + 1], out[8192], *tok[NMP_MAX_TOKENS];
		uint32_t len;
		int n;

		if (rd_all(fd, h, 4) < 0)
			break;
		len = nmp_get_len(h);
		if (len == 0 || len > NMP_REQ_MAX)
			break;
		if (rd_all(fd, buf, len) < 0)
			break;
		buf[len] = 0;
		if (len && buf[len - 1] == '\n')
			buf[len - 1] = 0;
		if (!strncmp(buf + 2, "CONNECT", 7) ||
		    strstr(buf, " CONNECT "))
			snprintf(g_last_connect, sizeof(g_last_connect), "%s",
				 buf);
		n = nmp_split(buf, tok, NMP_MAX_TOKENS);
		if (n < 2)
			break;
		if (!strcmp(tok[1], "HELLO")) {
			snprintf(out, sizeof(out),
				 "%s OK\nhello version=1 may=1\n", tok[0]);
			frame(fd, out);
		} else if (!strcmp(tok[1], "SUBSCRIBE")) {
			uint8_t hh[4];
			const char *e1 = "0 EVENT state iface=wlan0 state=connecting\n";
			const char *e3 = "0 EVENT failed iface=wlan0 ssid=Home "
					 "reason=wrong-password\n";

			snprintf(out, sizeof(out), "%s OK\n", tok[0]);
			frame(fd, out);
			sleep_ms(20);
			/* an event split in the middle of its header and
			 * payload */
			nmp_put_len(hh, (uint32_t)strlen(e1));
			wr_all(fd, hh, 2);
			sleep_ms(20);
			wr_all(fd, hh + 2, 2);
			wr_all(fd, e1, 10);
			sleep_ms(20);
			wr_all(fd, e1 + 10, strlen(e1) - 10);
			/* an unknown kind (skipped), then two at once */
			frame(fd, "0 EVENT teleport iface=x\n");
			frame(fd, e3);
			frame(fd, "0 EVENT radio wifi=hard airplane=1\n");
			frame(fd, "0 EVENT primary iface=\n");
		} else if (!strcmp(tok[1], "STATUS")) {
			if (g_mode_bad_len) {
				uint8_t bad[4];

				nmp_put_len(bad, NMP_MSG_MAX + 1);
				wr_all(fd, bad, 4);
				break;
			}
			snprintf(out, sizeof(out),
				 "%s OK\nradio wifi=on airplane=0 rfkill=1 primary=eth0\n"
				 "iface name=eth0 kind=wired state=connected "
				 "carrier=1 primary=1 mac=52:54:00:12:34:56 "
				 "addr=192.168.1.20 mask=255.255.255.0 "
				 "gw=192.168.1.1 dns=192.168.1.1,8.8.8.8 "
				 "metric=100 source=kernel\n"
				 "iface name=wlan0 kind=wifi state=configuring "
				 "carrier=1 primary=0 mac=02:00:00:00:00:01 "
				 "addr= mask= gw= dns= metric=600 source= "
				 "ssid=Caf%%C3%%A9%%20%%3D bssid=aa:bb:cc:dd:ee:ff "
				 "freq=5180 signal=-61 security=wpa2-wpa3 "
				 "newkey=ignored\n"
				 "future record=ignored\n",
				 tok[0]);
			frame(fd, out);
		} else if (!strcmp(tok[1], "NETWORKS")) {
			snprintf(out, sizeof(out),
				 "%s OK\nnet iface=wlan0 ssid=Home security=wpa2 "
				 "signal=-48 freq=2412 bssid=aa:bb:cc:dd:ee:01 "
				 "count=2 known=1 current=1 autoconnect=1\n"
				 "net iface=wlan0 ssid=%%00%%FF security=open "
				 "signal=-88 freq=5745 bssid=aa:bb:cc:dd:ee:02 "
				 "count=1 known=0 current=0 autoconnect=0\n",
				 tok[0]);
			frame(fd, out);
		} else if (!strcmp(tok[1], "KNOWN")) {
			snprintf(out, sizeof(out),
				 "%s OK\nknown ssid=Home security=wpa3 "
				 "autoconnect=0 priority=-3 hidden=1 last=1700000000\n",
				 tok[0]);
			frame(fd, out);
		} else if (!strcmp(tok[1], "FORGET")) {
			snprintf(out, sizeof(out),
				 "%s ERR ENOENT no%%20such%%20saved%%0Anetwork\n",
				 tok[0]);
			frame(fd, out);
		} else if (!strcmp(tok[1], "SCAN")) {
			/* a reply with the wrong tag */
			frame(fd, "999 OK\n");
		} else {
			snprintf(out, sizeof(out), "%s OK\n", tok[0]);
			frame(fd, out);
		}
	}
	close(fd);
	return NULL;
}

static void *accept_thread(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_t t;
		int fd = accept(g_lfd, NULL, NULL);

		if (fd < 0)
			break;
		pthread_create(&t, NULL, conn_thread, (void *)(intptr_t)fd);
		pthread_detach(t);
	}
	return NULL;
}

static void start_fake(const char *dir)
{
	struct sockaddr_un sa;
	pthread_t t;

	/* a relative name: the scratch directory's path may be longer than
	 * a socket address holds */
	if (chdir(dir) < 0) {
		perror(dir);
		exit(2);
	}
	snprintf(g_path, sizeof(g_path), "nm.sock");
	unlink(g_path);
	g_lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strcpy(sa.sun_path, g_path);
	if (bind(g_lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    listen(g_lfd, 8) < 0) {
		perror("fake daemon");
		exit(2);
	}
	setenv("NETMGR_TEST_SOCKET", g_path, 1);
	pthread_create(&t, NULL, accept_thread, NULL);
	pthread_detach(t);
}

/* ---- API tests -------------------------------------------------------------------- */

static void test_api(void)
{
	nm_client *c = NULL, *ev = NULL;
	struct nm_status st;
	struct nm_network *nets = NULL;
	struct nm_known *kn = NULL;
	struct nm_event e;
	char disp[200];
	int r, n;

	CHECK(nm_open(&c) == 0 && c);
	CHECK(nm_may_modify(c) == 1);
	CHECK(nm_event_fd(c) == -1);
	CHECK(nm_event_read(c, &e) == -EINVAL);

	r = nm_status(c, &st);
	CHECK(r == 0 && st.n_ifaces == 2 && st.radio == NM_RADIO_ON &&
	      st.rfkill == 1 && !strcmp(st.primary, "eth0") && st.wifi_present);
	if (r == 0 && st.n_ifaces == 2) {
		const struct nm_iface *a = &st.ifaces[0], *b = &st.ifaces[1];
		const uint8_t *ip = (const uint8_t *)&a->addr;

		CHECK(a->kind == NM_KIND_WIRED && a->state == NM_STATE_CONNECTED &&
		      a->primary && a->metric == 100 && a->ndns == 2);
		CHECK(ip[0] == 192 && ip[1] == 168 && ip[2] == 1 && ip[3] == 20);
		CHECK(!strcmp(a->source, "kernel") && a->mac[5] == 0x56);
		CHECK(b->kind == NM_KIND_WIFI && b->state == NM_STATE_CONFIGURING &&
		      b->addr == 0 && b->ndns == 0 && b->freq == 5180 &&
		      b->signal == -61 && !strcmp(b->security, "wpa2-wpa3"));
		CHECK(b->ssid.len == 7 && !memcmp(b->ssid.bytes, "Caf\xc3\xa9 =", 7));
		CHECK(!strcmp(nm_ssid_display(&b->ssid, disp, sizeof(disp)),
			      "Caf\xc3\xa9 ="));
	}
	nm_status_free(&st);

	n = nm_wifi_networks(c, "wlan0", &nets);
	CHECK(n == 2);
	if (n == 2) {
		CHECK(nets[0].known && nets[0].current && nets[0].bars == 4 &&
		      nets[0].bss_count == 2 && nets[0].ssid.len == 4);
		CHECK(nets[1].ssid.len == 2 && nets[1].ssid.bytes[0] == 0 &&
		      nets[1].ssid.bytes[1] == 0xff && nets[1].bars == 0);
		CHECK(!strcmp(nm_ssid_display(&nets[1].ssid, disp, sizeof(disp)),
			      "\\x00\\xff"));
	}
	nm_free(nets);

	n = nm_known_list(c, &kn);
	CHECK(n == 1 && kn && kn[0].priority == -3 && kn[0].hidden &&
	      !kn[0].autoconnect && kn[0].last_connected == 1700000000 &&
	      !strcmp(kn[0].security, "wpa3"));
	nm_free(kn);

	/* connect: the password travels encoded, never as plain text */
	{
		struct nm_connect_params p;
		static const uint8_t ssid[] = { 'H', ' ', '=', 0, 0xff };

		memset(&p, 0, sizeof(p));
		p.ssid = ssid;
		p.ssid_len = sizeof(ssid);
		p.password = "pa ss=word\n";
		p.password_len = 11;
		p.autoconnect = 0;
		p.hidden = 1;
		CHECK(nm_wifi_connect(c, &p) == 0);
		CHECK(strstr(g_last_connect,
			     "CONNECT ssid=H%20%3D%00%FF password=pa%20ss%3Dword%0A "
			     "hidden=1 autoconnect=0"));
		p.ssid_len = 33;
		CHECK(nm_wifi_connect(c, &p) == -EINVAL);
		p.ssid_len = 0;
		CHECK(nm_wifi_connect(c, &p) == -EINVAL);
		p.ssid_len = 1;
		p.password_len = 129;
		CHECK(nm_wifi_connect(c, &p) == -EINVAL);
	}
	/* an error reply: code and message (control characters removed) */
	r = nm_known_forget(c, (const uint8_t *)"x", 1);
	CHECK(r == -ENOENT && !strcmp(nm_last_error(c),
				       "no such saved network"));
	CHECK(nm_known_priority(c, (const uint8_t *)"x", 1, 2000) == -ERANGE);
	CHECK(nm_wifi_radio(c, 0) == 0 && nm_airplane(c, 1) == 0 &&
	      nm_wifi_disconnect(c, NULL) == 0 &&
	      nm_known_autoconnect(c, (const uint8_t *)"x", 1, 1) == 0);
	/* a reply with the wrong tag: a protocol error */
	CHECK(nm_wifi_scan(c, NULL) == -EPROTO);
	nm_close(c);

	/* events */
	CHECK(nm_open_events(&ev) == 0 && ev);
	CHECK(nm_event_fd(ev) >= 0);
	{
		int got = 0, types[8] = { 0 };
		struct nm_event all[8];

		for (int round = 0; round < 100 && got < 4; round++) {
			struct pollfd p = { .fd = nm_event_fd(ev),
					    .events = POLLIN };

			while (got < 8 && (r = nm_event_read(ev, &e)) > 0) {
				all[got] = e;
				types[got++] = e.type;
			}
			CHECK(r >= 0);
			if (got < 4)
				poll(&p, 1, 100);
		}
		CHECK(got == 4);
		CHECK(types[0] == NM_EVENT_STATE &&
		      all[0].state == NM_STATE_CONNECTING &&
		      !strcmp(all[0].iface, "wlan0"));
		CHECK(types[1] == NM_EVENT_FAILED &&
		      all[1].reason == NM_FAIL_WRONG_PASSWORD &&
		      all[1].ssid.len == 4);
		CHECK(types[2] == NM_EVENT_RADIO &&
		      all[2].radio == NM_RADIO_HARD_BLOCKED && all[2].airplane);
		CHECK(types[3] == NM_EVENT_PRIMARY && all[3].primary[0] == 0);
		CHECK(nm_event_read(ev, &e) == 0); /* nothing more, no block */
	}
	/* requests on an event connection are refused */
	CHECK(nm_status(ev, &st) == -EINVAL);
	nm_close(ev);

	/* a reply frame larger than allowed */
	g_mode_bad_len = 1;
	CHECK(nm_open(&c) == 0);
	CHECK(nm_status(c, &st) == -EPROTO);
	nm_close(c);
	g_mode_bad_len = 0;

	/* nobody listening */
	setenv("NETMGR_TEST_SOCKET", "/nonexistent/netmgr.sock", 1);
	c = NULL;
	r = nm_open(&c);
	CHECK(r < 0 && !c);
	setenv("NETMGR_TEST_SOCKET", g_path, 1);
	CHECK(strlen(nm_strerror(-EPERM)) > 0 && strlen(nm_strerror(12345)) > 0);
}

/* ---- parser fuzz ---------------------------------------------------------------- */

static void test_parsers(void)
{
	static const char *const seeds[] = {
		"iface name=wlan0 kind=wifi state=connected carrier=1 primary=1 "
		"mac=02:00:00:00:00:01 addr=10.0.0.5 mask=255.255.255.0 "
		"gw=10.0.0.1 dns=10.0.0.1,1.1.1.1 metric=600 source=dhcp "
		"expires=1800000000 ssid=Home bssid=aa:bb:cc:dd:ee:ff freq=2412 "
		"signal=-50 security=wpa2",
		"net iface=wlan0 ssid=Home security=wpa2 signal=-48 freq=2412 "
		"bssid=aa:bb:cc:dd:ee:01 count=2 known=1 current=1 autoconnect=1",
		"known ssid=Home security=wpa3 autoconnect=0 priority=-3 hidden=1 "
		"last=1700000000",
		"radio wifi=on airplane=0 rfkill=1 primary=eth0",
	};
	struct nm_iface i;
	struct nm_network nw;
	struct nm_known k;
	struct nm_status st;
	struct nm_event e;
	char *tok[NMP_MAX_TOKENS];

	/* the seeds parse */
	for (int s = 0; s < 4; s++) {
		char b[512];
		int n;

		strcpy(b, seeds[s]);
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(n > 0);
		if (s == 0)
			CHECK(nm_parse_iface(tok, n, &i) == 0 && i.ndns == 2 &&
			      i.lease_expires == 1800000000);
		if (s == 1)
			CHECK(nm_parse_network(tok, n, &nw) == 0);
		if (s == 2)
			CHECK(nm_parse_known(tok, n, &k) == 0);
		if (s == 3)
			CHECK(nm_parse_radio(tok, n, &st) == 0);
	}
	/* malformed values */
	{
		char b[256];
		int n;

		strcpy(b, "iface name=x kind=wired state=bogus");
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(nm_parse_iface(tok, n, &i) < 0);
		strcpy(b, "iface name=x kind=wired state=connected "
			  "dns=1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4,5.5.5.5");
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(nm_parse_iface(tok, n, &i) < 0);
		strcpy(b, "iface name=x kind=wired state=connected addr=1.2.3.256");
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(nm_parse_iface(tok, n, &i) < 0);
		strcpy(b, "iface name=a%00b kind=wired state=connected");
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(nm_parse_iface(tok, n, &i) < 0);
		strcpy(b, "net iface=w ssid=123456789012345678901234567890123 "
			  "security=open");
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		CHECK(nm_parse_network(tok, n, &nw) < 0);
		CHECK(nm_parse_reply_head("5 OK", 5, b, sizeof(b)) == 0);
		CHECK(nm_parse_reply_head("6 OK", 5, b, sizeof(b)) == -EPROTO);
		CHECK(nm_parse_reply_head("5 ERR EPERM no", 5, b, sizeof(b)) ==
			      -EPERM &&
		      !strcmp(b, "no"));
		CHECK(nm_parse_reply_head("5 ERR", 5, b, sizeof(b)) == -EPROTO);
	}
	for (int iter = 0; iter < 100000; iter++) {
		char b[600];
		int s = (int)(rnd() % 4), n;
		size_t len = strlen(seeds[s]);

		memcpy(b, seeds[s], len + 1);
		for (int m = (int)(rnd() % 6); m > 0; m--)
			b[rnd() % len] = (char)(rnd() % 3 ? 0x21 + rnd() % 94 :
							    rnd());
		if (rnd() % 4 == 0)
			b[rnd() % (len + 1)] = 0;
		n = nmp_split(b, tok, NMP_MAX_TOKENS);
		if (n > 0) {
			(void)nm_parse_iface(tok, n, &i);
			(void)nm_parse_network(tok, n, &nw);
			(void)nm_parse_known(tok, n, &k);
			(void)nm_parse_radio(tok, n, &st);
		}
		{
			char ev[700];
			int l = snprintf(ev, sizeof(ev), "0 EVENT %s\n%s",
					 rnd() % 2 ? "state iface=a state=connected" :
						     "failed iface=a reason=timeout",
					 b);

			for (int m = (int)(rnd() % 4); m > 0; m--)
				ev[rnd() % (size_t)l] = (char)rnd();
			(void)nm_parse_event(ev, (size_t)l, &e);
		}
		{
			struct nm_ssid sd;
			static char d[40], big[200];

			sd.len = (uint8_t)(rnd() % 33);
			for (int q = 0; q < 32; q++)
				sd.bytes[q] = (uint8_t)rnd();
			(void)nm_ssid_display(&sd, d, 1 + rnd() % sizeof(d));
			(void)nm_ssid_display(&sd, big, sizeof(big));
		}
	}
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";

	start_fake(dir);
	test_api();
	test_parsers();
	printf("libnetmgr: %d checks, %d failed\n", g_checks, g_fail);
	close(g_lfd);
	unlink(g_path);
	return g_fail ? 1 : 0;
}
