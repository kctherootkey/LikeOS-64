/*
 * netmgrd: the DHCP client state machine and packet formats (see dhcp.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "dhcp.h"

#define BOOTP_FIXED 236 /* op .. file */
#define DHCP_MAGIC 0x63825363u
#define OFF_OPTIONS (BOOTP_FIXED + 4)
#define OFF_SNAME 44
#define OFF_FILE 108
#define MIN_LEASE_S 10u
#define INFINITE 0xffffffffu

/* ---- byte helpers -------------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void wr16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

uint32_t dhcp_default_mask(uint32_t a)
{
	if ((a >> 31) == 0)
		return 0xff000000u;
	if ((a >> 30) == 2)
		return 0xffff0000u;
	return 0xffffff00u;
}

int dhcp_mask_len(uint32_t m)
{
	int n = 0;

	while (n < 32 && (m & (0x80000000u >> n)))
		n++;
	if (n < 32 && (m << n) != 0)
		return -1;
	return n;
}

/* ---- option parsing ------------------------------------------------------------- */

/* The options the client reads, each collected over every occurrence
 * (RFC 3396: a long option is split into several). */
#define OPT_BUF 1024
struct optset {
	uint16_t len[256];
	uint8_t seen[256];
	uint8_t *data[256];
	uint8_t store[12][OPT_BUF];
	int nstore;
};

static int want(uint8_t code)
{
	switch (code) {
	case 1: case 3: case 6: case 15: case 26: case 51: case 52:
	case 53: case 54: case 58: case 59: case 119: case 121:
		return 1;
	default:
		return 0;
	}
}

/* Walk one option area.  -1 on an option that runs past the end. */
static int walk(const uint8_t *p, size_t len, struct optset *o)
{
	size_t i = 0;

	while (i < len) {
		uint8_t code = p[i], l;

		if (code == 0) {
			i++;
			continue;
		}
		if (code == 255)
			return 0;
		if (i + 1 >= len)
			return -1;
		l = p[i + 1];
		if (i + 2 + l > len)
			return -1;
		if (want(code)) {
			if (!o->seen[code]) {
				if (o->nstore >= 12)
					return -1;
				o->data[code] = o->store[o->nstore++];
				o->seen[code] = 1;
			}
			if (o->len[code] + l > OPT_BUF)
				return -1;
			memcpy(o->data[code] + o->len[code], p + i + 2, l);
			o->len[code] = (uint16_t)(o->len[code] + l);
		}
		i += 2u + l;
	}
	return 0; /* no end option: tolerated */
}

static void put_ip_list(const uint8_t *d, size_t len, uint32_t *out, int max,
			int *n)
{
	*n = 0;
	for (size_t i = 0; i + 4 <= len && *n < max; i += 4) {
		uint32_t a = rd32(d + i);

		if (a == 0 || a == 0xffffffffu)
			continue;
		out[(*n)++] = a;
	}
}

static int domain_char(uint8_t c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '-' || c == '_';
}

/* RFC 3397 search list: names in DNS wire format, compression pointers
 * into the option data.  Written as "a.example b.example". */
static void parse_search(const uint8_t *d, size_t len, char *out, size_t cap)
{
	size_t pos = 0, o = 0;
	int names = 0;

	out[0] = '\0';
	while (pos < len && names < 6) {
		char name[256];
		size_t nl = 0, p = pos, next = 0;
		int jumps = 0, jumped = 0, ok = 1;

		for (;;) {
			uint8_t l;

			if (p >= len) {
				ok = 0;
				break;
			}
			l = d[p];
			if ((l & 0xc0) == 0xc0) {
				size_t t;

				if (p + 1 >= len || ++jumps > 32) {
					ok = 0;
					break;
				}
				t = (size_t)(l & 0x3f) << 8 | d[p + 1];
				if (!jumped)
					next = p + 2;
				jumped = 1;
				if (t >= len) {
					ok = 0;
					break;
				}
				p = t;
				continue;
			}
			if (l & 0xc0) {
				ok = 0;
				break;
			}
			if (l == 0) {
				if (!jumped)
					next = p + 1;
				break;
			}
			if (p + 1 + l > len || nl + l + 1 >= sizeof(name)) {
				ok = 0;
				break;
			}
			if (nl)
				name[nl++] = '.';
			for (size_t k = 0; k < l; k++) {
				if (!domain_char(d[p + 1 + k])) {
					ok = 0;
					break;
				}
				name[nl++] = (char)d[p + 1 + k];
			}
			if (!ok)
				break;
			p += 1u + l;
		}
		if (!ok)
			return; /* keep what was complete */
		name[nl] = '\0';
		if (nl && o + nl + 2 < cap) {
			if (o)
				out[o++] = ' ';
			memcpy(out + o, name, nl + 1);
			o += nl;
			names++;
		}
		if (next <= pos)
			return;
		pos = next;
	}
}

