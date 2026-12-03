/*
 * netmgrd host unit tests (see Makefile).  Run with a scratch directory:
 *   test_netmgrd <scratch-dir>
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "netmgrd.h"
#include "policy.h"
#include "psk.h"

static int g_fail, g_checks;
static const char *g_scratch;

#define CHECK(c)                                                         \
	do {                                                             \
		g_checks++;                                              \
		if (!(c)) {                                              \
			g_fail++;                                        \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #c);                           \
		}                                                        \
	} while (0)

static uint64_t g_rng = 0x1234567887654321ull;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)g_rng;
}

static void hex(const uint8_t *p, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", p[i]);
}

/* ======================================================================
 * Stubs for requests.c (the rest of the daemon)
 * ====================================================================== */

struct iface *g_ifaces;
struct known_net *g_known;
struct radio_state g_radio = { 1, 0 };
int g_rfkill_present;
static int g_stub_may;
static int g_stub_connects, g_stub_scans, g_stub_radio_changes;
static uint8_t g_stub_last_pw[200];
static size_t g_stub_last_pwlen;

int stub_auth_may_modify(uint32_t uid, int32_t pid)
{
	(void)pid;
	return uid == 0 || g_stub_may;
}

int stub_state_save(const char *dir, const char *name,
		    const struct radio_state *st)
{
	(void)dir;
	(void)name;
	(void)st;
	return 0;
}

const char *radio_word(void)
{
	return g_radio.wifi_enabled ? "on" : "off";
}

const char *iface_primary_name(void)
{
	return "";
}

int iface_metric(const struct iface *i)
{
	return i->kind == NM_KIND_WIFI ? METRIC_WIFI : METRIC_WIRED;
}

void netcfg_kernel_info(const char *ifname, uint32_t *dns, uint32_t *gw)
{
	(void)ifname;
	*dns = *gw = 0;
}

struct iface *iface_by_name(const char *name)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (!strcmp(i->name, name))
			return i;
	return NULL;
}

struct iface *iface_first_wifi(void)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->wifi)
			return i;
	return NULL;
}

int wifi_scan(struct iface *i)
{
	(void)i;
	g_stub_scans++;
	return 0;
}

int wifi_connect(struct iface *i, const uint8_t *ssid, int ssid_len,
		 const char *password, size_t plen, const char *security,
		 int hidden, int autoconnect, const char **msg)
{
	(void)i;
	(void)ssid;
	(void)ssid_len;
	(void)security;
	(void)hidden;
	(void)autoconnect;
	*msg = "";
	g_stub_connects++;
	g_stub_last_pwlen = password ? plen : 0;
	if (password && plen <= sizeof(g_stub_last_pw))
		memcpy(g_stub_last_pw, password, plen);
	return 0;
}

int wifi_disconnect(struct iface *i)
{
	(void)i;
	return 0;
}

int wifi_forget(const uint8_t *ssid, int len)
{
	(void)ssid;
	(void)len;
	return -ENOENT;
}

int wifi_set_autoconnect(const uint8_t *ssid, int len, int on)
{
	(void)ssid;
	(void)len;
	(void)on;
	return -ENOENT;
}

int wifi_set_priority(const uint8_t *ssid, int len, int prio)
{
	(void)ssid;
	(void)len;
	(void)prio;
	return -ENOENT;
}

void iface_recompute(void)
{
}

void rfkill_apply(void)
{
}

void wifi_radio_changed(void)
{
	g_stub_radio_changes++;
}

void event_radio(void)
{
}

struct known_net *known_find(const uint8_t *ssid, int len)
{
	for (struct known_net *k = g_known; k; k = k->next)
		if (k->ssid_len == len && !memcmp(k->ssid, ssid, (size_t)len))
			return k;
	return NULL;
}

/* ======================================================================
 * DHCP: a scripted server
 * ====================================================================== */

#define SRV 0x0a000001u /* 10.0.0.1 */

struct sent {
	uint8_t pkt[DHCP_PKT_MAX];
	size_t len;
	uint32_t dst, src;
	uint64_t at;
};

static struct sent g_sent[64];
static int g_nsent;
static uint64_t g_now;
static int g_bound, g_renewed, g_unbound, g_unbound_why;
static struct dhcp_lease g_lease;

static int t_send(void *ctx, const uint8_t *pkt, size_t len, uint32_t dst,
		  uint32_t src)
{
	(void)ctx;
	if (g_nsent < 64) {
		memcpy(g_sent[g_nsent].pkt, pkt, len);
		g_sent[g_nsent].len = len;
		g_sent[g_nsent].dst = dst;
		g_sent[g_nsent].src = src;
		g_sent[g_nsent].at = g_now;
		g_nsent++;
	}
	return 0;
}

static void t_bound(void *ctx, const struct dhcp_lease *l, int renewed)
{
	(void)ctx;
	g_bound++;
	if (renewed)
		g_renewed++;
	g_lease = *l;
}

static void t_unbound(void *ctx, int why)
{
	(void)ctx;
	g_unbound++;
	g_unbound_why = why;
}

static uint32_t t_rand(void *ctx)
{
	(void)ctx;
	return rnd();
}

static const struct dhcp_ops g_tops = { t_send, t_bound, t_unbound, t_rand };
static const uint8_t g_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

/* An option of a client message (whole option area, no overload). */
static const uint8_t *find_opt(const uint8_t *p, size_t len, uint8_t code,
			       size_t *olen)
{
	size_t i = 240;

	while (i + 1 < len) {
		if (p[i] == 0) {
			i++;
			continue;
		}
		if (p[i] == 255)
			break;
		if (p[i] == code) {
			*olen = p[i + 1];
			return p + i + 2;
		}
		i += 2u + p[i + 1];
	}
	return NULL;
}

static int msg_type(const struct sent *s)
{
	size_t l = 0;
	const uint8_t *o = find_opt(s->pkt, s->len, 53, &l);

	return o && l == 1 ? o[0] : -1;
}

static uint32_t req_ip(const struct sent *s)
{
	size_t l = 0;
	const uint8_t *o = find_opt(s->pkt, s->len, 50, &l);

	return o && l == 4 ? rd32(o) : 0;
}

static uint32_t sid(const struct sent *s)
{
	size_t l = 0;
	const uint8_t *o = find_opt(s->pkt, s->len, 54, &l);

	return o && l == 4 ? rd32(o) : 0;
}

/* The search list "lan.example example.org" with compression. */
static const uint8_t g_opt119[] = { 3,	 'l', 'a', 'n', 7, 'e', 'x', 'a',
				    'm', 'p', 'l', 'e', 0,   7,	  'e', 'x',
				    'a', 'm', 'p', 'l', 'e', 3,	  'o', 'r',
				    'g', 0 };

static size_t srv_build(uint8_t *b, uint8_t type, uint32_t xid, uint32_t yi,
			int full, uint32_t lease)
{
	size_t o = 240;

	memset(b, 0, 600);
	b[0] = 2;
	b[1] = 1;
	b[2] = 6;
	wr32(b + 4, xid);
	wr32(b + 16, yi);
	memcpy(b + 28, g_mac, 6);
	wr32(b + 236, 0x63825363u);
	b[o++] = 53;
	b[o++] = 1;
	b[o++] = type;
	b[o++] = 54;
	b[o++] = 4;
	wr32(b + o, SRV);
	o += 4;
	if (type == DHCPNAK) {
		b[o++] = 255;
		return o;
	}
	b[o++] = 51;
	b[o++] = 4;
	wr32(b + o, lease);
	o += 4;
	b[o++] = 1;
	b[o++] = 4;
	wr32(b + o, 0xffffff00u);
	o += 4;
	b[o++] = 3;
	b[o++] = 4;
	wr32(b + o, SRV);
	o += 4;
	b[o++] = 6;
	b[o++] = 8;
	wr32(b + o, 0x0a000035u);
	wr32(b + o + 4, 0x08080808u);
	o += 8;
	if (full) {
		b[o++] = 15;
		b[o++] = 3;
		memcpy(b + o, "lan", 3);
		o += 3;
		b[o++] = 26;
		b[o++] = 2;
		b[o++] = 0x05;
		b[o++] = 0x78; /* 1400 */
		b[o++] = 119;
		b[o++] = sizeof(g_opt119);
		memcpy(b + o, g_opt119, sizeof(g_opt119));
		o += sizeof(g_opt119);
		/* 121: 0/0 via 10.0.0.254, 192.168.5.0/24 via 10.0.0.2 */
		b[o++] = 121;
		b[o++] = 5 + 8;
		b[o++] = 0;
		wr32(b + o, 0x0a0000feu);
		o += 4;
		b[o++] = 24;
		b[o++] = 192;
		b[o++] = 168;
		b[o++] = 5;
		wr32(b + o, 0x0a000002u);
		o += 4;
	}
	b[o++] = 255;
	return o < 300 ? 300 : o;
}

static uint32_t last_xid(void)
{
	return rd32(g_sent[g_nsent - 1].pkt + 4);
}

static void reset_dhcp_log(void)
{
	g_nsent = 0;
	g_bound = g_renewed = g_unbound = 0;
	g_unbound_why = 0;
	memset(&g_lease, 0, sizeof(g_lease));
}

/* Run timers up to `until' (ms). */
static void run_until(struct dhcp_client *c, uint64_t until)
{
	for (int guard = 0; guard < 10000; guard++) {
		uint64_t d = dhcp_deadline(c);

		if (!d || d > until || d == UINT64_MAX)
			break;
		g_now = d;
		dhcp_timer(c, g_now);
	}
	g_now = until;
}

