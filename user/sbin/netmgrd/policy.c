/*
 * netmgrd: primary connection and DNS selection (see policy.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdio.h>
#include <string.h>

#include "policy.h"

static int better(const struct pol_conn *a, const struct pol_conn *b)
{
	if (a->metric != b->metric)
		return a->metric < b->metric;
	return a->ifindex < b->ifindex;
}

int policy_primary(const struct pol_conn *c, int n)
{
	int best = -1;

	for (int i = 0; i < n; i++) {
		if (!c[i].usable)
			continue;
		if (best < 0 || better(&c[i], &c[best]))
			best = i;
	}
	return best;
}

int policy_dns_source(const struct pol_conn *c, int n, int primary)
{
	int best = -1;

	if (primary >= 0 && primary < n && c[primary].usable &&
	    c[primary].ndns > 0)
		return primary;
	for (int i = 0; i < n; i++) {
		if (!c[i].usable || c[i].ndns <= 0)
			continue;
		if (best < 0 || better(&c[i], &c[best]))
			best = i;
	}
	return best;
}

static int parse_ip(const char *s, size_t len, uint32_t *out)
{
	uint32_t v = 0;
	size_t i = 0;

	for (int part = 0; part < 4; part++) {
		unsigned x = 0;
		int d = 0;

		while (i < len && s[i] >= '0' && s[i] <= '9') {
			x = x * 10 + (unsigned)(s[i++] - '0');
			if (++d > 3 || x > 255)
				return -1;
		}
		if (!d)
			return -1;
		v = v << 8 | x;
		if (part < 3) {
			if (i >= len || s[i] != '.')
				return -1;
			i++;
		}
	}
	if (i != len)
		return -1;
	*out = v;
	return 0;
}

int policy_static_dns(const char *text, size_t len, uint32_t *out, int max)
{
	size_t pos = 0;
	int n = 0;

	while (pos < len && n < max) {
		size_t e = pos, s;

		while (e < len && text[e] != '\n')
			e++;
		s = pos;
		pos = e + 1;
		while (s < e && (text[s] == ' ' || text[s] == '\t'))
			s++;
		if (e - s > 11 && !memcmp(text + s, "nameserver", 10) &&
		    (text[s + 10] == ' ' || text[s + 10] == '\t')) {
			size_t a = s + 10, b;

			while (a < e && (text[a] == ' ' || text[a] == '\t'))
				a++;
			b = a;
			while (b < e && text[b] != ' ' && text[b] != '\t' &&
			       text[b] != '#' && text[b] != '\r')
				b++;
			if (parse_ip(text + a, b - a, &out[n]) == 0 && out[n])
				n++;
		}
	}
	return n;
}

int policy_is_generated(const char *text, size_t len)
{
	size_t ml = strlen(RESOLV_MARKER);

	return len >= ml && !memcmp(text, RESOLV_MARKER, ml);
}

static int search_ok(const char *s)
{
	for (; *s; s++) {
		char c = *s;

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '.' || c == '-' ||
		      c == '_' || c == ' '))
			return 0;
	}
	return 1;
}

long policy_resolv_conf(const struct pol_conn *src, const char *static_text,
			size_t static_len, char *buf, size_t cap)
{
	size_t o = 0;
	int n;

#define ADD(...)                                                      \
	do {                                                          \
		n = snprintf(buf + o, cap - o, __VA_ARGS__);          \
		if (n < 0 || (size_t)n >= cap - o)                    \
			return -1;                                    \
		o += (size_t)n;                                       \
	} while (0)

	if (!cap)
		return -1;
	buf[0] = '\0';
	if (!src) {
		ADD("%s from the static configuration\n", RESOLV_MARKER);
		ADD("# (/var/lib/netmgr/resolv.conf.static); netmgrd rewrites "
		    "this file.\n");
		if (static_text) {
			/* the static text, without an older marker line */
			size_t s = 0;

			if (policy_is_generated(static_text, static_len)) {
				while (s < static_len && static_text[s] != '\n')
					s++;
				if (s < static_len)
					s++;
			}
			if (static_len - s >= cap - o)
				return -1;
			memcpy(buf + o, static_text + s, static_len - s);
			o += static_len - s;
			buf[o] = '\0';
		}
		return (long)o;
	}
	ADD("%s for %s\n", RESOLV_MARKER, src->name);
	ADD("# netmgrd rewrites this file when the primary connection "
	    "changes.\n");
	if (src->search && *src->search && search_ok(src->search) &&
	    strlen(src->search) < 256)
		ADD("search %s\n", src->search);
	for (int i = 0; i < src->ndns && i < POL_DNS_MAX; i++) {
		uint32_t a = src->dns[i];

		ADD("nameserver %u.%u.%u.%u\n", a >> 24, (a >> 16) & 255,
		    (a >> 8) & 255, a & 255);
	}
	ADD("options timeout:2 attempts:2\n");
#undef ADD
	return (long)o;
}
