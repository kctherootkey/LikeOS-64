/*
 * lockproto.c - the greeter protocol's messages (see lockproto.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "lockproto.h"

#include <stdlib.h>
#include <string.h>

void lp_wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;

	while (n--)
		*v++ = 0;
}

void lp_free_secret(char *s)
{
	if (s) {
		lp_wipe(s, strlen(s));
		free(s);
	}
}

static void out_reserve(struct lp_out *o, size_t more)
{
	uint8_t *n;
	size_t cap;

	if (o->failed)
		return;
	if (o->len + more <= o->cap)
		return;
	if (more > LP_MAX_BODY || o->len > LP_MAX_BODY) {
		o->failed = 1;
		return;
	}
	cap = o->cap ? o->cap : 64;
	while (cap < o->len + more)
		cap *= 2;
	/* Not realloc: the old bytes are wiped before they are let go. */
	n = malloc(cap);
	if (!n) {
		o->failed = 1;
		return;
	}
	if (o->len)
		memcpy(n, o->data, o->len);
	if (o->data) {
		lp_wipe(o->data, o->cap);
		free(o->data);
	}
	o->data = n;
	o->cap = cap;
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void lp_out_begin(struct lp_out *o, uint32_t id)
{
	o->data = NULL;
	o->len = o->cap = 0;
	o->failed = 0;
	out_reserve(o, LP_HEADER_SIZE);
	if (o->failed)
		return;
	put_be32(o->data, id);
	put_be32(o->data + 4, 0);
	o->len = LP_HEADER_SIZE;
}

void lp_out_u32(struct lp_out *o, uint32_t v)
{
	out_reserve(o, 4);
	if (o->failed)
		return;
	put_be32(o->data + o->len, v);
	o->len += 4;
}

void lp_out_str(struct lp_out *o, const char *s)
{
	size_t n = s ? strlen(s) : 0;

	if (n > LP_MAX_BODY) {
		o->failed = 1;
		return;
	}
	lp_out_u32(o, (uint32_t)n);
	out_reserve(o, n);
	if (o->failed || !n)
		return;
	memcpy(o->data + o->len, s, n);
	o->len += n;
}

int lp_out_end(struct lp_out *o)
{
	if (o->failed || o->len < LP_HEADER_SIZE)
		return -1;
	put_be32(o->data + 4, (uint32_t)(o->len - LP_HEADER_SIZE));
	return 0;
}

void lp_out_free(struct lp_out *o)
{
	if (o->data) {
		lp_wipe(o->data, o->cap);
		free(o->data);
	}
	o->data = NULL;
	o->len = o->cap = 0;
}

void lp_in_init(struct lp_in *in, const uint8_t *body, size_t len)
{
	in->p = body;
	in->len = len;
	in->off = 0;
	in->bad = 0;
}

int lp_in_more(const struct lp_in *in)
{
	return !in->bad && in->off < in->len;
}

uint32_t lp_in_u32(struct lp_in *in)
{
	uint32_t v;

	if (in->bad || in->len - in->off < 4) {
		in->bad = 1;
		return 0;
	}
	v = get_be32(in->p + in->off);
	in->off += 4;
	return v;
}

char *lp_in_str(struct lp_in *in)
{
	uint32_t n = lp_in_u32(in);
	char *s;

	if (in->bad)
		return NULL;
	if (n > in->len - in->off) {
		in->bad = 1;
		return NULL;
	}
	s = malloc((size_t)n + 1);
	if (!s)
		return NULL;
	if (n)
		memcpy(s, in->p + in->off, n);
	s[n] = '\0';
	in->off += n;
	return s;
}

int lp_parse_header(const uint8_t hdr[LP_HEADER_SIZE], uint32_t *id,
		    uint32_t *body_len)
{
	*id = get_be32(hdr);
	*body_len = get_be32(hdr + 4);
	return *body_len > LP_MAX_BODY ? -1 : 0;
}