static void deliver(struct dhcp_client *c, const uint8_t *p, size_t n)
{
	dhcp_input(c, g_now, p, n);
}

static void test_dhcp_basic(void)
{
	struct dhcp_client c;
	uint8_t b[600];
	uint64_t start;
	size_t n;

	reset_dhcp_log();
	g_now = 1000;
	dhcp_init(&c, g_mac, &g_tops, NULL);
	strcpy(c.hostname, "likeos");
	dhcp_start(&c, g_now, NULL);
	CHECK(c.state == DHCP_SELECTING);
	CHECK(g_nsent == 1 && msg_type(&g_sent[0]) == DHCPDISCOVER);
	CHECK(g_sent[0].dst == 0xffffffffu && g_sent[0].src == 0);
	CHECK(g_sent[0].len >= 300);
	CHECK(!memcmp(g_sent[0].pkt + 28, g_mac, 6));

	/* an OFFER with a wrong xid, a wrong MAC, no server id: ignored */
	n = srv_build(b, DHCPOFFER, last_xid() ^ 1, 0x0a000064u, 1, 3600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_SELECTING);
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 1, 3600);
	b[30] ^= 1;
	deliver(&c, b, n);
	CHECK(c.state == DHCP_SELECTING);
	/* an offer of 127.0.0.5: refused */
	n = srv_build(b, DHCPOFFER, last_xid(), 0x7f000005u, 1, 3600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_SELECTING);

	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 1, 3600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_REQUESTING);
	CHECK(g_nsent == 2 && msg_type(&g_sent[1]) == DHCPREQUEST);
	CHECK(req_ip(&g_sent[1]) == 0x0a000064u);
	CHECK(sid(&g_sent[1]) == SRV);
	CHECK(g_sent[1].dst == 0xffffffffu);
	CHECK(rd32(g_sent[1].pkt + 12) == 0); /* ciaddr */

	/* an ACK for another address than offered: ignored */
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000065u, 1, 3600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_REQUESTING);
	g_now += 50;
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000064u, 1, 3600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_BOUND);
	CHECK(g_bound == 1 && g_renewed == 0);
	CHECK(g_lease.addr == 0x0a000064u && g_lease.mask == 0xffffff00u);
	CHECK(g_lease.nrouters == 1 && g_lease.routers[0] == SRV);
	CHECK(g_lease.ndns == 2 && g_lease.dns[0] == 0x0a000035u &&
	      g_lease.dns[1] == 0x08080808u);
	CHECK(!strcmp(g_lease.domain, "lan"));
	CHECK(!strcmp(g_lease.search, "lan.example example.org"));
	CHECK(g_lease.mtu == 1400);
	CHECK(g_lease.nroutes == 2);
	CHECK(g_lease.routes[0].dst == 0 && g_lease.routes[0].mask == 0 &&
	      g_lease.routes[0].gw == 0x0a0000feu);
	CHECK(g_lease.routes[1].dst == 0xc0a80500u &&
	      g_lease.routes[1].mask == 0xffffff00u &&
	      g_lease.routes[1].gw == 0x0a000002u);
	CHECK(g_lease.lease_s == 3600 && g_lease.t1_s == 1800 &&
	      g_lease.t2_s == 3150);
	CHECK(g_lease.start_ms == 1000); /* the REQUEST's send time */
	CHECK(dhcp_deadline(&c) == 1000 + 1800 * 1000ull);

	/* T1: unicast renew to the server, from the leased address */
	reset_dhcp_log();
	run_until(&c, 1000 + 1800 * 1000ull);
	CHECK(c.state == DHCP_RENEWING);
	CHECK(g_nsent == 1 && msg_type(&g_sent[0]) == DHCPREQUEST);
	CHECK(g_sent[0].dst == SRV && g_sent[0].src == 0x0a000064u);
	CHECK(rd32(g_sent[0].pkt + 12) == 0x0a000064u);
	CHECK(req_ip(&g_sent[0]) == 0 && sid(&g_sent[0]) == 0);
	/* the next retransmission: half the time to T2 (675 s) */
	CHECK(dhcp_deadline(&c) == g_now + 675000);
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000064u, 0, 7200);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_BOUND && g_renewed == 1 && g_unbound == 0);
	CHECK(g_lease.lease_s == 7200 && g_lease.start_ms == g_now);

	/* no answer to renewals: rebinding at T2, broadcast */
	start = c.lease.start_ms;
	reset_dhcp_log();
	run_until(&c, start + 6300 * 1000ull);
	CHECK(c.state == DHCP_REBINDING);
	CHECK(g_nsent >= 2);
	CHECK(msg_type(&g_sent[g_nsent - 1]) == DHCPREQUEST);
	CHECK(g_sent[g_nsent - 1].dst == 0xffffffffu);
	for (int k = 0; k + 1 < g_nsent; k++)
		CHECK(g_sent[k].dst == SRV); /* renewals were unicast */
	/* retransmissions never closer than 60 s */
	for (int k = 1; k < g_nsent; k++)
		CHECK(g_sent[k].at - g_sent[k - 1].at >= 60000 ||
		      g_sent[k].at == start + 6300 * 1000ull);

	/* and expiry: the lease goes, DISCOVER again */
	reset_dhcp_log();
	run_until(&c, c.lease.start_ms + 7200 * 1000ull);
	CHECK(g_unbound == 1 && g_unbound_why == DHCP_END_EXPIRED);
	CHECK(c.state == DHCP_SELECTING);
	CHECK(msg_type(&g_sent[g_nsent - 1]) == DHCPDISCOVER);
	dhcp_stop(&c, g_now, 0);
	CHECK(dhcp_deadline(&c) == 0);
}

static void test_dhcp_backoff_nak_reboot(void)
{
	struct dhcp_client c;
	uint8_t b[600];
	size_t n;
	struct dhcp_lease rem;

	/* retransmissions 4, 8, 16, 32, 64, 64 s, each +-1 s */
	reset_dhcp_log();
	g_now = 0;
	dhcp_init(&c, g_mac, &g_tops, NULL);
	dhcp_start(&c, g_now, NULL);
	run_until(&c, 400000);
	CHECK(g_nsent >= 8);
	{
		static const uint64_t base[] = { 4000,	8000,  16000, 32000,
						 64000, 64000, 64000 };

		for (int k = 1; k < 8 && k < g_nsent; k++) {
			uint64_t d = g_sent[k].at - g_sent[k - 1].at;

			CHECK(d >= base[k - 1] - 1000 && d <= base[k - 1] + 1000);
			CHECK(msg_type(&g_sent[k]) == DHCPDISCOVER);
			CHECK(rd32(g_sent[k].pkt + 4) == rd32(g_sent[0].pkt + 4));
		}
	}
	/* secs field grows */
	CHECK((g_sent[3].pkt[8] << 8 | g_sent[3].pkt[9]) >= 20);

	/* REQUESTING: NAK -> INIT -> DISCOVER again (new xid) */
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 0, 600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_REQUESTING);
	{
		uint32_t x = last_xid();

		n = srv_build(b, DHCPNAK, x, 0, 0, 0);
		deliver(&c, b, n);
		CHECK(c.state == DHCP_INIT);
		CHECK(g_unbound == 0); /* nothing was configured */
		reset_dhcp_log();
		run_until(&c, g_now + 1);
		CHECK(c.state == DHCP_SELECTING && g_nsent == 1 &&
		      msg_type(&g_sent[0]) == DHCPDISCOVER);
		CHECK(last_xid() != x);
	}
	/* REQUESTING without answers: back to DISCOVER after 4 tries */
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 0, 600);
	deliver(&c, b, n);
	reset_dhcp_log();
	run_until(&c, g_now + 200000);
	{
		int reqs = 0, disc = 0;

		for (int k = 0; k < g_nsent; k++) {
			if (msg_type(&g_sent[k]) == DHCPREQUEST && !disc)
				reqs++;
			if (msg_type(&g_sent[k]) == DHCPDISCOVER)
				disc++;
		}
		CHECK(reqs == 3 && disc >= 1);
	}
	dhcp_stop(&c, g_now, 0);

	/* INIT-REBOOT: asks for the remembered address, no server id */
	reset_dhcp_log();
	memset(&rem, 0, sizeof(rem));
	rem.addr = 0x0a000077u;
	dhcp_init(&c, g_mac, &g_tops, NULL);
	dhcp_start(&c, g_now, &rem);
	CHECK(c.state == DHCP_REBOOTING);
	CHECK(g_nsent == 1 && msg_type(&g_sent[0]) == DHCPREQUEST);
	CHECK(req_ip(&g_sent[0]) == 0x0a000077u && sid(&g_sent[0]) == 0);
	CHECK(rd32(g_sent[0].pkt + 12) == 0);
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000077u, 0, 600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_BOUND && g_bound == 1 &&
	      g_lease.addr == 0x0a000077u);
	CHECK(g_lease.nroutes == 0 && g_lease.nrouters == 1);
	/* a NAK while renewing: the lease goes */
	run_until(&c, g_now + 300 * 1000);
	CHECK(c.state == DHCP_RENEWING);
	n = srv_build(b, DHCPNAK, last_xid(), 0, 0, 0);
	deliver(&c, b, n);
	CHECK(g_unbound == 1 && g_unbound_why == DHCP_END_NAK);
	CHECK(c.state == DHCP_INIT);
	dhcp_stop(&c, g_now, 0);

	/* INIT-REBOOT on another network: no answer -> DISCOVER */
	reset_dhcp_log();
	dhcp_init(&c, g_mac, &g_tops, NULL);
	dhcp_start(&c, g_now, &rem);
	run_until(&c, g_now + 20000);
	CHECK(c.state == DHCP_SELECTING);
	CHECK(msg_type(&g_sent[g_nsent - 1]) == DHCPDISCOVER);
	/* INIT-REBOOT NAK -> DISCOVER, no unbound (never configured) */
	reset_dhcp_log();
	dhcp_start(&c, g_now, &rem);
	n = srv_build(b, DHCPNAK, last_xid(), 0, 0, 0);
	deliver(&c, b, n);
	run_until(&c, g_now + 1);
	CHECK(g_unbound == 0 && c.state == DHCP_SELECTING);

	/* RELEASE on stop when bound */
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 0, 600);
	deliver(&c, b, n);
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000064u, 0, 600);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_BOUND);
	reset_dhcp_log();
	dhcp_stop(&c, g_now, 1);
	CHECK(g_nsent == 1 && msg_type(&g_sent[0]) == DHCPRELEASE &&
	      g_sent[0].dst == SRV);

	/* an infinite lease: no timer */
	reset_dhcp_log();
	dhcp_init(&c, g_mac, &g_tops, NULL);
	dhcp_start(&c, g_now, NULL);
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 0, 0xffffffffu);
	deliver(&c, b, n);
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000064u, 0, 0xffffffffu);
	deliver(&c, b, n);
	CHECK(c.state == DHCP_BOUND && dhcp_deadline(&c) == UINT64_MAX);
	CHECK(dhcp_lease_end(&c.lease) == UINT64_MAX);
	/* a 2-second lease is raised to the minimum */
	reset_dhcp_log();
	dhcp_start(&c, g_now, NULL);
	n = srv_build(b, DHCPOFFER, last_xid(), 0x0a000064u, 0, 2);
	deliver(&c, b, n);
	n = srv_build(b, DHCPACK, last_xid(), 0x0a000064u, 0, 2);
	deliver(&c, b, n);
	CHECK(g_lease.lease_s == 10 && g_lease.t1_s == 5 && g_lease.t2_s == 8);
}