/* RFC 3442 classless static routes. */
static void parse_routes(const uint8_t *d, size_t len, struct dhcp_lease *l)
{
	size_t i = 0;

	l->nroutes = 0;
	while (i < len && l->nroutes < DHCP_MAX_ROUTES) {
		uint8_t w = d[i];
		size_t sig = (w + 7u) / 8u;
		uint8_t dst[4] = { 0, 0, 0, 0 };
		uint32_t mask;
		struct dhcp_route *r;

		if (w > 32 || i + 1 + sig + 4 > len) {
			l->nroutes = 0; /* malformed: ignore the option */
			return;
		}
		memcpy(dst, d + i + 1, sig);
		mask = w ? 0xffffffffu << (32 - w) : 0;
		r = &l->routes[l->nroutes++];
		r->dst = rd32(dst) & mask;
		r->mask = mask;
		r->gw = rd32(d + i + 1 + sig);
		i += 1 + sig + 4;
	}
}

int dhcp_parse(const uint8_t *p, size_t len, struct dhcp_msg *m)
{
	static struct optset o; /* large: not on the stack (single-threaded) */
	const uint8_t *d;

	memset(m, 0, sizeof(*m));
	if (!p || len < OFF_OPTIONS || len > 65535)
		return -1;
	if (rd32(p + BOOTP_FIXED) != DHCP_MAGIC)
		return -1;
	if (p[1] != 1 || p[2] != 6)
		return -1; /* Ethernet hardware addresses only */
	memset(&o, 0, sizeof(o));
	if (walk(p + OFF_OPTIONS, len - OFF_OPTIONS, &o) < 0)
		return -1;
	if (o.seen[52] && o.len[52] == 1) {
		uint8_t ov = o.data[52][0];

		if ((ov & 1) && walk(p + OFF_FILE, 128, &o) < 0)
			return -1;
		if ((ov & 2) && walk(p + OFF_SNAME, 64, &o) < 0)
			return -1;
	}
	m->op = p[0];
	m->xid = rd32(p + 4);
	m->yiaddr = rd32(p + 16);
	memcpy(m->chaddr, p + 28, 6);
	if (!o.seen[53] || o.len[53] != 1)
		return -1;
	m->type = o.data[53][0];
	m->l.addr = m->yiaddr;
	if (o.seen[1] && o.len[1] == 4) {
		uint32_t mk = rd32(o.data[1]);

		if (dhcp_mask_len(mk) >= 1 && dhcp_mask_len(mk) <= 31) {
			m->l.mask = mk;
			m->have_mask = 1;
		}
	}
	if (o.seen[3])
		put_ip_list(o.data[3], o.len[3], m->l.routers, DHCP_MAX_ROUTERS,
			    &m->l.nrouters);
	if (o.seen[6])
		put_ip_list(o.data[6], o.len[6], m->l.dns, DHCP_MAX_DNS,
			    &m->l.ndns);
	if (o.seen[15] && o.len[15] > 0 && o.len[15] < DHCP_DOMAIN_MAX) {
		d = o.data[15];
		size_t n = o.len[15];
		int ok = 1;

		while (n && d[n - 1] == 0)
			n--; /* some servers send a terminating NUL */
		for (size_t i = 0; i < n; i++)
			if (!domain_char(d[i]) && d[i] != '.')
				ok = 0;
		if (ok && n) {
			memcpy(m->l.domain, d, n);
			m->l.domain[n] = '\0';
		}
	}
	if (o.seen[26] && o.len[26] == 2)
		m->l.mtu = rd16(o.data[26]);
	if (o.seen[51] && o.len[51] == 4) {
		m->l.lease_s = rd32(o.data[51]);
		m->have_lease = 1;
	}
	if (o.seen[54] && o.len[54] == 4) {
		m->l.server = rd32(o.data[54]);
		m->have_server = m->l.server != 0;
	}
	if (o.seen[58] && o.len[58] == 4)
		m->l.t1_s = rd32(o.data[58]);
	if (o.seen[59] && o.len[59] == 4)
		m->l.t2_s = rd32(o.data[59]);
	if (o.seen[119])
		parse_search(o.data[119], o.len[119], m->l.search,
			     sizeof(m->l.search));
	if (o.seen[121])
		parse_routes(o.data[121], o.len[121], &m->l);
	return 0;
}

