/*
 * netmgr protocol helpers (see include/netmgr/proto.h).  Pure functions:
 * shared by netmgrd and libnetmgr and tested on the build machine.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <string.h>

#include "netmgr/proto.h"

static const char g_hex[] = "0123456789ABCDEF";

static int must_escape(unsigned char c)
{
	return c < 0x21 || c > 0x7e || c == '%' || c == '=';
}

size_t nmp_encode(char *dst, size_t cap, const void *src, size_t n)
{
	const unsigned char *s = src;
	size_t need = 0, out = 0;
	int full = cap == 0;

	for (size_t i = 0; i < n; i++) {
		unsigned char c = s[i];
		size_t w = must_escape(c) ? 3 : 1;

		/* stop writing at the first token that does not fit */
		if (!full && out + w < cap) {
			if (w == 3) {
				dst[out++] = '%';
				dst[out++] = g_hex[c >> 4];
				dst[out++] = g_hex[c & 15];
			} else {
				dst[out++] = (char)c;
			}
		} else {
			full = 1;
		}
		need += w;
	}
	if (cap)
		dst[out] = '\0';
	return need;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

long nmp_decode(void *dst, size_t cap, const char *src)
{
	unsigned char *d = dst;
	size_t out = 0;

	if (!cap)
		return -1;
	for (const char *p = src; *p; p++) {
		unsigned char c = (unsigned char)*p;
		int v;

		if (c == '%') {
			int hi = hexval(p[1]), lo;

			if (hi < 0)
				return -1;
			lo = hexval(p[2]);
			if (lo < 0)
				return -1;
			v = hi * 16 + lo;
			p += 2;
		} else if (must_escape(c)) {
			return -1;
		} else {
			v = c;
		}
		if (out + 1 >= cap)
			return -1;
		d[out++] = (unsigned char)v;
	}
	d[out] = 0;
	return (long)out;
}

int nmp_split(char *line, char **tok, int max)
{
	int n = 0;
	char *p = line;

	if (!*p)
		return 0;
	for (;;) {
		char *start = p;

		while (*p && *p != ' ') {
			unsigned char c = (unsigned char)*p;

			if (c < 0x20 || c == 0x7f)
				return -1;
			p++;
		}
		if (p == start)
			return -1; /* empty token */
		if (n >= max)
			return -1;
		tok[n++] = start;
		if (!*p)
			break;
		*p++ = '\0';
		if (!*p)
			return -1; /* trailing blank */
	}
	return n;
}

const char *nmp_find(char *const *tok, int n, int first, const char *key,
		     int *dup)
{
	size_t kl = strlen(key);
	const char *found = NULL;

	for (int i = first; i < n; i++) {
		if (strncmp(tok[i], key, kl) == 0 && tok[i][kl] == '=') {
			if (found) {
				if (dup)
					*dup = 1;
				return found;
			}
			found = tok[i] + kl + 1;
		}
	}
	return found;
}

int nmp_parse_u64(const char *s, uint64_t max, uint64_t *out)
{
	uint64_t v = 0;

	if (!s || !*s)
		return -1;
	for (; *s; s++) {
		unsigned d;

		if (*s < '0' || *s > '9')
			return -1;
		d = (unsigned)(*s - '0');
		if (v > (UINT64_MAX - d) / 10)
			return -1;
		v = v * 10 + d;
	}
	if (v > max)
		return -1;
	*out = v;
	return 0;
}

int nmp_parse_i64(const char *s, int64_t min, int64_t max, int64_t *out)
{
	uint64_t u;
	int neg = 0;

	if (!s)
		return -1;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	if (nmp_parse_u64(s, (uint64_t)INT64_MAX + (neg ? 1u : 0u), &u) < 0)
		return -1;
	if (neg) {
		int64_t v = u == (uint64_t)INT64_MAX + 1u ? INT64_MIN :
							     -(int64_t)u;
		if (v < min || v > max)
			return -1;
		*out = v;
	} else {
		if ((int64_t)u < min || (int64_t)u > max)
			return -1;
		*out = (int64_t)u;
	}
	return 0;
}

int nmp_parse_bool(const char *s)
{
	if (!s)
		return -1;
	if (!strcmp(s, "1") || !strcmp(s, "on") || !strcmp(s, "yes"))
		return 1;
	if (!strcmp(s, "0") || !strcmp(s, "off") || !strcmp(s, "no"))
		return 0;
	return -1;
}

