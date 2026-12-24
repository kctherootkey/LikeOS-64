/*
 * json.c - a strict JSON reader (RFC 8259)
 *
 * For signed but foreign data: no extensions, no duplicate names, whole
 * numbers only, at most 32 levels.  The whole tree lives in one chain of
 * blocks that is freed at once.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_internal.h"

#define MAX_DEPTH 32
#define BLOCK 16384

struct block {
	struct block *next;
	size_t used, cap;
	_Alignas(16) char data[];
};

struct parser {
	lp_ctx *lp;
	const char *start, *p, *end;
	struct block *mem;
	int depth;
	int status;
};

static void *take(struct parser *ps, size_t n)
{
	struct block *b = ps->mem;
	void *r;

	n = (n + 15) & ~(size_t)15;
	if (!b || b->cap - b->used < n) {
		size_t cap = n > BLOCK ? n : BLOCK;

		b = malloc(sizeof(*b) + cap);
		if (!b) {
			ps->status = lp_nomem(ps->lp);
			return NULL;
		}
		b->cap = cap;
		b->used = 0;
		b->next = ps->mem;
		ps->mem = b;
	}
	r = b->data + b->used;
	b->used += n;
	return r;
}

static int bad(struct parser *ps, const char *what)
{
	size_t line = 1;

	if (ps->status)
		return -1;
	for (const char *s = ps->start; s < ps->p; s++)
		line += *s == '\n';
	ps->status = lp_fail(ps->lp, LP_EFORMAT, "line %zu: %s", line, what);
	return -1;
}

static void space(struct parser *ps)
{
	while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t' ||
				   *ps->p == '\n' || *ps->p == '\r'))
		ps->p++;
}

static int hex4(struct parser *ps, unsigned *out)
{
	unsigned v = 0;

	if (ps->end - ps->p < 4)
		return bad(ps, "unfinished escape");
	for (int i = 0; i < 4; i++) {
		char c = *ps->p++;

		if (c >= '0' && c <= '9')
			v = v * 16 + (unsigned)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v = v * 16 + (unsigned)(c - 'a') + 10;
		else if (c >= 'A' && c <= 'F')
			v = v * 16 + (unsigned)(c - 'A') + 10;
		else
			return bad(ps, "wrong escape");
	}
	*out = v;
	return 0;
}

static size_t put_utf8(char *d, unsigned c)
{
	if (c < 0x80) {
		d[0] = (char)c;
		return 1;
	}
	if (c < 0x800) {
		d[0] = (char)(0xc0 | c >> 6);
		d[1] = (char)(0x80 | (c & 0x3f));
		return 2;
	}
	if (c < 0x10000) {
		d[0] = (char)(0xe0 | c >> 12);
		d[1] = (char)(0x80 | (c >> 6 & 0x3f));
		d[2] = (char)(0x80 | (c & 0x3f));
		return 3;
	}
	d[0] = (char)(0xf0 | c >> 18);
	d[1] = (char)(0x80 | (c >> 12 & 0x3f));
	d[2] = (char)(0x80 | (c >> 6 & 0x3f));
	d[3] = (char)(0x80 | (c & 0x3f));
	return 4;
}

static const char *string(struct parser *ps)
{
	const char *s, *e;
	char *out, *d;

	if (ps->p >= ps->end || *ps->p != '"') {
		bad(ps, "a string expected");
		return NULL;
	}
	s = ++ps->p;
	for (e = s; e < ps->end && *e != '"'; e++)
		if (*e == '\\')
			e++;
	if (e >= ps->end) {
		bad(ps, "unfinished string");
		return NULL;
	}
	/* No escape is shorter than what it stands for. */
	out = d = take(ps, (size_t)(e - s) + 1);
	if (!out)
		return NULL;
	while (*ps->p != '"') {
		unsigned c = (unsigned char)*ps->p++, lo;

		if (c < 0x20) {
			bad(ps, "a control byte in a string");
			return NULL;
		}
		if (c != '\\') {
			*d++ = (char)c;
			continue;
		}
		switch (*ps->p++) {
		case '"':
			*d++ = '"';
			break;
		case '\\':
			*d++ = '\\';
			break;
		case '/':
			*d++ = '/';
			break;
		case 'b':
			*d++ = '\b';
			break;
		case 'f':
			*d++ = '\f';
			break;
		case 'n':
			*d++ = '\n';
			break;
		case 'r':
			*d++ = '\r';
			break;
		case 't':
			*d++ = '\t';
			break;
		case 'u':
			if (hex4(ps, &c))
				return NULL;
			if (c >= 0xd800 && c < 0xdc00) {
				if (ps->end - ps->p < 2 || ps->p[0] != '\\' ||
				    ps->p[1] != 'u') {
					bad(ps, "half a character");
					return NULL;
				}
				ps->p += 2;
				if (hex4(ps, &lo))
					return NULL;
				if (lo < 0xdc00 || lo > 0xdfff) {
					bad(ps, "half a character");
					return NULL;
				}
				c = 0x10000 + ((c - 0xd800) << 10) +
				    (lo - 0xdc00);
			} else if (c >= 0xdc00 && c <= 0xdfff) {
				bad(ps, "half a character");
				return NULL;
			}
			if (!c) {	/* no place for it in a C string */
				bad(ps, "a NUL in a string");
				return NULL;
			}
			d += put_utf8(d, c);
			break;
		default:
			bad(ps, "wrong escape");
			return NULL;
		}
	}
	ps->p++;
	*d = '\0';
	return out;
}

