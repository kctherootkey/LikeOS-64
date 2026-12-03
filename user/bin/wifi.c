/*
 * wifi - Wi-Fi from the command line, through the network manager
 * (netmgrd, via libnetmgr).
 *
 *   wifi [status]                      interfaces, addresses, the connection
 *   wifi list [-i IF]                  networks in range (last scan)
 *   wifi scan [-i IF]                  scan now, then list
 *   wifi connect SSID [options]        connect (and save once it works)
 *        --password-stdin              read the password from standard input
 *        --hidden                      the network does not broadcast its name
 *        --security open|owe|wpa2|wpa3|wpa2-wpa3
 *        --no-autoconnect              do not connect to it automatically
 *        --ask                         ask for a (new) password even when
 *                                      one is saved
 *        --no-wait                     do not wait for the outcome
 *        -i IF                         the Wi-Fi interface
 *      Without --password-stdin a password is asked for (not echoed) when
 *      the network needs one and none is saved.  A password is never taken
 *      from the command line: other users could read it there.
 *   wifi disconnect [-i IF]
 *   wifi known                         saved networks
 *   wifi forget SSID
 *   wifi autoconnect SSID on|off
 *   wifi priority SSID N               -1000..1000, higher first
 *   wifi radio on|off                  the Wi-Fi switch
 *   wifi airplane on|off
 *
 * An SSID given with -x is hexadecimal (for names with unusual bytes).
 * Changes need root or the user logged in at the console.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <netmgr/netmgr.h>
#include <netmgr/proto.h>

static const char *g_prog = "wifi";

static void usage(FILE *f)
{
	fprintf(f,
		"usage: wifi [status]\n"
		"       wifi list|scan [-i IF]\n"
		"       wifi connect [-x] SSID [--password-stdin] [--hidden]\n"
		"                    [--security open|owe|wpa2|wpa3|wpa2-wpa3]\n"
		"                    [--ask] [--no-autoconnect] [--no-wait] [-i IF]\n"
		"       wifi disconnect [-i IF]\n"
		"       wifi known\n"
		"       wifi forget [-x] SSID\n"
		"       wifi autoconnect [-x] SSID on|off\n"
		"       wifi priority [-x] SSID N\n"
		"       wifi radio on|off\n"
		"       wifi airplane on|off\n");
}

static int fail(int err, nm_client *c)
{
	const char *m = c ? nm_last_error(c) : "";

	fprintf(stderr, "%s: %s\n", g_prog, *m ? m : nm_strerror(err));
	return 1;
}

static nm_client *open_or_die(void)
{
	nm_client *c = NULL;
	int r = nm_open(&c);

	if (r < 0) {
		fprintf(stderr, "%s: cannot reach the network manager: %s\n",
			g_prog, nm_strerror(r));
		exit(1);
	}
	return c;
}

static void wipe(void *p, size_t n)
{
	volatile unsigned char *v = p;

	while (n--)
		*v++ = 0;
}

static int hexv(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* An SSID argument: text, or hex with -x.  Length or -1. */
static int parse_ssid(const char *arg, int hex, uint8_t out[32])
{
	size_t n = strlen(arg);

	if (!hex) {
		if (n < 1 || n > 32)
			return -1;
		memcpy(out, arg, n);
		return (int)n;
	}
	if (n < 2 || n > 64 || (n & 1))
		return -1;
	for (size_t i = 0; i < n; i += 2) {
		int h = hexv(arg[i]), l = hexv(arg[i + 1]);

		if (h < 0 || l < 0)
			return -1;
		out[i / 2] = (uint8_t)(h << 4 | l);
	}
	return (int)(n / 2);
}