static const struct {
	int num;
	const char *name;
} g_errs[] = {
	{ EPERM, "EPERM" },
	{ ENOENT, "ENOENT" },
	{ ESRCH, "ESRCH" },
	{ EIO, "EIO" },
	{ ENXIO, "ENXIO" },
	{ E2BIG, "E2BIG" },
	{ EAGAIN, "EAGAIN" },
	{ ENOMEM, "ENOMEM" },
	{ EACCES, "EACCES" },
	{ EBUSY, "EBUSY" },
	{ EEXIST, "EEXIST" },
	{ ENODEV, "ENODEV" },
	{ EINVAL, "EINVAL" },
	{ ENOSPC, "ENOSPC" },
	{ ERANGE, "ERANGE" },
	{ ENOSYS, "ENOSYS" },
	{ EPROTO, "EPROTO" },
	{ EMSGSIZE, "EMSGSIZE" },
	{ EOPNOTSUPP, "EOPNOTSUPP" },
	{ ENETDOWN, "ENETDOWN" },
	{ ENETUNREACH, "ENETUNREACH" },
	{ ECONNREFUSED, "ECONNREFUSED" },
	{ ECONNRESET, "ECONNRESET" },
	{ ENOTCONN, "ENOTCONN" },
	{ ETIMEDOUT, "ETIMEDOUT" },
	{ EALREADY, "EALREADY" },
	{ EINPROGRESS, "EINPROGRESS" },
	{ ECANCELED, "ECANCELED" },
	{ EHOSTUNREACH, "EHOSTUNREACH" },
};

const char *nmp_errname(int err)
{
	if (err < 0)
		err = -err;
	for (size_t i = 0; i < sizeof(g_errs) / sizeof(g_errs[0]); i++)
		if (g_errs[i].num == err)
			return g_errs[i].name;
	return "EIO";
}

int nmp_errnum(const char *name)
{
	if (name)
		for (size_t i = 0; i < sizeof(g_errs) / sizeof(g_errs[0]); i++)
			if (!strcmp(g_errs[i].name, name))
				return g_errs[i].num;
	return EIO;
}

/* ---- message builder ---------------------------------------------------- */

void nmp_msg_init(struct nmp_msg *m, char *buf, size_t cap)
{
	m->buf = buf;
	m->cap = cap;
	m->len = 0;
	m->line_start = 0;
	m->overflow = cap == 0;
	if (cap)
		buf[0] = '\0';
}

static void put(struct nmp_msg *m, const char *s, size_t n)
{
	if (m->overflow)
		return;
	if (m->len + n + 1 > m->cap) {
		m->overflow = 1;
		return;
	}
	memcpy(m->buf + m->len, s, n);
	m->len += n;
	m->buf[m->len] = '\0';
}

static void sep(struct nmp_msg *m)
{
	if (m->len > m->line_start)
		put(m, " ", 1);
}

void nmp_msg_line(struct nmp_msg *m, const char *word)
{
	if (m->len > m->line_start)
		nmp_msg_end(m);
	m->line_start = m->len;
	put(m, word, strlen(word));
}

void nmp_msg_word(struct nmp_msg *m, const char *word)
{
	sep(m);
	put(m, word, strlen(word));
}

static size_t fmt_u64(char *b, uint64_t v)
{
	char t[24];
	size_t n = 0, o = 0;

	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		b[o++] = t[--n];
	b[o] = '\0';
	return o;
}

void nmp_msg_u64(struct nmp_msg *m, uint64_t v)
{
	char b[24];
	size_t n = fmt_u64(b, v);

	sep(m);
	put(m, b, n);
}

void nmp_msg_kv_bytes(struct nmp_msg *m, const char *key, const void *data,
		      size_t len)
{
	const unsigned char *d = data;

	sep(m);
	put(m, key, strlen(key));
	put(m, "=", 1);
	for (size_t i = 0; i < len && !m->overflow; i++) {
		char e[3];

		if (must_escape(d[i])) {
			e[0] = '%';
			e[1] = g_hex[d[i] >> 4];
			e[2] = g_hex[d[i] & 15];
			put(m, e, 3);
		} else {
			e[0] = (char)d[i];
			put(m, e, 1);
		}
	}
}

void nmp_msg_kv(struct nmp_msg *m, const char *key, const char *value)
{
	nmp_msg_kv_bytes(m, key, value, strlen(value));
}