static int number(struct parser *ps, int64_t *out)
{
	int neg = *ps->p == '-';
	uint64_t v = 0;
	const char *s;

	ps->p += neg;
	s = ps->p;
	while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
		unsigned d = (unsigned)(*ps->p++ - '0');

		if (v > ((uint64_t)INT64_MAX - d) / 10)
			return bad(ps, "number too large");
		v = v * 10 + d;
	}
	if (ps->p == s || (*s == '0' && ps->p - s > 1))
		return bad(ps, "not a number");
	if (ps->p < ps->end &&
	    (*ps->p == '.' || *ps->p == 'e' || *ps->p == 'E'))
		return bad(ps, "only whole numbers are allowed");
	*out = neg ? -(int64_t)v : (int64_t)v;
	return 0;
}

static int cmp_key(const void *a, const void *b)
{
	return strcmp((*(struct lp_json *const *)a)->key,
		      (*(struct lp_json *const *)b)->key);
}

static int check_keys(struct parser *ps, const struct lp_json *o)
{
	struct lp_json **v;
	size_t n = 0;
	int dup = 0;

	if (o->count < 2)
		return 0;
	v = malloc(o->count * sizeof(*v));
	if (!v) {
		ps->status = lp_nomem(ps->lp);
		return -1;
	}
	for (struct lp_json *c = o->child; c; c = c->next)
		v[n++] = c;
	qsort(v, n, sizeof(*v), cmp_key);
	for (size_t i = 1; i < n && !dup; i++)
		dup = strcmp(v[i - 1]->key, v[i]->key) == 0;
	free(v);
	return dup ? bad(ps, "a name appears twice") : 0;
}

static struct lp_json *value(struct parser *ps);

static int members(struct parser *ps, struct lp_json *o, char close)
{
	struct lp_json **tail = &o->child;

	ps->p++;
	if (++ps->depth > MAX_DEPTH)
		return bad(ps, "nested too deeply");
	space(ps);
	if (ps->p < ps->end && *ps->p == close) {
		ps->p++;
		ps->depth--;
		return 0;
	}
	for (;;) {
		const char *key = NULL;
		struct lp_json *c;

		if (close == '}') {
			space(ps);
			key = string(ps);
			if (!key)
				return -1;
			space(ps);
			if (ps->p >= ps->end || *ps->p != ':')
				return bad(ps, "':' expected");
			ps->p++;
		}
		c = value(ps);
		if (!c)
			return -1;
		c->key = key;
		*tail = c;
		tail = &c->next;
		o->count++;
		space(ps);
		if (ps->p < ps->end && *ps->p == ',') {
			ps->p++;
			continue;
		}
		if (ps->p < ps->end && *ps->p == close)
			break;
		return bad(ps, close == '}' ? "',' or '}' expected" :
					      "',' or ']' expected");
	}
	ps->p++;
	ps->depth--;
	return close == '}' ? check_keys(ps, o) : 0;
}

static int word(struct parser *ps, const char *w)
{
	size_t n = strlen(w);

	if ((size_t)(ps->end - ps->p) < n || memcmp(ps->p, w, n))
		return bad(ps, "a value expected");
	ps->p += n;
	return 0;
}

static struct lp_json *value(struct parser *ps)
{
	struct lp_json *v;
	int r;

	space(ps);
	if (ps->p >= ps->end) {
		bad(ps, "unexpected end");
		return NULL;
	}
	v = take(ps, sizeof(*v));
	if (!v)
		return NULL;
	memset(v, 0, sizeof(*v));
	switch (*ps->p) {
	case '{':
		v->type = LP_JSON_OBJECT;
		r = members(ps, v, '}');
		break;
	case '[':
		v->type = LP_JSON_ARRAY;
		r = members(ps, v, ']');
		break;
	case '"':
		v->type = LP_JSON_STRING;
		v->str = string(ps);
		r = v->str ? 0 : -1;
		break;
	case 't':
		v->type = LP_JSON_BOOL;
		v->num = 1;
		r = word(ps, "true");
		break;
	case 'f':
		v->type = LP_JSON_BOOL;
		r = word(ps, "false");
		break;
	case 'n':
		v->type = LP_JSON_NULL;
		r = word(ps, "null");
		break;
	default:
		v->type = LP_JSON_INT;
		r = *ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9') ?
			    number(ps, &v->num) :
			    bad(ps, "a value expected");
	}
	return r ? NULL : v;
}

int lp_json_parse(lp_ctx *lp, const char *text, size_t n,
		  struct lp_json_doc *doc)
{
	struct parser ps = { .lp = lp, .start = text, .p = text,
			     .end = text + n };

	doc->root = NULL;
	doc->mem = NULL;
	if (!lp_utf8_ok(text, n))
		return lp_fail(lp, LP_EFORMAT, "not UTF-8 text");
	doc->root = value(&ps);
	if (doc->root) {
		space(&ps);
		if (ps.p != ps.end) {
			bad(&ps, "something follows the end");
			doc->root = NULL;
		}
	}
	doc->mem = ps.mem;
	if (!doc->root)
		lp_json_free(doc);
	return ps.status;
}

void lp_json_free(struct lp_json_doc *doc)
{
	struct block *b = doc->mem;

	while (b) {
		struct block *next = b->next;

		free(b);
		b = next;
	}
	doc->mem = NULL;
	doc->root = NULL;
}

const struct lp_json *lp_json_get(const struct lp_json *obj, const char *key)
{
	if (obj && obj->type == LP_JSON_OBJECT)
		for (const struct lp_json *c = obj->child; c; c = c->next)
			if (!strcmp(c->key, key))
				return c;
	return NULL;
}
