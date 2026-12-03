/*
 * netmgrd: the DHCP client (RFC 2131, options RFC 2132, 3397, 3442).
 *
 * A pure state machine: it is given packets (the UDP payload of what the
 * packet socket received), the time (monotonic milliseconds) and timer
 * expiries, and acts through the callbacks in struct dhcp_ops.  It does no
 * I/O, so it runs unchanged against a scripted server in the host tests.
 *
 * States (RFC 2131 4.4): INIT -> SELECTING (DISCOVER sent) -> REQUESTING
 * (REQUEST for an OFFER) -> BOUND -> RENEWING (T1, unicast REQUEST to the
 * server) -> REBINDING (T2, broadcast REQUEST) -> back to INIT at expiry.
 * With a remembered lease the client starts in INIT-REBOOT (REBOOTING:
 * broadcast REQUEST for the old address) and falls back to INIT after two
 * unanswered requests (about 12 s: another network) or a NAK.
 *
 * Retransmissions: 4, 8, 16, 32, 64 s (and 64 s from then on), each +-1 s of
 * random jitter (RFC 2131 4.1); in RENEWING/REBINDING half the time left to
 * T2/expiry, at least 60 s.
 *
 * Addresses in this interface are in HOST byte order.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_DHCP_H
#define NETMGRD_DHCP_H

#include <stddef.h>
#include <stdint.h>

#define DHCP_MAX_DNS 4
#define DHCP_MAX_ROUTERS 4
#define DHCP_MAX_ROUTES 16
#define DHCP_SEARCH_MAX 256
#define DHCP_DOMAIN_MAX 128
#define DHCP_PKT_MAX 1500

/* Message types (option 53). */
#define DHCPDISCOVER 1
#define DHCPOFFER 2
#define DHCPREQUEST 3
#define DHCPDECLINE 4
#define DHCPACK 5
#define DHCPNAK 6
#define DHCPRELEASE 7

struct dhcp_route {
	uint32_t dst, mask, gw;
};

struct dhcp_lease {
	uint32_t addr, mask, server;
	uint32_t routers[DHCP_MAX_ROUTERS];
	int nrouters;
	uint32_t dns[DHCP_MAX_DNS];
	int ndns;
	struct dhcp_route routes[DHCP_MAX_ROUTES]; /* option 121 */
	int nroutes;
	uint32_t lease_s, t1_s, t2_s; /* 0xffffffff lease = infinite */
	uint16_t mtu; /* 0 = none given */
	char domain[DHCP_DOMAIN_MAX]; /* option 15 */
	char search[DHCP_SEARCH_MAX]; /* option 119, blank-separated */
	uint64_t start_ms; /* when the REQUEST that got the ACK was sent */
};

/* A parsed DHCP message (what the client needs of it). */
struct dhcp_msg {
	uint8_t op, type;
	uint32_t xid;
	uint8_t chaddr[6];
	uint32_t yiaddr;
	int have_server, have_lease, have_mask;
	struct dhcp_lease l;
};

enum dhcp_state {
	DHCP_STOPPED = 0,
	DHCP_INIT,
	DHCP_SELECTING,
	DHCP_REQUESTING,
	DHCP_REBOOTING,
	DHCP_BOUND,
	DHCP_RENEWING,
	DHCP_REBINDING,
};

/* Why a lease ended. */
#define DHCP_END_EXPIRED 1
#define DHCP_END_NAK 2

struct dhcp_ops {
	/* Send `len' bytes of BOOTP (the UDP payload) to `dst' (host order;
	 * 0xffffffff = broadcast on the link, from 0.0.0.0 unless the client
	 * has an address).  0 or -errno. */
	int (*send)(void *ctx, const uint8_t *pkt, size_t len, uint32_t dst,
		    uint32_t src);
	/* A lease was obtained (renewed == 1: the same address again). */
	void (*bound)(void *ctx, const struct dhcp_lease *l, int renewed);
	/* The lease ended (DHCP_END_*); the address must be removed. */
	void (*unbound)(void *ctx, int why);
	/* A random number (xid, jitter). */
	uint32_t (*rand32)(void *ctx);
};

struct dhcp_client {
	enum dhcp_state state;
	uint8_t mac[6];
	uint32_t xid;
	uint64_t timer_ms; /* next action; 0 = none */
	uint64_t exch_start_ms; /* first packet of this exchange (secs field) */
	uint64_t req_sent_ms; /* the REQUEST being answered */
	int tries;
	int naks; /* consecutive NAKs (restart back-off) */
	struct dhcp_lease offer;
	struct dhcp_lease lease;
	int have_lease; /* `lease' is configured on the interface */
	uint32_t reboot_addr;
	const struct dhcp_ops *ops;
	void *ctx;
	char hostname[64]; /* option 12, "" = none */
};

void dhcp_init(struct dhcp_client *c, const uint8_t mac[6],
	       const struct dhcp_ops *ops, void *ctx);
/* Start (or restart) at `now'.  With `remembered' (a lease of this network
 * that has not expired) the client asks for that address first. */
void dhcp_start(struct dhcp_client *c, uint64_t now,
		const struct dhcp_lease *remembered);
/* Stop: no callbacks; the caller removes what the lease configured.  With
 * `release' a DHCPRELEASE is sent first when bound. */
void dhcp_stop(struct dhcp_client *c, uint64_t now, int release);
/* A received UDP payload (from port 67 to port 68). */
void dhcp_input(struct dhcp_client *c, uint64_t now, const uint8_t *p,
		size_t len);
/* Run the timer when `now' >= dhcp_deadline(). */
void dhcp_timer(struct dhcp_client *c, uint64_t now);
uint64_t dhcp_deadline(const struct dhcp_client *c);
const char *dhcp_state_name(enum dhcp_state s);
/* Lease end time in monotonic ms (UINT64_MAX = infinite). */
uint64_t dhcp_lease_end(const struct dhcp_lease *l);

/* ---- the packet formats ---------------------------------------------------- */

/* Parse a BOOTP/DHCP message; 0 or -1 when malformed (any length or option
 * out of bounds, no magic cookie, no message type). */
int dhcp_parse(const uint8_t *p, size_t len, struct dhcp_msg *m);
/* Build a client message of `type'; returns its length (>= 300) or 0. */
size_t dhcp_build(const struct dhcp_client *c, uint8_t type, uint8_t *buf,
		  size_t cap, uint64_t now);

/* An IPv4/UDP datagram as a packet socket (SOCK_DGRAM) delivers it: the
 * UDP payload when it is a whole, valid datagram from port 67 to port 68
 * (header and UDP checksums verified), else NULL. */
const uint8_t *dhcp_udp_payload(const uint8_t *ip, size_t len, size_t *plen);
/* Build IPv4 + UDP headers (68 -> 67) around `payload' into `buf'; returns
 * the datagram length or 0.  Addresses in host order. */
size_t dhcp_udp_build(uint8_t *buf, size_t cap, uint32_t src, uint32_t dst,
		      const uint8_t *payload, size_t plen, uint16_t ip_id);

/* The classful default netmask of an address (no option 1). */
uint32_t dhcp_default_mask(uint32_t addr);
/* Prefix length of a contiguous mask, -1 when not contiguous. */
int dhcp_mask_len(uint32_t mask);

#endif