static void test_dhcp_formats(void)
{
	uint8_t pay[600], ip[700];
	size_t n = srv_build(pay, DHCPACK, 0x11223344u, 0x0a000064u, 1, 3600);
	size_t tot = dhcp_udp_build(ip, sizeof(ip), SRV, 0xffffffffu, pay, n,
				    7);
	size_t pl = 0;
	const uint8_t *p;
	struct dhcp_msg m;

	CHECK(tot == n + 28);
	/* the builder makes 68 -> 67; the receiver wants 67 -> 68 */
	CHECK(dhcp_udp_payload(ip, tot, &pl) == NULL);
	ip[20] = 0;
	ip[21] = 67;
	ip[22] = 0;
	ip[23] = 68;
	ip[26] = ip[27] = 0; /* no UDP checksum */
	p = dhcp_udp_payload(ip, tot, &pl);
	CHECK(p && pl == n && !memcmp(p, pay, n));
	ip[12] ^= 1; /* the header checksum breaks */
	CHECK(dhcp_udp_payload(ip, tot, &pl) == NULL);
	ip[12] ^= 1;
	ip[6] = 0x20; /* more fragments */
	CHECK(dhcp_udp_payload(ip, tot, &pl) == NULL);
	ip[6] = 0;
	CHECK(dhcp_udp_payload(ip, 27, &pl) == NULL);
	CHECK(dhcp_udp_payload(ip, tot - 1, &pl) == NULL); /* truncated */

	/* with a UDP checksum: a built datagram, ports swapped, checksum
	 * recomputed by building one that looks like a reply */
	{
		uint8_t r[700];
		size_t t = dhcp_udp_build(r, sizeof(r), SRV, 0x0a000064u, pay,
					  n, 9);

		/* swap ports and fix the checksum by rebuilding: the sum is
		 * symmetric in the two ports */
		r[20] = 0;
		r[21] = 67;
		r[22] = 0;
		r[23] = 68;
		CHECK(dhcp_udp_payload(r, t, &pl) != NULL);
		r[300] ^= 0x40; /* payload corrupted */
		CHECK(dhcp_udp_payload(r, t, &pl) == NULL);
	}

	CHECK(dhcp_parse(pay, n, &m) == 0 && m.type == DHCPACK);
	/* option overload: options in the file field */
	{
		uint8_t o[600];
		size_t k = 240;

		memset(o, 0, sizeof(o));
		o[0] = 2;
		o[1] = 1;
		o[2] = 6;
		wr32(o + 236, 0x63825363u);
		o[k++] = 52;
		o[k++] = 1;
		o[k++] = 1;
		o[k++] = 255;
		o[108] = 53;
		o[109] = 1;
		o[110] = DHCPOFFER;
		o[111] = 54;
		o[112] = 4;
		wr32(o + 113, SRV);
		o[117] = 255;
		CHECK(dhcp_parse(o, 300, &m) == 0 && m.type == DHCPOFFER &&
		      m.have_server && m.l.server == SRV);
		/* an option running past the area: refused */
		o[112] = 200;
		CHECK(dhcp_parse(o, 300, &m) < 0);
	}
	/* a long option split in two (RFC 3396): DNS 4 + 4 */
	{
		uint8_t o[600];
		size_t k = 240;

		memset(o, 0, sizeof(o));
		o[0] = 2;
		o[1] = 1;
		o[2] = 6;
		wr32(o + 236, 0x63825363u);
		o[k++] = 53;
		o[k++] = 1;
		o[k++] = DHCPACK;
		o[k++] = 6;
		o[k++] = 4;
		wr32(o + k, 0x01010101u);
		k += 4;
		o[k++] = 6;
		o[k++] = 4;
		wr32(o + k, 0x09090909u);
		k += 4;
		o[k++] = 255;
		CHECK(dhcp_parse(o, 300, &m) == 0 && m.l.ndns == 2 &&
		      m.l.dns[1] == 0x09090909u);
	}
	/* search list: a pointer loop and a pointer out of range */
	{
		uint8_t o[600];
		size_t k = 240;

		memset(o, 0, sizeof(o));
		o[0] = 2;
		o[1] = 1;
		o[2] = 6;
		wr32(o + 236, 0x63825363u);
		o[k++] = 53;
		o[k++] = 1;
		o[k++] = DHCPACK;
		o[k++] = 119;
		o[k++] = 6;
		o[k++] = 1;
		o[k++] = 'a';
		o[k++] = 0xc0;
		o[k++] = 0;
		o[k++] = 0xc0;
		o[k++] = 0x40;
		o[k++] = 255;
		CHECK(dhcp_parse(o, 300, &m) == 0);
		CHECK(strlen(m.l.search) < DHCP_SEARCH_MAX);
	}
	CHECK(dhcp_mask_len(0xffffff00u) == 24 && dhcp_mask_len(0) == 0 &&
	      dhcp_mask_len(0xff00ff00u) == -1);
	CHECK(dhcp_default_mask(0x0a000001u) == 0xff000000u &&
	      dhcp_default_mask(0xac100001u) == 0xffff0000u &&
	      dhcp_default_mask(0xc0a80101u) == 0xffffff00u);
}

static void test_dhcp_fuzz(void)
{
	struct dhcp_client c;
	uint8_t base[3][600], b[700];
	size_t bl[3];
	int states_seen[8] = { 0 };

	reset_dhcp_log();
	g_now = 5000;
	for (int iter = 0; iter < 100000; iter++) {
		size_t n;
		int which = (int)(rnd() % 3);

		if (iter % 500 == 0) {
			dhcp_init(&c, g_mac, &g_tops, NULL);
			dhcp_start(&c, g_now, NULL);
			g_nsent = 0;
		}
		bl[0] = srv_build(base[0], DHCPOFFER, c.xid, 0x0a000064u, 1,
				  3600);
		bl[1] = srv_build(base[1], DHCPACK, c.xid,
				  c.state == DHCP_REQUESTING ? c.offer.addr :
							       0x0a000064u,
				  1, 3600);
		bl[2] = srv_build(base[2], DHCPNAK, c.xid, 0, 0, 0);
		n = bl[which];
		memcpy(b, base[which], n);
		/* mutate: flips, length changes, option bytes */
		for (int k = (int)(rnd() % 8); k > 0; k--) {
			size_t pos = rnd() % (n + 8);

			if (pos < sizeof(b))
				b[pos] = (uint8_t)rnd();
		}
		if (rnd() % 4 == 0)
			n = rnd() % (n + 64);
		if (n > sizeof(b))
			n = sizeof(b);
		dhcp_input(&c, g_now, b, n);
		{
			struct dhcp_msg m;
			size_t pl;

			(void)dhcp_parse(b, n, &m);
			(void)dhcp_udp_payload(b, n, &pl);
		}
		if (rnd() % 16 == 0) {
			g_now += rnd() % 4000000;
			dhcp_timer(&c, g_now);
		}
		states_seen[c.state & 7] = 1;
		g_nsent = 0;
	}
	CHECK(states_seen[DHCP_BOUND] && states_seen[DHCP_SELECTING] &&
	      states_seen[DHCP_REQUESTING]);
	/* pure garbage */
	for (int iter = 0; iter < 100000; iter++) {
		struct dhcp_msg m;
		size_t n = rnd() % sizeof(b), pl;

		for (size_t k = 0; k < n; k++)
			b[k] = (uint8_t)rnd();
		if (n > 240 && rnd() % 2) {
			wr32(b + 236, 0x63825363u);
			b[1] = 1;
			b[2] = 6;
		}
		(void)dhcp_parse(b, n, &m);
		(void)dhcp_udp_payload(b, n, &pl);
	}
}

