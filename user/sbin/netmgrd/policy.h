/*
 * netmgrd: which connection is the primary one, and the DNS that follows
 * it.  Pure functions (host-tested).
 *
 * The primary connection is the usable one (link up: carrier and the
 * operational state up, and an IPv4 address) with the lowest route metric
 * -- Ethernet (100) before Wi-Fi (600), as the routing table prefers it --
 * the lower interface index on a tie.  DNS comes from the primary when it
 * has servers, else from the best other usable connection that has some,
 * else from the static configuration (the resolv.conf the system shipped,
 * saved by netmgrd the first time it replaced it).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_POLICY_H
#define NETMGRD_POLICY_H

#include <stddef.h>
#include <stdint.h>

#define POL_DNS_MAX 4
#define RESOLV_MARKER "# netmgrd: generated"

struct pol_conn {
	const char *name;
	int ifindex;
	int usable;
	int metric;
	uint32_t dns[POL_DNS_MAX]; /* host order */
	int ndns;
	const char *search; /* "a.example b.example" or "" */
};

/* Index of the primary connection, -1 when none is usable. */
int policy_primary(const struct pol_conn *c, int n);
/* Index of the connection whose DNS servers are used, -1: static. */
int policy_dns_source(const struct pol_conn *c, int n, int primary);

/* The nameservers of a resolv.conf text (host order), up to `max'. */
int policy_static_dns(const char *text, size_t len, uint32_t *out, int max);
/* Is this resolv.conf one netmgrd wrote? */
int policy_is_generated(const char *text, size_t len);

/* The resolv.conf text for `src' (NULL: the static text is used as it is,
 * marked as generated).  Returns the length or -1. */
long policy_resolv_conf(const struct pol_conn *src, const char *static_text,
			size_t static_len, char *buf, size_t cap);

#endif
