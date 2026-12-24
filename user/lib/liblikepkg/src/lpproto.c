/*
 * lpproto.c - the package service's protocol: values, tokens, lines
 *
 * Pure functions without any state, compiled into the service, its client
 * library and the engine (whose journal uses the same encoding).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "likepkg/proto.h"

static const char g_hex[] = "0123456789ABCDEF";

static int needs_escape(unsigned char c)
{
	return c < 0x21 || c > 0x7e || c == '%' || c == '=';
}

size_t lpp_encode(char *dst, size_t cap, const char *src, size_t n)
{
	size_t need = 0, out = 0;

	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)src[i];
		size_t w = needs_escape(c) ? 3 : 1;

		/* Once something did not fit nothing more is written, so
		 * that a short value never follows a hole. */
		if (dst && out == need && out + w < cap) {
			if (w == 3) {
				dst[out] = '%';
				dst[out + 1] = g_hex[c >> 4];
				dst[out + 2] = g_hex[c & 15];
			} else {
				dst[out] = (char)c;
			}
			out += w;
		}
		need += w;
	}
	if (dst && cap)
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

long lpp_decode(char *dst, size_t cap, const char *src)
{
	size_t out = 0;

	if (!cap)
		return -1;
	for (size_t i = 0; src[i]; i++) {
		unsigned char c = (unsigned char)src[i];

		if (c == '%') {
			int h = hexval(src[i + 1]);
			int l = h < 0 ? -1 : hexval(src[i + 2]);

			if (l < 0 || h * 16 + l == 0)
				return -1;
			c = (unsigned char)(h * 16 + l);
			i += 2;
		} else if (needs_escape(c)) {
			return -1;
		}
		if (out + 1 >= cap)
			return -1;
		dst[out++] = (char)c;
	}
	dst[out] = '\0';
	return (long)out;
}

int lpp_split(char *line, char **tok, int max)
{
	char *p = line;
	int n = 0;

	if (!*p)
		return 0;
	for (;;) {
		char *start = p;

		while (*p && *p != ' ') {
			if ((unsigned char)*p < 0x20 || *p == 0x7f)
				return -1;
			p++;
		}
		if (p == start || n >= max)
			return -1;	/* empty token or too many */
		tok[n++] = start;
		if (!*p)
			return n;
		*p++ = '\0';
		if (!*p)
			return -1;	/* a space at the end */
	}
}

const char *lpp_find(char *const *tok, int n, int first, const char *key,
		     int *dup)
{
	size_t kl = strlen(key);
	const char *found = NULL;

	for (int i = first; i < n; i++) {
		if (strncmp(tok[i], key, kl) || tok[i][kl] != '=')
			continue;
		if (!found)
			found = tok[i] + kl + 1;
		else if (dup)
			*dup = 1;
	}
	return found;
}

int lpp_parse_u64(const char *s, uint64_t max, uint64_t *out)
{
	uint64_t v = 0;

	if (!*s)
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

int lpp_parse_i64(const char *s, int64_t *out)
{
	int neg = *s == '-';
	uint64_t v;

	if (lpp_parse_u64(s + neg, (uint64_t)INT64_MAX + (neg ? 1 : 0), &v))
		return -1;
	*out = neg ? (int64_t)((uint64_t)0 - v) : (int64_t)v;
	return 0;
}

/* --- building a line ------------------------------------------------------- */

static void line_put(struct lpp_line *l, const char *s, size_t n)
{
	if (l->overflow)
		return;
	/* one byte stays free for the '\n' */
	if (n + 1 > LPP_LINE_MAX - l->len) {
		l->overflow = 1;
		return;
	}
	memcpy(l->buf + l->len, s, n);
	l->len += n;
}

static void line_value(struct lpp_line *l, const char *value)
{
	size_t room, need;

	if (l->overflow)
		return;
	/* lpp_encode() ends with a NUL where the '\n' will be */
	room = LPP_LINE_MAX - l->len;
	need = lpp_encode(l->buf + l->len, room, value, strlen(value));
	if (need >= room)
		l->overflow = 1;
	else
		l->len += need;
}

void lpp_begin(struct lpp_line *l, char *buf, const char *word)
{
	l->buf = buf;
	l->len = 0;
	l->overflow = 0;
	line_put(l, word, strlen(word));
}

void lpp_word(struct lpp_line *l, const char *word)
{
	line_put(l, " ", 1);
	line_put(l, word, strlen(word));
}

void lpp_enc(struct lpp_line *l, const char *value)
{
	line_put(l, " ", 1);
	line_value(l, value);
}

void lpp_kv(struct lpp_line *l, const char *key, const char *value)
{
	lpp_word(l, key);
	line_put(l, "=", 1);
	line_value(l, value);
}

static char *fmt_u64(char *end, uint64_t v)
{
	*--end = '\0';
	do {
		*--end = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	return end;
}

void lpp_kv_u64(struct lpp_line *l, const char *key, uint64_t v)
{
	char num[24];

	lpp_kv(l, key, fmt_u64(num + sizeof(num), v));
}

void lpp_kv_i64(struct lpp_line *l, const char *key, int64_t v)
{
	char num[26], *s;

	if (v < 0) {
		s = fmt_u64(num + sizeof(num), (uint64_t)0 - (uint64_t)v);
		*--s = '-';
	} else {
		s = fmt_u64(num + sizeof(num), (uint64_t)v);
	}
	lpp_kv(l, key, s);
}

long lpp_end(struct lpp_line *l)
{
	if (l->overflow || l->len + 1 > LPP_LINE_MAX)
		return -1;
	l->buf[l->len++] = '\n';
	return (long)l->len;
}