/* ======================================================================
 * Supplicant parsers
 * ====================================================================== */

static void test_wpa_parsers(void)
{
	static const char results[] =
		"bssid / frequency / signal level / flags / ssid\n"
		"00:11:22:33:44:55\t2412\t-40\t[WPA2-PSK-CCMP][ESS]\tHome\n"
		"00:11:22:33:44:56\t5180\t-60\t[WPA2-PSK+SAE-CCMP][ESS]\tHome 5G\n"
		"00:11:22:33:44:57\t5200\t-70\t[RSN-SAE-CCMP][ESS]\tWPA3 only\n"
		"00:11:22:33:44:58\t2437\t-80\t[ESS]\tCafe\\x00\\\"q\\\\\\t\n"
		"00:11:22:33:44:59\t2462\t-50\t[WPA2-EAP-CCMP][ESS]\tCorp\n"
		"00:11:22:33:44:5a\t2462\t-50\t[WPA2-OWE-CCMP][ESS]\t\\x00\\x00\n"
		"00:11:22:33:44:5b\t2462\t-50\t[WEP][ESS]\told\n"
		"00:11:22:33:44:5c\t2462\t-50\t[ESS][OWE-TRANS-OPEN]\tfree\n"
		"zz:11:22:33:44:5c\t2462\t-50\t[ESS]\tbad mac\n"
		"00:11:22:33:44:5d\tx\t-50\t[ESS]\tbad freq\n"
		"00:11:22:33:44:5e\t2462\t-50\t[ESS]\tbad\\q escape\n"
		"00:11:22:33:44:5f\t2462\t-50\t[WPA-PSK-TKIP][IBSS]\tadhoc\n";
	struct wpa_bss b[32];
	int n = wpa_parse_scan_results(results, sizeof(results) - 1, b, 32);

	CHECK(n == 9);
	CHECK(!memcmp(b[0].ssid, "Home", 4) && b[0].ssid_len == 4);
	CHECK(b[0].freq == 2412 && b[0].level == -40);
	CHECK(!strcmp(b[0].security, NMP_SEC_WPA2));
	CHECK(!strcmp(b[1].security, NMP_SEC_WPA2_WPA3));
	CHECK(b[1].ssid_len == 7);
	CHECK(!strcmp(b[2].security, NMP_SEC_WPA3));
	CHECK(b[3].ssid_len == 9 && b[3].ssid[4] == 0 && b[3].ssid[5] == '"' &&
	      b[3].ssid[6] == 'q' && b[3].ssid[7] == '\\' &&
	      b[3].ssid[8] == '\t');
	CHECK(!strcmp(b[3].security, NMP_SEC_OPEN));
	CHECK(!strcmp(b[4].security, NMP_SEC_ENTERPRISE));
	CHECK(!strcmp(b[5].security, NMP_SEC_OWE) && b[5].hidden);
	CHECK(!strcmp(b[6].security, NMP_SEC_WEP));
	CHECK(!strcmp(b[7].security, NMP_SEC_OPEN));
	CHECK(b[8].mesh_or_ibss && !strcmp(b[8].security, NMP_SEC_WPA2));
	CHECK(wpa_parse_scan_results("garbage", 7, b, 32) == -1);

	/* the flags table */
	{
		static const struct {
			const char *f, *sec;
		} t[] = {
			{ "[WPA2-PSK-SHA256-CCMP][ESS]", NMP_SEC_WPA2 },
			{ "[WPA2-FT/PSK-CCMP][ESS]", NMP_SEC_WPA2 },
			{ "[WPA2-SAE-EXT-KEY-GCMP-256][ESS]", NMP_SEC_WPA3 },
			{ "[WPA2-FT/SAE-CCMP][ESS]", NMP_SEC_WPA3 },
			{ "[WPA-PSK-TKIP][WPA2-PSK-CCMP+TKIP][ESS]",
			  NMP_SEC_WPA2 },
			{ "[WPA2-EAP-SUITE-B-192-GCMP-256][ESS]",
			  NMP_SEC_ENTERPRISE },
			{ "[WPA2-PSK+EAP-CCMP][ESS]", NMP_SEC_WPA2 },
			{ "[WPA2-?][ESS]", NMP_SEC_ENTERPRISE },
			{ "[ESS]", NMP_SEC_OPEN },
			{ "", NMP_SEC_OPEN },
			{ "[WPA2-PSK", NMP_SEC_OPEN },
			{ "[WPA2-PSKX-CCMP]", NMP_SEC_ENTERPRISE },
		};
		for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
			const char *s = wpa_flags_security(t[k].f, strlen(t[k].f));

			if (strcmp(s, t[k].sec))
				fprintf(stderr, "  flags %s -> %s\n", t[k].f, s);
			CHECK(!strcmp(s, t[k].sec));
		}
	}

	/* BSS RANGE chunks */
	{
		static const char c1[] =
			"id=3\nbssid=aa:bb:cc:dd:ee:01\nfreq=2412\nlevel=-45\n"
			"flags=[WPA2-PSK-CCMP][ESS]\nssid=One\n====\n"
			"id=7\nbssid=aa:bb:cc:dd:ee:02\nfreq=5745\nlevel=-67\n"
			"flags=[ESS]\nssid=\n====\n"
			"id=9\nbssid=bad\nfreq=1\nlevel=-1\nflags=\nssid=x\n====\n";
		static const char c2[] =
			"id=12\nbssid=aa:bb:cc:dd:ee:03\nfreq=5180\nlevel=-71\n"
			"flags=[WPA2-SAE-CCMP][ESS]\nssid=Two\\x20\n####\n";
		int last = -1, end = 0;
		int k = wpa_parse_bss_chunk(c1, sizeof(c1) - 1, b, 32, &last,
					    &end);

		CHECK(k == 2 && last == 9 && !end);
		CHECK(b[0].id == 3 && b[0].ssid_len == 3 && b[0].level == -45);
		CHECK(b[1].hidden && b[1].ssid_len == 0);
		k = wpa_parse_bss_chunk(c2, sizeof(c2) - 1, b, 32, &last, &end);
		CHECK(k == 1 && last == 12 && end);
		CHECK(b[0].ssid_len == 4 && b[0].ssid[3] == ' ' &&
		      !strcmp(b[0].security, NMP_SEC_WPA3));
	}

	/* events */
	{
		struct wpa_event e;
		static const char ev1[] =
			"<3>CTRL-EVENT-CONNECTED - Connection to "
			"00:11:22:33:44:55 completed [id=4 id_str=]";
		static const char ev2[] = "<3>CTRL-EVENT-DISCONNECTED "
					  "bssid=00:11:22:33:44:55 reason=3 "
					  "locally_generated=1";
		static const char ev3[] =
			"<3>CTRL-EVENT-SSID-TEMP-DISABLED id=2 ssid=\"a "
			"reason=CONN_FAILED \\\"x\" auth_failures=1 "
			"duration=10 reason=WRONG_KEY";
		static const char ev4[] =
			"<3>CTRL-EVENT-AUTH-REJECT 00:11:22:33:44:55 "
			"auth_type=3 auth_transaction=1 status_code=15";

		CHECK(wpa_parse_event(ev1, sizeof(ev1) - 1, &e) == 0 &&
		      e.type == WPA_EV_CONNECTED && e.net_id == 4 &&
		      e.bssid[5] == 0x55);
		CHECK(wpa_parse_event(ev2, sizeof(ev2) - 1, &e) == 0 &&
		      e.type == WPA_EV_DISCONNECTED && e.reason == 3 &&
		      e.locally == 1);
		CHECK(wpa_parse_event(ev3, sizeof(ev3) - 1, &e) == 0 &&
		      e.type == WPA_EV_TEMP_DISABLED && e.net_id == 2 &&
		      e.reason == WPA_TD_WRONG_KEY);
		CHECK(wpa_parse_event(ev4, sizeof(ev4) - 1, &e) == 0 &&
		      e.type == WPA_EV_AUTH_REJECT && e.status == 15 &&
		      e.bssid[0] == 0);
		CHECK(wpa_parse_event("<3>CTRL-EVENT-SCAN-RESULTS ", 27, &e) ==
			      0 &&
		      e.type == WPA_EV_SCAN_RESULTS);
		CHECK(wpa_parse_event("<2>CTRL-EVENT-NETWORK-NOT-FOUND", 31,
				      &e) == 0 &&
		      e.type == WPA_EV_NOT_FOUND);
		CHECK(wpa_parse_event("<3>Trying to associate", 22, &e) == 0 &&
		      e.type == WPA_EV_NONE);
		CHECK(wpa_parse_event("OK\n", 3, &e) == -1);
		CHECK(wpa_parse_event("<x>", 3, &e) == -1);
	}
	/* STATUS, ids, OK */
	{
		static const char st[] =
			"bssid=00:11:22:33:44:55\nfreq=5180\nssid=Ho\\x6dme\n"
			"id=1\nmode=station\npairwise_cipher=CCMP\n"
			"key_mgmt=WPA2-PSK\nwpa_state=COMPLETED\n"
			"ip_address=10.0.0.5\n";
		struct wpa_status s;

		CHECK(wpa_parse_status(st, sizeof(st) - 1, &s) == 0);
		CHECK(!strcmp(s.state, "COMPLETED") && s.have_bssid &&
		      s.freq == 5180 && s.id == 1 && s.ssid_len == 5 &&
		      !memcmp(s.ssid, "Homme", 5) &&
		      !strcmp(s.key_mgmt, "WPA2-PSK"));
		CHECK(wpa_parse_status("x=y\n", 4, &s) == -1);
		CHECK(wpa_parse_id("12\n", 3) == 12);
		CHECK(wpa_parse_id("FAIL\n", 5) == -1);
		CHECK(wpa_parse_id("99999999999\n", 12) == -1);
		CHECK(wpa_reply_ok("OK\n", 3) && !wpa_reply_ok("FAIL\n", 5));
	}
	/* SSID decoding edge cases */
	{
		uint8_t o[32];

		CHECK(wpa_ssid_decode("\\x", 2, o, 32) == -1);
		CHECK(wpa_ssid_decode("\\x4", 3, o, 32) == -1);
		CHECK(wpa_ssid_decode("\\", 1, o, 32) == -1);
		CHECK(wpa_ssid_decode("\\e\\n\\r\\t", 8, o, 32) == 4 &&
		      o[0] == 0x1b && o[3] == '\t');
		CHECK(wpa_ssid_decode("123456789012345678901234567890123", 33,
				      o, 32) == -1);
		CHECK(wpa_ssid_decode("\x01", 1, o, 32) == -1);
	}
}