static const char *ip(uint32_t a, char *b)
{
	const uint8_t *p = (const uint8_t *)&a;

	snprintf(b, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
	return b;
}

static int prefix_len(uint32_t nbo)
{
	const uint8_t *p = (const uint8_t *)&nbo;
	uint32_t m = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
		     (uint32_t)p[2] << 8 | p[3];
	int n = 0;

	while (n < 32 && (m & (0x80000000u >> n)))
		n++;
	return n;
}

static const char *bars(int dbm)
{
	static const char *const b[] = { "....", "#...", "##..", "###.",
					 "####" };

	return b[nm_signal_bars(dbm)];
}

static const char *sec_name(const char *s)
{
	if (!strcmp(s, NMP_SEC_OPEN))
		return "open";
	if (!strcmp(s, NMP_SEC_OWE))
		return "enhanced open";
	if (!strcmp(s, NMP_SEC_WPA2))
		return "WPA2";
	if (!strcmp(s, NMP_SEC_WPA3))
		return "WPA3";
	if (!strcmp(s, NMP_SEC_WPA2_WPA3))
		return "WPA2/WPA3";
	if (!strcmp(s, NMP_SEC_ENTERPRISE))
		return "enterprise";
	if (!strcmp(s, NMP_SEC_WEP))
		return "WEP";
	return s;
}

static int channel(int freq)
{
	if (freq == 2484)
		return 14;
	if (freq >= 2412 && freq < 2484)
		return (freq - 2407) / 5;
	if (freq >= 5955 && freq <= 7115)
		return (freq - 5950) / 5;
	if (freq >= 5000 && freq < 5925)
		return (freq - 5000) / 5;
	return 0;
}

/* ---- commands ------------------------------------------------------------------- */

static int cmd_status(void)
{
	nm_client *c = open_or_die();
	struct nm_status st;
	int r = nm_status(c, &st);

	if (r < 0)
		return fail(r, c);
	printf("Wi-Fi: %s%s%s\n",
	       st.radio == NM_RADIO_ON  ? "on" :
	       st.radio == NM_RADIO_OFF ? "off" :
					  "off (hardware switch)",
	       st.airplane ? ", airplane mode" : "",
	       st.rfkill ? "" : " (no kernel radio switch)");
	printf("Primary connection: %s\n", st.primary[0] ? st.primary : "none");
	for (size_t k = 0; k < st.n_ifaces; k++) {
		const struct nm_iface *i = &st.ifaces[k];
		char a[16], b[16];

		printf("\n%s (%s): %s%s\n", i->name,
		       i->kind == NM_KIND_WIFI ? "Wi-Fi" : "wired",
		       nm_state_name(i->state), i->primary ? ", primary" : "");
		if (i->kind == NM_KIND_WIFI && i->ssid.len) {
			char s[200];

			printf("  network   %s\n",
			       nm_ssid_display(&i->ssid, s, sizeof(s)));
			if (i->signal)
				printf("  signal    %s %d dBm\n", bars(i->signal),
				       i->signal);
			if (i->freq)
				printf("  channel   %d (%d MHz)\n",
				       channel(i->freq), i->freq);
			if (i->security[0])
				printf("  security  %s\n",
				       sec_name(i->security));
		}
		if (i->addr) {
			printf("  address   %s/%d", ip(i->addr, a),
			       prefix_len(i->netmask));
			if (i->source[0])
				printf(" (%s)", !strcmp(i->source, "dhcp") ?
							"DHCP" :
							"set by the system");
			printf("\n");
		}
		if (i->gateway)
			printf("  gateway   %s\n", ip(i->gateway, b));
		for (int d = 0; d < i->ndns; d++)
			printf("  DNS       %s\n", ip(i->dns[d], a));
		printf("  hardware  %02x:%02x:%02x:%02x:%02x:%02x\n", i->mac[0],
		       i->mac[1], i->mac[2], i->mac[3], i->mac[4], i->mac[5]);
	}
	nm_status_free(&st);
	nm_close(c);
	return 0;
}

static int print_list(nm_client *c, const char *iface)
{
	struct nm_network *n = NULL;
	int cnt = nm_wifi_networks(c, iface, &n);

	if (cnt < 0)
		return fail(cnt, c);
	if (cnt == 0) {
		printf("No networks found (yet).\n");
		nm_free(n);
		return 0;
	}
	printf("   %-32s  %-13s  %-14s  %-4s  %s\n", "NETWORK", "SECURITY",
	       "SIGNAL", "CHAN", "");
	for (int k = 0; k < cnt; k++) {
		char s[200], sig[24];

		snprintf(sig, sizeof(sig), "%s %d dBm", bars(n[k].signal),
			 n[k].signal);
		printf("%s  %-32s  %-13s  %-14s  %-4d  %s\n",
		       n[k].current ? " *" : "  ",
		       nm_ssid_display(&n[k].ssid, s, sizeof(s)),
		       sec_name(n[k].security), sig, channel(n[k].freq),
		       n[k].known ? (n[k].autoconnect ? "saved" :
							 "saved, manual") :
				    "");
	}
	nm_free(n);
	return 0;
}

static int cmd_list(const char *iface)
{
	nm_client *c = open_or_die();
	int r = print_list(c, iface);

	nm_close(c);
	return r;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Wait for an event that `want' accepts; 1, 0 on timeout, -errno. */
static int wait_event(nm_client *ev, uint64_t ms,
		      int (*want)(const struct nm_event *, void *),
		      void *ctx, struct nm_event *out)
{
	uint64_t deadline = mono_ms() + ms;

	for (;;) {
		struct pollfd p = { .fd = nm_event_fd(ev), .events = POLLIN };
		uint64_t now = mono_ms();
		int r;

		while ((r = nm_event_read(ev, out)) > 0)
			if (want(out, ctx))
				return 1;
		if (r < 0)
			return r;
		if (now >= deadline)
			return 0;
		(void)poll(&p, 1, (int)(deadline - now));
	}
}

static int want_scan(const struct nm_event *e, void *ctx)
{
	const char *iface = ctx;

	return e->type == NM_EVENT_SCAN && (!iface || !strcmp(e->iface, iface));
}

static int cmd_scan(const char *iface)
{
	nm_client *c = open_or_die(), *ev = NULL;
	struct nm_event e;
	int r;

	if (nm_open_events(&ev) < 0)
		ev = NULL;
	r = nm_wifi_scan(c, iface);
	if (r < 0) {
		r = fail(r, c);
		nm_close(ev);
		nm_close(c);
		return r;
	}
	if (ev) {
		printf("Scanning...\n");
		(void)wait_event(ev, 15000, want_scan, (void *)iface, &e);
		nm_close(ev);
	}
	r = print_list(c, iface);
	nm_close(c);
	return r;
}

/* A password from the terminal, not echoed.  Length or -1. */
static long ask_password(const char *prompt, char *buf, size_t cap)
{
	struct termios old, raw;
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	size_t n = 0;
	int have_tio;

	if (fd < 0)
		return -1;
	have_tio = tcgetattr(fd, &old) == 0;
	if (have_tio) {
		raw = old;
		raw.c_lflag &= ~(tcflag_t)ECHO;
		raw.c_lflag |= ECHONL;
		(void)tcsetattr(fd, TCSAFLUSH, &raw);
	}
	if (write(fd, prompt, strlen(prompt)) < 0) {
		/* the prompt is a courtesy */
	}
	for (;;) {
		char ch;
		ssize_t r = read(fd, &ch, 1);

		if (r <= 0 || ch == '\n' || ch == '\r')
			break;
		if (n + 1 < cap)
			buf[n++] = ch;
		else
			n = cap; /* too long: refused below */
	}
	if (have_tio)
		(void)tcsetattr(fd, TCSAFLUSH, &old);
	close(fd);
	if (n >= cap) {
		wipe(buf, cap);
		return -1;
	}
	buf[n] = '\0';
	return (long)n;
}

static long read_stdin_password(char *buf, size_t cap)
{
	size_t n = 0;

	for (;;) {
		char ch;
		ssize_t r = read(0, &ch, 1);

		if (r <= 0 || ch == '\n')
			break;
		if (n + 1 >= cap) {
			wipe(buf, cap);
			return -1;
		}
		buf[n++] = ch;
	}
	if (n && buf[n - 1] == '\r')
		n--;
	buf[n] = '\0';
	return (long)n;
}

struct conn_wait {
	const char *iface;
	const uint8_t *ssid;
	int len;
};

static int want_outcome(const struct nm_event *e, void *ctx)
{
	struct conn_wait *w = ctx;

	if (w->iface && strcmp(e->iface, w->iface))
		return 0;
	if (e->type == NM_EVENT_CONNECTED)
		return e->ssid.len == w->len &&
		       !memcmp(e->ssid.bytes, w->ssid, (size_t)w->len);
	if (e->type == NM_EVENT_FAILED)
		return !e->ssid.len || (e->ssid.len == w->len &&
					!memcmp(e->ssid.bytes, w->ssid,
						(size_t)w->len));
	return 0;
}

static const char *fail_text(int reason)
{
	switch (reason) {
	case NM_FAIL_WRONG_PASSWORD:
		return "wrong password";
	case NM_FAIL_NOT_FOUND:
		return "the network is not in range";
	case NM_FAIL_TIMEOUT:
		return "timed out";
	case NM_FAIL_REJECTED:
		return "the access point refused the connection";
	case NM_FAIL_NO_ADDRESS:
		return "connected, but no address from DHCP (still trying)";
	case NM_FAIL_SUPPLICANT:
		return "the Wi-Fi supplicant stopped";
	default:
		return "cancelled or failed";
	}
}

static int cmd_connect(int argc, char **argv)
{
	struct nm_connect_params p;
	uint8_t ssid[32];
	char pw[160], disp[200];
	struct nm_ssid sd;
	const char *iface = NULL, *ssid_arg = NULL, *sec = NULL;
	int hex = 0, from_stdin = 0, hidden = 0, noauto = 0, nowait = 0;
	int ask = 0;
	int sl, r, need_pw = 0, known = 0, found = 0;
	long pl = -1;
	nm_client *c, *ev = NULL;

	for (int k = 0; k < argc; k++) {
		if (!strcmp(argv[k], "--password-stdin"))
			from_stdin = 1;
		else if (!strcmp(argv[k], "--hidden"))
			hidden = 1;
		else if (!strcmp(argv[k], "--no-autoconnect"))
			noauto = 1;
		else if (!strcmp(argv[k], "--no-wait"))
			nowait = 1;
		else if (!strcmp(argv[k], "--ask"))
			ask = 1;
		else if (!strcmp(argv[k], "-x"))
			hex = 1;
		else if (!strcmp(argv[k], "--security") && k + 1 < argc)
			sec = argv[++k];
		else if (!strcmp(argv[k], "-i") && k + 1 < argc)
			iface = argv[++k];
		else if (!strncmp(argv[k], "--password", 10)) {
			fprintf(stderr,
				"%s: a password is not taken from the command "
				"line (other users can read it there); use "
				"--password-stdin or answer the prompt\n",
				g_prog);
			return 2;
		} else if (argv[k][0] == '-' && argv[k][1]) {
			usage(stderr);
			return 2;
		} else if (!ssid_arg)
			ssid_arg = argv[k];
		else {
			usage(stderr);
			return 2;
		}
	}
	if (!ssid_arg || (sl = parse_ssid(ssid_arg, hex, ssid)) < 0) {
		fprintf(stderr, "%s: an SSID has 1 to 32 bytes\n", g_prog);
		return 2;
	}
	sd.len = (uint8_t)sl;
	memcpy(sd.bytes, ssid, (size_t)sl);
	nm_ssid_display(&sd, disp, sizeof(disp));
	c = open_or_die();

	/* does it need a password we do not have? */
	{
		struct nm_network *n = NULL;
		struct nm_known *kl = NULL;
		int cnt = nm_wifi_networks(c, iface, &n), kc;

		for (int k = 0; k < cnt; k++)
			if (n[k].ssid.len == sl &&
			    !memcmp(n[k].ssid.bytes, ssid, (size_t)sl)) {
				found = 1;
				if (strcmp(n[k].security, NMP_SEC_OPEN) &&
				    strcmp(n[k].security, NMP_SEC_OWE))
					need_pw = 1;
			}
		nm_free(n);
		kc = nm_known_list(c, &kl);
		for (int k = 0; k < kc; k++)
			if (kl[k].ssid.len == sl &&
			    !memcmp(kl[k].ssid.bytes, ssid, (size_t)sl))
				known = 1;
		nm_free(kl);
		if (sec)
			need_pw = strcmp(sec, NMP_SEC_OPEN) &&
				  strcmp(sec, NMP_SEC_OWE);
		else if (!found && !known)
			need_pw = 1; /* not in range: ask, Enter for none */
	}
	if (from_stdin) {
		pl = read_stdin_password(pw, sizeof(pw));
		if (pl < 0) {
			fprintf(stderr, "%s: the password is too long\n",
				g_prog);
			nm_close(c);
			return 1;
		}
	} else if ((need_pw && !known) || ask) {
		char prompt[260];

		snprintf(prompt, sizeof(prompt), "Password for %s%s: ", disp,
			 found ? "" : " (Enter: none)");
		pl = ask_password(prompt, pw, sizeof(pw));
		if (pl < 0) {
			fprintf(stderr,
				"%s: cannot read a password (no terminal? use "
				"--password-stdin)\n",
				g_prog);
			nm_close(c);
			return 1;
		}
	}
	if (!nowait && nm_open_events(&ev) < 0)
		ev = NULL;
	memset(&p, 0, sizeof(p));
	p.iface = iface;
	p.ssid = ssid;
	p.ssid_len = (size_t)sl;
	p.password = pl > 0 ? pw : NULL;
	p.password_len = pl > 0 ? (size_t)pl : 0;
	p.security = sec;
	p.hidden = hidden;
	p.autoconnect = noauto ? 0 : -1;
	r = nm_wifi_connect(c, &p);
	wipe(pw, sizeof(pw));
	if (r < 0) {
		r = fail(r, c);
		nm_close(ev);
		nm_close(c);
		return r;
	}
	if (!ev) {
		printf("Connecting to %s.\n", disp);
		nm_close(c);
		return 0;
	}
	printf("Connecting to %s...\n", disp);
	{
		struct conn_wait w = { iface, ssid, sl };
		struct nm_event e;
		int got = wait_event(ev, 60000, want_outcome, &w, &e);

		nm_close(ev);
		if (got <= 0) {
			printf("No answer yet; see \"wifi status\".\n");
			nm_close(c);
			return got < 0 ? 1 : 0;
		}
		if (e.type == NM_EVENT_FAILED) {
			fprintf(stderr, "%s: %s: %s\n", g_prog, disp,
				fail_text(e.reason));
			nm_close(c);
			return e.reason == NM_FAIL_NO_ADDRESS ? 0 : 1;
		}
	}
	{
		struct nm_status st;

		if (nm_status(c, &st) == 0) {
			for (size_t k = 0; k < st.n_ifaces; k++) {
				const struct nm_iface *i = &st.ifaces[k];
				char a[16];

				if (i->kind == NM_KIND_WIFI && i->addr &&
				    i->ssid.len == sl &&
				    !memcmp(i->ssid.bytes, ssid, (size_t)sl))
					printf("Connected: %s, address %s/%d\n",
					       i->name, ip(i->addr, a),
					       prefix_len(i->netmask));
			}
			nm_status_free(&st);
		}
	}
	nm_close(c);
	return 0;
}

static int cmd_known(void)
{
	nm_client *c = open_or_die();
	struct nm_known *k = NULL;
	int n = nm_known_list(c, &k);

	if (n < 0)
		return fail(n, c);
	if (!n)
		printf("No saved networks.\n");
	else
		printf("%-32s  %-10s  %-11s  %-8s  %s\n", "NETWORK", "SECURITY",
		       "AUTOMATIC", "PRIORITY", "LAST USED");
	for (int i = 0; i < n; i++) {
		char s[200], when[32] = "never";

		if (k[i].last_connected > 0) {
			time_t t = (time_t)k[i].last_connected;
			struct tm tm;

			if (localtime_r(&t, &tm))
				strftime(when, sizeof(when), "%Y-%m-%d %H:%M",
					 &tm);
		}
		printf("%-32s  %-10s  %-11s  %-8d  %s%s\n",
		       nm_ssid_display(&k[i].ssid, s, sizeof(s)),
		       sec_name(k[i].security), k[i].autoconnect ? "yes" : "no",
		       k[i].priority, when, k[i].hidden ? "  (hidden)" : "");
	}
	nm_free(k);
	nm_close(c);
	return 0;
}

static int onoff(const char *s)
{
	if (s && (!strcmp(s, "on") || !strcmp(s, "1") || !strcmp(s, "yes")))
		return 1;
	if (s && (!strcmp(s, "off") || !strcmp(s, "0") || !strcmp(s, "no")))
		return 0;
	return -1;
}

/* forget / autoconnect / priority: [-x] SSID [value] */
static int cmd_ssid_op(const char *op, int argc, char **argv)
{
	uint8_t ssid[32];
	int hex = 0, a = 0, sl, r = 0;
	nm_client *c;

	if (a < argc && !strcmp(argv[a], "-x")) {
		hex = 1;
		a++;
	}
	if (a >= argc || (sl = parse_ssid(argv[a], hex, ssid)) < 0) {
		usage(stderr);
		return 2;
	}
	a++;
	if (!strcmp(op, "forget")) {
		if (a != argc) {
			usage(stderr);
			return 2;
		}
		c = open_or_die();
		r = nm_known_forget(c, ssid, (size_t)sl);
	} else if (!strcmp(op, "autoconnect")) {
		int on = a + 1 == argc ? onoff(argv[a]) : -1;

		if (on < 0) {
			usage(stderr);
			return 2;
		}
		c = open_or_die();
		r = nm_known_autoconnect(c, ssid, (size_t)sl, on);
	} else {
		char *end = NULL;
		long v = a + 1 == argc ? strtol(argv[a], &end, 10) : 0;

		if (a + 1 != argc || !end || *end || v < -1000 || v > 1000) {
			usage(stderr);
			return 2;
		}
		c = open_or_die();
		r = nm_known_priority(c, ssid, (size_t)sl, (int)v);
	}
	if (r < 0)
		return fail(r, c);
	nm_close(c);
	return 0;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";
	const char *iface = NULL;

	if (argc > 2 && (!strcmp(cmd, "list") || !strcmp(cmd, "scan") ||
			 !strcmp(cmd, "disconnect"))) {
		if (argc != 4 || strcmp(argv[2], "-i")) {
			usage(stderr);
			return 2;
		}
		iface = argv[3];
	}
	if (!strcmp(cmd, "status") && argc <= 2)
		return cmd_status();
	if (!strcmp(cmd, "list"))
		return cmd_list(iface);
	if (!strcmp(cmd, "scan"))
		return cmd_scan(iface);
	if (!strcmp(cmd, "connect"))
		return cmd_connect(argc - 2, argv + 2);
	if (!strcmp(cmd, "disconnect")) {
		nm_client *c = open_or_die();
		int r = nm_wifi_disconnect(c, iface);

		if (r < 0)
			return fail(r, c);
		nm_close(c);
		return 0;
	}
	if (!strcmp(cmd, "known") && argc == 2)
		return cmd_known();
	if (!strcmp(cmd, "forget") || !strcmp(cmd, "autoconnect") ||
	    !strcmp(cmd, "priority"))
		return cmd_ssid_op(cmd, argc - 2, argv + 2);
	if ((!strcmp(cmd, "radio") || !strcmp(cmd, "airplane")) && argc == 3) {
		int on = onoff(argv[2]);
		nm_client *c;
		int r;

		if (on < 0) {
			usage(stderr);
			return 2;
		}
		c = open_or_die();
		r = !strcmp(cmd, "radio") ? nm_wifi_radio(c, on) :
					    nm_airplane(c, on);
		if (r < 0)
			return fail(r, c);
		nm_close(c);
		return 0;
	}
	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help") ||
	    !strcmp(cmd, "help")) {
		usage(stdout);
		return 0;
	}
	usage(stderr);
	return 2;
}