/* ---- packet building ---------------------------------------------------------------- */

size_t dhcp_build(const struct dhcp_client *c, uint8_t type, uint8_t *buf,
		  size_t cap, uint64_t now)
{
	static const uint8_t params[] = { 1,  3,  6,  15, 26,  28,
					  51, 54, 58, 59, 119, 121 };
	size_t o = OFF_OPTIONS;
	uint64_t secs = now > c->exch_start_ms ?
				(now - c->exch_start_ms) / 1000 : 0;
	uint32_t ciaddr = 0, reqip = 0, server = 0;
	size_t hl;

	if (cap < 548)
		return 0;
	memset(buf, 0, 548);
	buf[0] = 1; /* BOOTREQUEST */
	buf[1] = 1; /* Ethernet */
	buf[2] = 6;
	wr32(buf + 4, c->xid);
	wr16(buf + 8, (uint16_t)(secs > 65535 ? 65535 : secs));
	memcpy(buf + 28, c->mac, 6);
	wr32(buf + BOOTP_FIXED, DHCP_MAGIC);

	switch (type) {
	case DHCPREQUEST:
		if (c->state == DHCP_REQUESTING) {
			reqip = c->offer.addr;
			server = c->offer.server;
		} else if (c->state == DHCP_REBOOTING) {
			reqip = c->reboot_addr;
		} else {
			ciaddr = c->lease.addr; /* RENEWING / REBINDING */
		}
		break;
	case DHCPRELEASE:
	case DHCPDECLINE:
		ciaddr = type == DHCPRELEASE ? c->lease.addr : 0;
		server = c->lease.server;
		if (type == DHCPDECLINE) {
			reqip = c->offer.addr;
			server = c->offer.server;
		}
		break;
	default:
		break;
	}
	wr32(buf + 12, ciaddr);

	buf[o++] = 53;
	buf[o++] = 1;
	buf[o++] = type;
	buf[o++] = 61; /* client identifier: hardware type + address */
	buf[o++] = 7;
	buf[o++] = 1;
	memcpy(buf + o, c->mac, 6);
	o += 6;
	if (reqip) {
		buf[o++] = 50;
		buf[o++] = 4;
		wr32(buf + o, reqip);
		o += 4;
	}
	if (server) {
		buf[o++] = 54;
		buf[o++] = 4;
		wr32(buf + o, server);
		o += 4;
	}
	if (type == DHCPDISCOVER || type == DHCPREQUEST) {
		buf[o++] = 55;
		buf[o++] = sizeof(params);
		memcpy(buf + o, params, sizeof(params));
		o += sizeof(params);
		buf[o++] = 57; /* maximum message size */
		buf[o++] = 2;
		wr16(buf + o, 1500 - 28);
		o += 2;
		hl = strnlen(c->hostname, sizeof(c->hostname));
		if (hl && hl < 64) {
			buf[o++] = 12;
			buf[o++] = (uint8_t)hl;
			memcpy(buf + o, c->hostname, hl);
			o += hl;
		}
	}
	buf[o++] = 255;
	if (o < 300)
		o = 300; /* the BOOTP minimum some servers insist on */
	return o;
}

/* ---- IPv4/UDP ----------------------------------------------------------------- */