static void test_wpa_fuzz(void)
{
	static const char *const seeds[] = {
		"bssid / frequency / signal level / flags / ssid\n"
		"00:11:22:33:44:55\t2412\t-40\t[WPA2-PSK-CCMP][ESS]\tHo\\x41me\n",
		"id=3\nbssid=aa:bb:cc:dd:ee:01\nfreq=2412\nlevel=-45\n"
		"flags=[WPA2-PSK-CCMP][ESS]\nssid=One\n====\n####\n",
		"<3>CTRL-EVENT-SSID-TEMP-DISABLED id=2 ssid=\"a\" "
		"auth_failures=1 duration=10 reason=WRONG_KEY",
		"<3>CTRL-EVENT-CONNECTED - Connection to 00:11:22:33:44:55 "
		"completed [id=4 id_str=]",
		"bssid=00:11:22:33:44:55\nfreq=5180\nssid=x\nwpa_state=COMPLETED\n",
	};
	char buf[1024];
	struct wpa_bss b[16];
	struct wpa_event e;
	struct wpa_status s;

	for (int iter = 0; iter < 100000; iter++) {
		const char *seed = seeds[rnd() % 5];
		size_t n = strlen(seed);
		int last = -1, end;
		uint8_t o[32];

		if (n > sizeof(buf))
			n = sizeof(buf);
		memcpy(buf, seed, n);
		for (int k = (int)(rnd() % 6); k > 0; k--)
			buf[rnd() % n] = (char)rnd();
		if (rnd() % 3 == 0)
			n = rnd() % (n + 1);
		/* no terminator on purpose: the parsers take lengths */
		(void)wpa_parse_scan_results(buf, n, b, 16);
		(void)wpa_parse_bss_chunk(buf, n, b, 16, &last, &end);
		(void)wpa_parse_event(buf, n, &e);
		(void)wpa_parse_status(buf, n, &s);
		(void)wpa_flags_security(buf, n);
		(void)wpa_ssid_decode(buf, n, o, sizeof(o));
		(void)wpa_parse_id(buf, n);
	}
}

/* ======================================================================
 * Saved networks
 * ====================================================================== */

static int count_tmp(const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	int n = 0;

	if (!d)
		return -1;
	while ((de = readdir(d)))
		if (strstr(de->d_name, ".tmp"))
			n++;
	closedir(d);
	return n;
}