void nmp_msg_kv_u64(struct nmp_msg *m, const char *key, uint64_t v)
{
	char b[24];
	size_t n = fmt_u64(b, v);

	nmp_msg_kv_bytes(m, key, b, n);
}

void nmp_msg_kv_i64(struct nmp_msg *m, const char *key, int64_t v)
{
	char b[26];
	size_t n;

	if (v < 0) {
		b[0] = '-';
		n = 1 + fmt_u64(b + 1, v == INT64_MIN ? (uint64_t)INT64_MAX + 1u :
							 (uint64_t)-v);
	} else {
		n = fmt_u64(b, (uint64_t)v);
	}
	nmp_msg_kv_bytes(m, key, b, n);
}

void nmp_msg_enc(struct nmp_msg *m, const char *text)
{
	size_t n = strlen(text);

	sep(m);
	if (!n) {
		/* an empty message still needs a token */
		put(m, "-", 1);
		return;
	}
	for (size_t i = 0; i < n && !m->overflow; i++) {
		unsigned char c = (unsigned char)text[i];
		char e[3];

		if (must_escape(c)) {
			e[0] = '%';
			e[1] = g_hex[c >> 4];
			e[2] = g_hex[c & 15];
			put(m, e, 3);
		} else {
			e[0] = (char)c;
			put(m, e, 1);
		}
	}
}

void nmp_msg_end(struct nmp_msg *m)
{
	put(m, "\n", 1);
	m->line_start = m->len;
}

int nmp_msg_overflow(const struct nmp_msg *m)
{
	return m->overflow;
}

void nmp_put_len(uint8_t hdr[4], uint32_t len)
{
	hdr[0] = (uint8_t)len;
	hdr[1] = (uint8_t)(len >> 8);
	hdr[2] = (uint8_t)(len >> 16);
	hdr[3] = (uint8_t)(len >> 24);
}

uint32_t nmp_get_len(const uint8_t hdr[4])
{
	return (uint32_t)hdr[0] | (uint32_t)hdr[1] << 8 |
	       (uint32_t)hdr[2] << 16 | (uint32_t)hdr[3] << 24;
}

long nmp_next_line(const char *payload, size_t len, size_t *pos, char *line,
		   size_t cap)
{
	size_t p = *pos, e;

	if (p >= len)
		return -1;
	for (e = p; e < len && payload[e] != '\n'; e++)
		;
	if (e >= len) {
		*pos = len;
		return -2;
	}
	*pos = e + 1;
	if (e - p + 1 > cap)
		return -2;
	memcpy(line, payload + p, e - p);
	line[e - p] = '\0';
	return (long)(e - p);
}

int nmp_signal_bars(int dbm)
{
	if (dbm >= 0)
		return 0; /* not a dBm value */
	if (dbm >= -55)
		return 4;
	if (dbm >= -67)
		return 3;
	if (dbm >= -75)
		return 2;
	if (dbm >= -85)
		return 1;
	return 0;
}

int nmp_signal_percent(int dbm)
{
	if (dbm >= 0)
		return 0;
	if (dbm >= -30)
		return 100;
	if (dbm <= -90)
		return 0;
	return (dbm + 90) * 100 / 60;
}

static const char *const g_states[] = { "unavailable", "disconnected",
					"connecting", "configuring",
					"connected" };
static const char *const g_fails[] = { "other",	   "wrong-password",
				       "not-found", "timeout",
				       "rejected",  "no-address",
				       "supplicant" };

const char *nmp_state_name(int state)
{
	if (state < 0 || state >= (int)(sizeof(g_states) / sizeof(g_states[0])))
		return "unavailable";
	return g_states[state];
}

int nmp_state_num(const char *name)
{
	for (int i = 0; i < (int)(sizeof(g_states) / sizeof(g_states[0])); i++)
		if (name && !strcmp(name, g_states[i]))
			return i;
	return -1;
}

const char *nmp_fail_name(int reason)
{
	if (reason < 0 || reason >= (int)(sizeof(g_fails) / sizeof(g_fails[0])))
		return "other";
	return g_fails[reason];
}

int nmp_fail_num(const char *name)
{
	for (int i = 0; i < (int)(sizeof(g_fails) / sizeof(g_fails[0])); i++)
		if (name && !strcmp(name, g_fails[i]))
			return i;
	return -1;
}