static uint32_t csum_add(uint32_t sum, const uint8_t *p, size_t len)
{
	for (size_t i = 0; i + 1 < len; i += 2)
		sum += (uint32_t)(p[i] << 8 | p[i + 1]);
	if (len & 1)
		sum += (uint32_t)p[len - 1] << 8;
	return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

const uint8_t *dhcp_udp_payload(const uint8_t *ip, size_t len, size_t *plen)
{
	size_t ihl, tot, ulen;
	const uint8_t *u;
	uint32_t sum;

	if (len < 28 || (ip[0] >> 4) != 4)
		return NULL;
	ihl = (size_t)(ip[0] & 15) * 4;
	tot = rd16(ip + 2);
	if (ihl < 20 || tot < ihl + 8 || tot > len)
		return NULL;
	if (csum_fold(csum_add(0, ip, ihl)) != 0)
		return NULL;
	if (rd16(ip + 6) & 0x3fff)
		return NULL; /* a fragment */
	if (ip[9] != 17)
		return NULL;
	u = ip + ihl;
	ulen = rd16(u + 4);
	if (rd16(u) != 67 || rd16(u + 2) != 68)
		return NULL;
	if (ulen < 8 || ulen > tot - ihl)
		return NULL;
	if (rd16(u + 6)) {
		uint8_t ph[12];

		memcpy(ph, ip + 12, 8);
		ph[8] = 0;
		ph[9] = 17;
		wr16(ph + 10, (uint16_t)ulen);
		sum = csum_add(0, ph, 12);
		sum = csum_add(sum, u, ulen);
		if (csum_fold(sum) != 0)
			return NULL;
	}
	*plen = ulen - 8;
	return u + 8;
}

size_t dhcp_udp_build(uint8_t *buf, size_t cap, uint32_t src, uint32_t dst,
		      const uint8_t *payload, size_t plen, uint16_t ip_id)
{
	size_t tot = 20 + 8 + plen;
	uint8_t *u = buf + 20;
	uint8_t ph[12];
	uint32_t sum;
	uint16_t cs;

	if (tot > cap || tot > 65535)
		return 0;
	memset(buf, 0, 28);
	buf[0] = 0x45;
	wr16(buf + 2, (uint16_t)tot);
	wr16(buf + 4, ip_id);
	buf[8] = 64;
	buf[9] = 17;
	wr32(buf + 12, src);
	wr32(buf + 16, dst);
	wr16(buf + 10, csum_fold(csum_add(0, buf, 20)));
	wr16(u, 68);
	wr16(u + 2, 67);
	wr16(u + 4, (uint16_t)(8 + plen));
	memmove(u + 8, payload, plen);
	memcpy(ph, buf + 12, 8);
	ph[8] = 0;
	ph[9] = 17;
	wr16(ph + 10, (uint16_t)(8 + plen));
	sum = csum_add(0, ph, 12);
	sum = csum_add(sum, u, 8 + plen);
	cs = csum_fold(sum);
	wr16(u + 6, cs ? cs : 0xffff);
	return tot;
}

/* ---- the state machine ---------------------------------------------------------- */

const char *dhcp_state_name(enum dhcp_state s)
{
	static const char *const n[] = { "stopped",   "init",	 "selecting",
					 "requesting", "rebooting", "bound",
					 "renewing",  "rebinding" };

	return (unsigned)s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

void dhcp_init(struct dhcp_client *c, const uint8_t mac[6],
	       const struct dhcp_ops *ops, void *ctx)
{
	memset(c, 0, sizeof(*c));
	memcpy(c->mac, mac, 6);
	c->ops = ops;
	c->ctx = ctx;
	c->state = DHCP_STOPPED;
}

uint64_t dhcp_deadline(const struct dhcp_client *c)
{
	return c->state == DHCP_STOPPED ? 0 : c->timer_ms;
}

uint64_t dhcp_lease_end(const struct dhcp_lease *l)
{
	if (l->lease_s == INFINITE)
		return UINT64_MAX;
	return l->start_ms + (uint64_t)l->lease_s * 1000;
}

static uint64_t t1_end(const struct dhcp_lease *l)
{
	return l->lease_s == INFINITE ? UINT64_MAX :
					l->start_ms + (uint64_t)l->t1_s * 1000;
}

static uint64_t t2_end(const struct dhcp_lease *l)
{
	return l->lease_s == INFINITE ? UINT64_MAX :
					l->start_ms + (uint64_t)l->t2_s * 1000;
}

/* Back-off for retransmission number `n' (0-based): 4, 8, 16, 32, 64 s,
 * +-1 s. */
static uint64_t backoff_ms(struct dhcp_client *c, int n)
{
	uint64_t base = 4000ull << (n < 4 ? n : 4);
	uint32_t r = c->ops->rand32(c->ctx) % 2001u; /* 0..2000 */

	return base - 1000 + r;
}

static void send_msg(struct dhcp_client *c, uint8_t type, uint64_t now,
		     uint32_t dst)
{
	uint8_t buf[DHCP_PKT_MAX];
	size_t n = dhcp_build(c, type, buf, sizeof(buf), now);
	uint32_t src = 0;

	if (c->state == DHCP_RENEWING || c->state == DHCP_REBINDING ||
	    type == DHCPRELEASE)
		src = c->lease.addr;
	if (n)
		(void)c->ops->send(c->ctx, buf, n, dst, src);
}

static void new_xid(struct dhcp_client *c, uint64_t now)
{
	c->xid = c->ops->rand32(c->ctx);
	c->exch_start_ms = now;
	c->tries = 0;
}

static void go_init(struct dhcp_client *c, uint64_t now, uint64_t delay)
{
	c->state = DHCP_INIT;
	c->timer_ms = now + delay;
	if (!c->timer_ms)
		c->timer_ms = 1;
}

static void send_discover(struct dhcp_client *c, uint64_t now)
{
	if (c->state != DHCP_SELECTING) {
		new_xid(c, now);
		c->state = DHCP_SELECTING;
	}
	send_msg(c, DHCPDISCOVER, now, 0xffffffffu);
	c->timer_ms = now + backoff_ms(c, c->tries);
	c->tries++;
}

static void lose_lease(struct dhcp_client *c, int why)
{
	if (c->have_lease) {
		c->have_lease = 0;
		c->ops->unbound(c->ctx, why);
	}
}

void dhcp_start(struct dhcp_client *c, uint64_t now,
		const struct dhcp_lease *remembered)
{
	c->naks = 0;
	c->have_lease = 0;
	memset(&c->lease, 0, sizeof(c->lease));
	memset(&c->offer, 0, sizeof(c->offer));
	if (remembered && remembered->addr) {
		new_xid(c, now);
		c->reboot_addr = remembered->addr;
		c->state = DHCP_REBOOTING;
		c->req_sent_ms = now;
		send_msg(c, DHCPREQUEST, now, 0xffffffffu);
		c->timer_ms = now + backoff_ms(c, 0);
		c->tries = 1;
		return;
	}
	c->state = DHCP_INIT;
	send_discover(c, now);
}

void dhcp_stop(struct dhcp_client *c, uint64_t now, int release)
{
	if (release && c->have_lease && c->lease.server &&
	    (c->state == DHCP_BOUND || c->state == DHCP_RENEWING ||
	     c->state == DHCP_REBINDING)) {
		c->xid = c->ops->rand32(c->ctx);
		send_msg(c, DHCPRELEASE, now, c->lease.server);
	}
	c->state = DHCP_STOPPED;
	c->timer_ms = 0;
	c->have_lease = 0;
}

/* Sanitize the times of a fresh lease. */
static void fix_times(struct dhcp_lease *l)
{
	if (l->lease_s == 0)
		l->lease_s = 3600;
	if (l->lease_s != INFINITE) {
		if (l->lease_s < MIN_LEASE_S)
			l->lease_s = MIN_LEASE_S;
		if (!l->t1_s || l->t1_s >= l->lease_s)
			l->t1_s = l->lease_s / 2;
		if (!l->t2_s || l->t2_s >= l->lease_s || l->t2_s <= l->t1_s)
			l->t2_s = (uint32_t)((uint64_t)l->lease_s * 7 / 8);
		if (l->t2_s <= l->t1_s)
			l->t2_s = l->t1_s + 1;
	}
}

static int usable_addr(uint32_t a)
{
	uint8_t hi = (uint8_t)(a >> 24);

	return a != 0 && hi != 0 && hi != 127 && hi < 224;
}

static void accept_ack(struct dhcp_client *c, uint64_t now,
		       const struct dhcp_msg *m)
{
	struct dhcp_lease l = m->l;
	int renewed;

	if (!m->have_mask)
		l.mask = dhcp_default_mask(l.addr);
	if (!m->have_server)
		l.server = c->state == DHCP_REQUESTING ? c->offer.server :
							   c->lease.server;
	if (!m->have_lease)
		l.lease_s = 0; /* -> 1 hour */
	l.start_ms = c->req_sent_ms;
	fix_times(&l);
	renewed = c->have_lease && c->lease.addr == l.addr &&
		  c->lease.mask == l.mask;
	if (c->have_lease && !renewed)
		lose_lease(c, DHCP_END_NAK);
	c->lease = l;
	c->have_lease = 1;
	c->naks = 0;
	c->state = DHCP_BOUND;
	c->timer_ms = t1_end(&l) == UINT64_MAX ? UINT64_MAX : t1_end(&l);
	c->ops->bound(c->ctx, &c->lease, renewed);
	(void)now;
}

void dhcp_input(struct dhcp_client *c, uint64_t now, const uint8_t *p,
		size_t len)
{
	struct dhcp_msg m;

	if (c->state == DHCP_STOPPED || c->state == DHCP_INIT ||
	    c->state == DHCP_BOUND)
		return;
	if (dhcp_parse(p, len, &m) < 0)
		return;
	if (m.op != 2 || m.xid != c->xid || memcmp(m.chaddr, c->mac, 6))
		return;

	switch (c->state) {
	case DHCP_SELECTING:
		if (m.type != DHCPOFFER || !m.have_server ||
		    !usable_addr(m.yiaddr))
			return;
		c->offer = m.l;
		if (!m.have_mask)
			c->offer.mask = dhcp_default_mask(m.yiaddr);
		c->state = DHCP_REQUESTING;
		c->tries = 0;
		c->req_sent_ms = now;
		send_msg(c, DHCPREQUEST, now, 0xffffffffu);
		c->timer_ms = now + backoff_ms(c, 0);
		c->tries = 1;
		return;
	case DHCP_REQUESTING:
	case DHCP_REBOOTING:
	case DHCP_RENEWING:
	case DHCP_REBINDING:
		if (m.type == DHCPNAK) {
			/* a NAK must come from the server we asked (when we
			 * know it) */
			if (c->state == DHCP_REQUESTING && m.have_server &&
			    m.l.server != c->offer.server)
				return;
			lose_lease(c, DHCP_END_NAK);
			c->naks++;
			go_init(c, now,
				c->naks <= 1 ? 0 :
					       (uint64_t)1000
						       << (c->naks < 6 ? c->naks :
									 5));
			return;
		}
		if (m.type != DHCPACK || !usable_addr(m.yiaddr))
			return;
		if (c->state == DHCP_REQUESTING && m.yiaddr != c->offer.addr)
			return;
		if (c->state == DHCP_REBOOTING && m.yiaddr != c->reboot_addr)
			return;
		accept_ack(c, now, &m);
		return;
	default:
		return;
	}
}

void dhcp_timer(struct dhcp_client *c, uint64_t now)
{
	if (c->state == DHCP_STOPPED || !c->timer_ms || now < c->timer_ms)
		return;
	switch (c->state) {
	case DHCP_INIT:
	case DHCP_SELECTING:
		send_discover(c, now);
		return;
	case DHCP_REQUESTING:
		if (c->tries >= 4) {
			go_init(c, now, 0);
			send_discover(c, now);
			return;
		}
		c->req_sent_ms = now;
		send_msg(c, DHCPREQUEST, now, 0xffffffffu);
		c->timer_ms = now + backoff_ms(c, c->tries);
		c->tries++;
		return;
	case DHCP_REBOOTING:
		if (c->tries >= 2) {
			go_init(c, now, 0);
			send_discover(c, now);
			return;
		}
		c->req_sent_ms = now;
		send_msg(c, DHCPREQUEST, now, 0xffffffffu);
		c->timer_ms = now + backoff_ms(c, c->tries);
		c->tries++;
		return;
	case DHCP_BOUND:
	case DHCP_RENEWING:
	case DHCP_REBINDING: {
		uint64_t t2 = t2_end(&c->lease), end = dhcp_lease_end(&c->lease);
		uint64_t next, limit;
		uint32_t dst;

		if (now >= end) {
			lose_lease(c, DHCP_END_EXPIRED);
			go_init(c, now, 0);
			send_discover(c, now);
			return;
		}
		if (now >= t2) {
			if (c->state != DHCP_REBINDING) {
				c->state = DHCP_REBINDING;
				new_xid(c, now);
			}
			limit = end;
			dst = 0xffffffffu;
		} else {
			if (c->state != DHCP_RENEWING) {
				c->state = DHCP_RENEWING;
				new_xid(c, now);
			}
			limit = t2;
			dst = c->lease.server ? c->lease.server : 0xffffffffu;
		}
		c->req_sent_ms = now;
		send_msg(c, DHCPREQUEST, now, dst);
		next = (limit - now) / 2;
		if (next < 60000)
			next = 60000;
		c->timer_ms = now + next;
		if (c->timer_ms > limit)
			c->timer_ms = limit;
		return;
	}
	default:
		return;
	}
}