static void test_store(void)
{
	struct known_net k, p;
	char text[4096], dir[512], name[80];
	struct known_net *list = NULL;
	struct stat st;
	uint8_t pmk[32];
	long n;
	int r;

	memset(&k, 0, sizeof(k));
	memcpy(k.ssid, "Caf\xc3\xa9 \"x\"\n", 10);
	k.ssid_len = 10;
	strcpy(k.security, NMP_SEC_WPA2_WPA3);
	CHECK(psk_derive_pmk("correct horse", 13, k.ssid, 10, pmk) == 0);
	hex(pmk, 32, k.psk);
	memcpy(k.sae, "correct horse", 13);
	k.sae_len = 13;
	k.autoconnect = 1;
	k.priority = -5;
	k.hidden = 1;
	k.last_connected = 1700000000;
	n = store_format(&k, text, sizeof(text));
	CHECK(n > 0);
	CHECK(strstr(text, "correct") == NULL); /* the SAE password is hex */
	CHECK(store_parse(text, (size_t)n, &p) == 0);
	CHECK(p.ssid_len == 10 && !memcmp(p.ssid, k.ssid, 10));
	CHECK(!strcmp(p.security, k.security) && !strcmp(p.psk, k.psk));
	CHECK(p.sae_len == 13 && !memcmp(p.sae, "correct horse", 13));
	CHECK(p.autoconnect == 1 && p.priority == -5 && p.hidden == 1 &&
	      p.last_connected == 1700000000);
	/* incomplete or malformed records */
	CHECK(store_parse("ssid=41\n", 8, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=wpa2\n", 22, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=open\n", 22, &p) == 0);
	CHECK(store_parse("ssid=4\nsecurity=open\n", 21, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=wep\n", 21, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=open\npriority=5000\n", 36, &p) <
	      0);
	CHECK(store_parse("ssid=41\nsecurity=open\nnoequals\n", 31, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=wpa3\nsae=\n", 27, &p) < 0);
	CHECK(store_parse("ssid=41\nsecurity=open\nfuture=1\n", 31, &p) == 0);
	for (int iter = 0; iter < 20000; iter++) {
		char b[4096];
		size_t m = (size_t)n;

		memcpy(b, text, m);
		for (int j = (int)(rnd() % 5); j > 0; j--)
			b[rnd() % m] = (char)rnd();
		if (rnd() % 3 == 0)
			m = rnd() % (m + 1);
		(void)store_parse(b, m, &p);
	}

	/* files */
	snprintf(dir, sizeof(dir), "%s/networks", g_scratch);
	CHECK(ensure_dir(dir, 0700) == 0);
	CHECK(stat(dir, &st) == 0 && (st.st_mode & 07777) == 0700);
	CHECK(chmod(dir, 0755) == 0 && ensure_dir(dir, 0700) == 0 &&
	      stat(dir, &st) == 0 && (st.st_mode & 07777) == 0700);
	CHECK(store_save(dir, &k) == 0);
	store_name(k.ssid, k.ssid_len, name, sizeof(name));
	{
		char path[700];

		snprintf(path, sizeof(path), "%s/%s", dir, name);
		CHECK(stat(path, &st) == 0 && (st.st_mode & 07777) == 0600);
		/* a world-readable file is fixed when loaded */
		CHECK(chmod(path, 0644) == 0);
	}
	CHECK(count_tmp(dir) == 0);
	/* saving again replaces it atomically */
	k.priority = 7;
	CHECK(store_save(dir, &k) == 0);
	CHECK(count_tmp(dir) == 0);
	/* a file whose name is not its SSID's is ignored; junk too */
	{
		FILE *f;
		char path[700];

		snprintf(path, sizeof(path), "%s/other.conf", dir);
		f = fopen(path, "w");
		fputs("ssid=41\nsecurity=open\n", f);
		fclose(f);
		snprintf(path, sizeof(path), "%s/4142.conf", dir);
		f = fopen(path, "w");
		fputs("garbage\n", f);
		fclose(f);
	}
	r = store_load_all(dir, &list);
	CHECK(r == 1 && list && list->priority == 7 && !list->next);
	{
		char path[700];

		snprintf(path, sizeof(path), "%s/%s", dir, name);
		CHECK(stat(path, &st) == 0 && (st.st_mode & 07777) == 0600);
	}
	store_free_all(list);
	CHECK(store_remove(dir, k.ssid, k.ssid_len) == 0);
	CHECK(store_remove(dir, k.ssid, k.ssid_len) == 0); /* ENOENT ok */
	r = store_load_all(dir, &list);
	CHECK(r == 0 && !list);

	/* radio state and leases */
	{
		struct radio_state s = { 0, 1 }, l = { 1, 0 };
		char path[700];

		CHECK(state_save(g_scratch, "state", &s) == 0);
		snprintf(path, sizeof(path), "%s/state", g_scratch);
		CHECK(state_load(path, &l) == 0 && l.wifi_enabled == 0 &&
		      l.airplane == 1);
		CHECK(stat(path, &st) == 0 && (st.st_mode & 07777) == 0600);
		snprintf(path, sizeof(path), "%s/none", g_scratch);
		CHECK(state_load(path, &l) < 0 && l.wifi_enabled == 1 &&
		      l.airplane == 0);
	}
	{
		uint32_t a = 0;

		CHECK(lease_save(g_scratch, "wlan0-41.lease", 0x0a000064u, 2000) ==
		      0);
		CHECK(lease_load(g_scratch, "wlan0-41.lease", 1000, &a) == 0 &&
		      a == 0x0a000064u);
		CHECK(lease_load(g_scratch, "wlan0-41.lease", 3000, &a) < 0);
		CHECK(lease_load(g_scratch, "missing.lease", 0, &a) < 0);
	}
	CHECK(file_write_atomic(g_scratch, "../x", "a", 1, 0600) == -EINVAL);
	CHECK(file_write_atomic(g_scratch, ".hidden", "a", 1, 0600) == -EINVAL);
	psk_wipe(&k, sizeof(k));
	psk_wipe(&p, sizeof(p));
}

/* ======================================================================
 * PSK
 * ====================================================================== */

static void test_psk(void)
{
	uint8_t out[32], d[20];
	char h[65];

	psk_sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
		 d);
	hex(d, 20, h);
	CHECK(!strcmp(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
	{
		static uint8_t big[1000000];

		memset(big, 'a', sizeof(big));
		psk_sha1(big, sizeof(big), d);
		hex(d, 20, h);
		CHECK(!strcmp(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
	}
	/* RFC 6070 */
	CHECK(psk_pbkdf2_sha1((const uint8_t *)"password", 8,
			      (const uint8_t *)"salt", 4, 4096, d, 20) == 0);
	hex(d, 20, h);
	CHECK(!strcmp(h, "4b007901b765489abead49d926f721d065a429c1"));
	{
		uint8_t o[25];
		char hh[51];

		CHECK(psk_pbkdf2_sha1(
			      (const uint8_t *)"passwordPASSWORDpassword", 24,
			      (const uint8_t *)"saltSALTsaltSALTsaltSALTsaltSALTsalt",
			      36, 4096, o, 25) == 0);
		hex(o, 25, hh);
		CHECK(!strcmp(hh, "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038"));
	}
	/* IEEE 802.11 Annex J */
	CHECK(psk_derive_pmk("password", 8, (const uint8_t *)"IEEE", 4, out) ==
	      0);
	hex(out, 32, h);
	CHECK(!strcmp(h, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"));
	CHECK(psk_derive_pmk("ThisIsAPassword", 15,
			     (const uint8_t *)"ThisIsASSID", 11, out) == 0);
	hex(out, 32, h);
	CHECK(!strcmp(h, "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af"));
	{
		char a63[64];

		memset(a63, 'a', 63);
		a63[63] = 0;
		CHECK(psk_derive_pmk(a63, 63,
				     (const uint8_t *)"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ",
				     32, out) == 0);
		hex(out, 32, h);
		CHECK(!strcmp(h, "2d43d0dabfdd635377172efa1fc4b4b87dbfc4219193909ded9a7cfb89a3097b"));
	}
	CHECK(psk_derive_pmk("short", 5, (const uint8_t *)"x", 1, out) < 0);
	CHECK(psk_derive_pmk("bad\x01pass", 9, (const uint8_t *)"x", 1, out) <
	      0);
	CHECK(psk_passphrase_ok("12345678", 8) &&
	      !psk_passphrase_ok("1234567", 7));
}

/* ======================================================================
 * Policy: primary connection and DNS
 * ====================================================================== */

static void test_policy(void)
{
	struct pol_conn c[2];
	char out[2048];
	long n;
	int p, s;

	memset(c, 0, sizeof(c));
	c[0].name = "eth0";
	c[0].ifindex = 2;
	c[0].metric = METRIC_WIRED;
	c[0].dns[0] = 0xc0a80101u;
	c[0].ndns = 1;
	c[0].search = "home.lan";
	c[1].name = "wlan0";
	c[1].ifindex = 3;
	c[1].metric = METRIC_WIFI;
	c[1].dns[0] = 0x0a000035u;
	c[1].dns[1] = 0x08080808u;
	c[1].ndns = 2;
	c[1].search = "";

	/* both up: Ethernet is primary, its DNS is used */
	c[0].usable = c[1].usable = 1;
	p = policy_primary(c, 2);
	s = policy_dns_source(c, 2, p);
	CHECK(p == 0 && s == 0);
	n = policy_resolv_conf(&c[s], NULL, 0, out, sizeof(out));
	CHECK(n > 0 && policy_is_generated(out, (size_t)n));
	CHECK(strstr(out, "nameserver 192.168.1.1\n") &&
	      !strstr(out, "10.0.0.53") && strstr(out, "search home.lan\n"));
	/* the cable is pulled: Wi-Fi takes over, with its DNS */
	c[0].usable = 0;
	p = policy_primary(c, 2);
	s = policy_dns_source(c, 2, p);
	CHECK(p == 1 && s == 1);
	n = policy_resolv_conf(&c[s], NULL, 0, out, sizeof(out));
	CHECK(strstr(out, "nameserver 10.0.0.53\nnameserver 8.8.8.8\n") &&
	      !strstr(out, "192.168.1.1") && !strstr(out, "search"));
	/* the cable comes back: Ethernet again */
	c[0].usable = 1;
	p = policy_primary(c, 2);
	s = policy_dns_source(c, 2, p);
	CHECK(p == 0 && s == 0);
	/* the primary without DNS: the next usable one's */
	c[0].ndns = 0;
	s = policy_dns_source(c, 2, policy_primary(c, 2));
	CHECK(s == 1);
	/* nothing usable */
	c[0].usable = c[1].usable = 0;
	CHECK(policy_primary(c, 2) == -1 &&
	      policy_dns_source(c, 2, -1) == -1);
	/* the same metric: the lower index */
	c[0].usable = c[1].usable = 1;
	c[1].metric = METRIC_WIRED;
	c[1].ifindex = 1;
	CHECK(policy_primary(c, 2) == 1);

	/* static fallback */
	{
		static const char st[] =
			"# comment\nnameserver 1.1.1.1\n  nameserver\t9.9.9.9 # x\n"
			"nameserver 300.1.1.1\nnameserver fe80::1\nsearch a\n";
		uint32_t d[4];

		CHECK(policy_static_dns(st, sizeof(st) - 1, d, 4) == 2 &&
		      d[0] == 0x01010101u && d[1] == 0x09090909u);
		n = policy_resolv_conf(NULL, st, sizeof(st) - 1, out,
				       sizeof(out));
		CHECK(n > 0 && policy_is_generated(out, (size_t)n) &&
		      strstr(out, "9.9.9.9"));
		/* regenerated from a generated file: one marker line only */
		{
			char again[2048];
			long m = policy_resolv_conf(NULL, out, (size_t)n,
						    again, sizeof(again));
			const char *first = strstr(again, RESOLV_MARKER);

			CHECK(m > 0 && first &&
			      !strstr(first + 1, RESOLV_MARKER));
		}
	}
	/* a search list with odd characters is left out */
	c[0].search = "evil\nnameserver 6.6.6.6";
	c[0].ndns = 1;
	n = policy_resolv_conf(&c[0], NULL, 0, out, sizeof(out));
	CHECK(n > 0 && !strstr(out, "6.6.6.6"));
	CHECK(policy_resolv_conf(&c[0], NULL, 0, out, 10) == -1);
}

/* ======================================================================
 * Protocol helpers
 * ====================================================================== */

static void test_proto(void)
{
	uint8_t all[256], back[300];
	char enc[1024], line[256], *tok[NMP_MAX_TOKENS];
	struct nmp_msg m;
	char mb[64];
	uint64_t u;
	int64_t i;

	for (int k = 0; k < 256; k++)
		all[k] = (uint8_t)k;
	CHECK(nmp_encode(enc, sizeof(enc), all, 256) < sizeof(enc));
	CHECK(!strchr(enc, ' ') && !strchr(enc, '\n') && !strchr(enc, '='));
	CHECK(nmp_decode(back, sizeof(back), enc) == 256 &&
	      !memcmp(back, all, 256));
	CHECK(nmp_encode(enc, 5, all, 256) >= 5 && strlen(enc) < 5);
	CHECK(nmp_decode(back, sizeof(back), "%4") == -1);
	CHECK(nmp_decode(back, sizeof(back), "%zz") == -1);
	CHECK(nmp_decode(back, sizeof(back), "a=b") == -1);
	CHECK(nmp_decode(back, 3, "abc") == -1);
	CHECK(nmp_decode(back, 4, "abc") == 3);

	strcpy(line, "1 CONNECT ssid=a password=b");
	CHECK(nmp_split(line, tok, NMP_MAX_TOKENS) == 4);
	CHECK(!strcmp(nmp_find(tok, 4, 2, "ssid", NULL), "a"));
	strcpy(line, "1  X");
	CHECK(nmp_split(line, tok, NMP_MAX_TOKENS) == -1);
	strcpy(line, "1 X ");
	CHECK(nmp_split(line, tok, NMP_MAX_TOKENS) == -1);
	strcpy(line, "1 X\tY");
	CHECK(nmp_split(line, tok, NMP_MAX_TOKENS) == -1);
	strcpy(line, "1 X a=1 a=2");
	{
		int dup = 0;

		CHECK(nmp_split(line, tok, NMP_MAX_TOKENS) == 4);
		(void)nmp_find(tok, 4, 2, "a", &dup);
		CHECK(dup);
	}
	CHECK(nmp_parse_u64("18446744073709551615", UINT64_MAX, &u) == 0 &&
	      u == UINT64_MAX);
	CHECK(nmp_parse_u64("18446744073709551616", UINT64_MAX, &u) < 0);
	CHECK(nmp_parse_u64("+1", 10, &u) < 0 && nmp_parse_u64("", 10, &u) < 0);
	CHECK(nmp_parse_i64("-9223372036854775808", INT64_MIN, INT64_MAX,
			    &i) == 0 &&
	      i == INT64_MIN);
	CHECK(nmp_parse_i64("-1001", -1000, 1000, &i) < 0);
	CHECK(nmp_parse_bool("on") == 1 && nmp_parse_bool("2") == -1);
	CHECK(!strcmp(nmp_errname(-EPERM), "EPERM") &&
	      nmp_errnum("EPERM") == EPERM && nmp_errnum("nope") == EIO);
	CHECK(nmp_state_num(nmp_state_name(NM_STATE_CONNECTED)) ==
	      NM_STATE_CONNECTED);
	CHECK(nmp_fail_num("wrong-password") == NM_FAIL_WRONG_PASSWORD);

	nmp_msg_init(&m, mb, sizeof(mb));
	nmp_msg_line(&m, "7");
	nmp_msg_word(&m, "OK");
	nmp_msg_end(&m);
	nmp_msg_line(&m, "x");
	nmp_msg_kv_i64(&m, "n", -42);
	nmp_msg_kv_bytes(&m, "s", "a b", 3);
	nmp_msg_end(&m);
	CHECK(!nmp_msg_overflow(&m) && !strcmp(mb, "7 OK\nx n=-42 s=a%20b\n"));
	for (int k = 0; k < 10; k++)
		nmp_msg_kv(&m, "long", "0123456789");
	CHECK(nmp_msg_overflow(&m));
	{
		uint8_t hdr[4];

		nmp_put_len(hdr, 0x01020304u);
		CHECK(hdr[0] == 4 && hdr[3] == 1 &&
		      nmp_get_len(hdr) == 0x01020304u);
	}
	{
		size_t pos = 0;
		char l[8];

		CHECK(nmp_next_line("ab\ncd", 5, &pos, l, sizeof(l)) == 2);
		CHECK(nmp_next_line("ab\ncd", 5, &pos, l, sizeof(l)) == -2);
		CHECK(nmp_next_line("ab\ncd", 5, &pos, l, sizeof(l)) == -1);
	}
	CHECK(nmp_signal_bars(-50) == 4 && nmp_signal_bars(-60) == 3 &&
	      nmp_signal_bars(-70) == 2 && nmp_signal_bars(-80) == 1 &&
	      nmp_signal_bars(-90) == 0 && nmp_signal_bars(0) == 0);
	CHECK(nmp_signal_percent(-30) == 100 && nmp_signal_percent(-90) == 0 &&
	      nmp_signal_percent(-60) == 50);

	for (int iter = 0; iter < 100000; iter++) {
		char b[128];
		size_t n = rnd() % sizeof(b);

		for (size_t k = 0; k < n; k++)
			b[k] = (char)(rnd() % 4 ? 0x20 + rnd() % 95 : rnd());
		b[n] = 0;
		(void)nmp_decode(back, sizeof(back), b);
		(void)nmp_split(b, tok, NMP_MAX_TOKENS);
	}
}

/* ======================================================================
 * Requests and authorization
 * ====================================================================== */

static char g_rb[NMP_MSG_MAX];

static const char *req(const char *text, uint32_t uid, int *sub)
{
	char line[NMP_REQ_MAX + 1];
	struct nmp_msg m;
	int s = 0;

	snprintf(line, sizeof(line), "%s", text);
	nmp_msg_init(&m, g_rb, sizeof(g_rb));
	request_handle(line, uid, 1234, &s, &m);
	if (sub)
		*sub = s;
	return m.len ? g_rb : "";
}

static void test_requests(void)
{
	static struct iface wl;
	static struct wifi ww;
	int sub = 0;

	memset(&wl, 0, sizeof(wl));
	memset(&ww, 0, sizeof(ww));
	strcpy(wl.name, "wlan0");
	wl.kind = NM_KIND_WIFI;
	wl.wifi = &ww;
	ww.ifc = &wl;
	g_ifaces = &wl;

	CHECK(!strncmp(req("1 HELLO version=1", 1000, NULL),
		       "1 OK\nhello version=1 may=0\n", 26));
	CHECK(!strncmp(req("2 HELLO version=1", 0, NULL),
		       "2 OK\nhello version=1 may=1\n", 26));
	CHECK(!strcmp(req("3 SUBSCRIBE", 1000, &sub), "3 OK\n") && sub);
	CHECK(!strncmp(req("4 STATUS", 1000, NULL), "4 OK\nradio wifi=on", 18));
	CHECK(strstr(g_rb, "iface name=wlan0 kind=wifi"));
	/* malformed: no answer (the connection is closed) */
	CHECK(!*req("CONNECT ssid=a", 0, NULL));
	CHECK(!*req("0 STATUS", 0, NULL));
	CHECK(!*req("5", 0, NULL));
	CHECK(!*req("4294967296 STATUS", 0, NULL));
	/* refused */
	CHECK(!strncmp(req("6 FLY", 0, NULL), "6 ERR EOPNOTSUPP", 16));
	CHECK(!strncmp(req("7 STATUS x=1", 0, NULL), "7 ERR EINVAL", 12));
	CHECK(!strncmp(req("8 SCAN iface=wlan0 iface=wlan0", 0, NULL),
		       "8 ERR EINVAL", 12));
	/* changes: a user who is not at the console is refused */
	g_stub_scans = 0;
	CHECK(!strncmp(req("9 SCAN", 1000, NULL), "9 ERR EPERM", 11));
	CHECK(g_stub_scans == 0);
	CHECK(!strcmp(req("10 SCAN", 0, NULL), "10 OK\n") && g_stub_scans == 1);
	g_stub_may = 1; /* the console user */
	CHECK(!strcmp(req("11 SCAN iface=wlan0", 1000, NULL), "11 OK\n"));
	CHECK(!strncmp(req("12 SCAN iface=eth9", 1000, NULL), "12 ERR ENODEV",
		       13));
	g_stub_may = 0;
	/* CONNECT arguments */
	g_stub_connects = 0;
	CHECK(!strcmp(req("13 CONNECT ssid=Home%20Net password=se%20cret%3D",
			  0, NULL),
		      "13 OK\n"));
	CHECK(g_stub_connects == 1 && g_stub_last_pwlen == 8 &&
	      !memcmp(g_stub_last_pw, "se cret=", 8));
	CHECK(!strncmp(req("14 CONNECT ssid=", 0, NULL), "14 ERR EINVAL", 13));
	CHECK(!strncmp(req("15 CONNECT ssid=123456789012345678901234567890123",
			   0, NULL),
		       "15 ERR EINVAL", 13));
	CHECK(!strncmp(req("16 CONNECT ssid=a hidden=2", 0, NULL),
		       "16 ERR EINVAL", 13));
	CHECK(!strncmp(req("17 CONNECT ssid=a password=", 0, NULL),
		       "17 ERR EINVAL", 13));
	CHECK(!strncmp(req("18 CONNECT ssid=a bogus=1", 0, NULL),
		       "18 ERR EINVAL", 13));
	CHECK(g_stub_connects == 1);
	CHECK(!strncmp(req("19 FORGET ssid=a", 0, NULL), "19 ERR ENOENT", 13));
	CHECK(!strncmp(req("20 PRIORITY ssid=a value=1001", 0, NULL),
		       "20 ERR ERANGE", 13));
	CHECK(!strncmp(req("21 AUTOCONNECT ssid=a on=maybe", 0, NULL),
		       "21 ERR EINVAL", 13));
	g_stub_radio_changes = 0;
	CHECK(!strcmp(req("22 RADIO on=0", 0, NULL), "22 OK\n") &&
	      !g_radio.wifi_enabled && g_stub_radio_changes == 1);
	CHECK(!strcmp(req("23 AIRPLANE on=0", 0, NULL), "23 OK\n") &&
	      g_radio.wifi_enabled && !g_radio.airplane);
	CHECK(!strncmp(req("24 RADIO on=1", 1000, NULL), "24 ERR EPERM", 12));
	/* the error text is encoded (a single token) */
	req("25 FORGET ssid=a", 0, NULL);
	CHECK(!strchr(strchr(g_rb, ' ') + 1 + strlen("ERR ENOENT "), ' '));
	/* known networks never carry secrets */
	{
		static struct known_net k;

		memset(&k, 0, sizeof(k));
		memcpy(k.ssid, "Home", 4);
		k.ssid_len = 4;
		strcpy(k.security, NMP_SEC_WPA3);
		memcpy(k.sae, "topsecret", 9);
		k.sae_len = 9;
		strcpy(k.psk, "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
		g_known = &k;
		req("26 KNOWN", 1000, NULL);
		CHECK(strstr(g_rb, "known ssid=Home security=wpa3"));
		CHECK(!strstr(g_rb, "topsecret") && !strstr(g_rb, "746f70") &&
		      !strstr(g_rb, "00112233"));
		g_known = NULL;
	}

	/* fuzz: random request lines from fragments */
	{
		static const char *const frags[] = {
			"1",	     "0",	  "99",	     "HELLO",
			"STATUS",    "NETWORKS",  "KNOWN",   "SCAN",
			"CONNECT",   "DISCONNECT", "FORGET", "AUTOCONNECT",
			"PRIORITY",  "RADIO",	  "AIRPLANE", "SUBSCRIBE",
			"ssid=a%20", "ssid=",	  "password=x", "password=%00",
			"on=1",	     "on=x",	  "value=-7", "iface=wlan0",
			"iface=",    "security=wpa2", "hidden=1", "%",
			"=",	     "a=b=c",	  "version=1", "version=0",
		};
		for (int iter = 0; iter < 100000; iter++) {
			char line[512];
			size_t o = 0;
			int nt = 1 + (int)(rnd() % 6);

			for (int t = 0; t < nt && o < 400; t++) {
				const char *f = frags[rnd() % (sizeof(frags) /
							       sizeof(frags[0]))];

				o += (size_t)snprintf(line + o, sizeof(line) - o,
						      "%s%s", t ? " " : "", f);
			}
			if (rnd() % 8 == 0 && o)
				line[rnd() % o] = (char)rnd();
			(void)req(line, rnd() % 2 ? 0 : 1000, NULL);
		}
	}
	g_ifaces = NULL;
	g_radio.wifi_enabled = 1;
	g_radio.airplane = 0;
}

static void test_auth(void)
{
	CHECK(auth_console_decide(0, NULL, NULL, NULL) == 1);
	CHECK(auth_console_decide(1000, "1000\n", "5 1000\n", "5\n") == 1);
	CHECK(auth_console_decide(1000, "1000", "5 1000", "5") == 1);
	/* another user, another session, nobody at the console */
	CHECK(auth_console_decide(1001, "1000\n", "5 1000\n", "5\n") == 0);
	CHECK(auth_console_decide(1000, "1000\n", "5 1000\n", "6\n") == 0);
	CHECK(auth_console_decide(1000, "1000\n", "4294967295 1000\n",
				  "4294967295\n") == 0);
	CHECK(auth_console_decide(1000, NULL, "5 1000\n", "5\n") == 0);
	/* the session's user is not the console user */
	CHECK(auth_console_decide(1000, "1000\n", "5 1001\n", "5\n") == 0);
	/* strict parsing */
	CHECK(auth_console_decide(1000, " 1000\n", "5 1000\n", "5\n") == 0);
	CHECK(auth_console_decide(1000, "1000\n\n", "5 1000\n", "5\n") == 0);
	CHECK(auth_console_decide(1000, "1000\n", "5  1000\n", "5\n") == 0);
	CHECK(auth_console_decide(1000, "1000\n", "5 1000\n", "5x\n") == 0);
	CHECK(auth_console_decide(1000, "99999999999\n", "5 1000\n", "5\n") ==
	      0);
	CHECK(auth_console_decide(1000, "", "", "") == 0);
}

/* ======================================================================
 * Interfaces left alone (unmanaged.c)
 * ====================================================================== */

static void write_scratch(const char *name, const char *text)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", g_scratch, name);
	f = fopen(path, "w");
	CHECK(f != NULL);
	if (!f)
		return;
	fputs(text, f);
	fclose(f);
}

/* A Wi-Fi interface through link events: the supplicant netmgrd runs on
 * it (1/0), as iface.c drives it from iface_mode_eval. */
struct sim_if {
	int left_alone;
	int supplicant;
	int starts, stops;
};

static void sim_link_event(struct sim_if *s, int listed, int iftype)
{
	switch (iface_mode_eval(&s->left_alone, listed,
				nl80211_iftype_foreign(iftype))) {
	case MODE_LEAVE:
		if (s->supplicant) {
			s->supplicant = 0;
			s->stops++;
		}
		break;
	case MODE_TAKE:
		if (!s->supplicant) {
			s->supplicant = 1;
			s->starts++;
		}
		break;
	default:
		break;
	}
}

static void test_unmanaged(void)
{
	char names[UNMANAGED_MAX][16];
	char path[512];
	int n;

	/* parsing: comments, blanks, CRs, duplicates, invalid names */
	{
		static const char text[] =
			"# hostapd's radio\n"
			"wlan0\n"
			"  wlan1 # the second one\r\n"
			"\n"
			"\t\n"
			"wlan0\n"
			"bad name\n"
			"waytoolonginterfacename\n"
			"eth0:1\n"
			"bad/slash\n"
			"#wlan9\n"
			"last";
		n = unmanaged_parse(text, sizeof(text) - 1, names, UNMANAGED_MAX);
		CHECK(n == 4);
		CHECK(n == 4 && !strcmp(names[0], "wlan0"));
		CHECK(n == 4 && !strcmp(names[1], "wlan1"));
		CHECK(n == 4 && !strcmp(names[2], "eth0:1"));
		CHECK(n == 4 && !strcmp(names[3], "last"));
	}
	/* exactly 15 characters is a name, 16 is not */
	n = unmanaged_parse("abcdefghijklmno\nabcdefghijklmnop\n", 33, names,
			    UNMANAGED_MAX);
	CHECK(n == 1 && !strcmp(names[0], "abcdefghijklmno"));
	/* the limit */
	{
		char big[4096];
		size_t o = 0;

		for (int i = 0; i < 40; i++)
			o += (size_t)snprintf(big + o, sizeof(big) - o, "if%d\n", i);
		n = unmanaged_parse(big, o, names, UNMANAGED_MAX);
		CHECK(n == UNMANAGED_MAX);
	}
	CHECK(unmanaged_parse("", 0, names, UNMANAGED_MAX) == 0);
	CHECK(unmanaged_parse("\n\n#\n", 5, names, UNMANAGED_MAX) == 0);
	/* garbage: no crash, every result a valid name */
	for (int it = 0; it < 20000; it++) {
		char buf[300];
		size_t len = rnd() % sizeof(buf);

		for (size_t k = 0; k < len; k++) {
			uint32_t r = rnd() % 8;

			buf[k] = r == 0 ? '\n' : r == 1 ? '#' : r == 2 ? ' ' :
				 (char)(rnd() % 256);
		}
		n = unmanaged_parse(buf, len, names, UNMANAGED_MAX);
		CHECK(n >= 0 && n <= UNMANAGED_MAX);
		for (int k = 0; k < n; k++) {
			size_t l = strlen(names[k]);

			if (!(l > 0 && l <= 15)) {
				CHECK(0);
				break;
			}
		}
	}

	/* load and reload (SIGHUP): the file decides, a missing file empties */
	snprintf(path, sizeof(path), "%s/unmanaged", g_scratch);
	unlink(path);
	CHECK(unmanaged_load(path) == 0);
	CHECK(!unmanaged_listed("wlan0"));
	write_scratch("unmanaged", "wlan0\n");
	CHECK(unmanaged_load(path) == 1);
	CHECK(unmanaged_listed("wlan0"));
	CHECK(!unmanaged_listed("wlan1"));
	CHECK(!unmanaged_listed("wlan"));
	write_scratch("unmanaged", "# nothing now\nwlan1\n");
	CHECK(unmanaged_load(path) == 1);
	CHECK(!unmanaged_listed("wlan0"));
	CHECK(unmanaged_listed("wlan1"));
	unlink(path);
	CHECK(unmanaged_load(path) == 0);
	CHECK(!unmanaged_listed("wlan1"));

	/* interface types: station/client keep the supplicant */
	CHECK(!nl80211_iftype_foreign(-1));
	CHECK(!nl80211_iftype_foreign(1)); /* IBSS */
	CHECK(!nl80211_iftype_foreign(2)); /* station */
	CHECK(!nl80211_iftype_foreign(8)); /* P2P client */
	CHECK(nl80211_iftype_foreign(3)); /* AP */
	CHECK(nl80211_iftype_foreign(4)); /* AP VLAN */
	CHECK(nl80211_iftype_foreign(6)); /* monitor */
	CHECK(nl80211_iftype_foreign(7)); /* mesh */
	CHECK(nl80211_iftype_foreign(9)); /* P2P GO */

	/* transitions: station -> AP (hostapd) -> station, many link events
	 * meanwhile: one stop, one start, no restart loop */
	{
		struct sim_if s = { 0, 0, 0, 0 };

		/* appears as a station: netmgrd's (iface.c starts it) */
		CHECK(iface_mode_eval(&s.left_alone, 0, 0) == MODE_KEEP);
		s.supplicant = 1;
		s.starts = 1;
		for (int k = 0; k < 5; k++)
			sim_link_event(&s, 0, 2);
		CHECK(s.supplicant == 1 && s.starts == 1 && s.stops == 0);
		/* hostapd: down, type AP, up -- link events */
		for (int k = 0; k < 20; k++)
			sim_link_event(&s, 0, 3);
		CHECK(s.supplicant == 0 && s.stops == 1 && s.starts == 1);
		CHECK(s.left_alone == 1);
		/* hostapd stops, the interface is a station again */
		sim_link_event(&s, 0, 2);
		CHECK(s.supplicant == 1 && s.starts == 2 && s.stops == 1);
		/* listed: left alone whatever the type */
		sim_link_event(&s, 1, 2);
		CHECK(s.supplicant == 0 && s.stops == 2);
		sim_link_event(&s, 1, 3);
		sim_link_event(&s, 1, 2);
		CHECK(s.supplicant == 0 && s.starts == 2 && s.stops == 2);
		/* unlisted (SIGHUP) while an AP: still left alone */
		sim_link_event(&s, 0, 3);
		CHECK(s.supplicant == 0 && s.starts == 2);
		sim_link_event(&s, 0, 2);
		CHECK(s.supplicant == 1 && s.starts == 3);
		/* random event storms: starts and stops alternate */
		for (int it = 0; it < 10000; it++) {
			int prev = s.supplicant;

			sim_link_event(&s, (int)(rnd() % 4 == 0),
				       (int)(rnd() % 12) - 1);
			CHECK(s.starts - s.stops == s.supplicant);
			if (prev == s.supplicant)
				continue;
			/* a change only on a change of the reason */
			CHECK(s.left_alone == !s.supplicant);
		}
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: test_netmgrd <scratch-dir>\n");
		return 2;
	}
	g_scratch = argv[1];
	g_log_level = LOG_ERR;
	test_proto();
	test_dhcp_basic();
	test_dhcp_backoff_nak_reboot();
	test_dhcp_formats();
	test_dhcp_fuzz();
	test_wpa_parsers();
	test_wpa_fuzz();
	test_store();
	test_psk();
	test_policy();
	test_requests();
	test_auth();
	test_unmanaged();
	printf("netmgrd: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
