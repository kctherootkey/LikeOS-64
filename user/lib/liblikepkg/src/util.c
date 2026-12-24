/*
 * util.c - error texts, growing buffers, digests, small checks
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/evp.h>

#include "lp_internal.h"

const char *lp_errmsg(const lp_ctx *lp)
{
	return lp ? lp->err : "not enough memory";
}

int lp_fail(lp_ctx *lp, int status, const char *fmt, ...)
{
	char text[sizeof(lp->err)];
	va_list ap;

	/* Formatted aside: an argument may be the old text. */
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	memcpy(lp->err, text, sizeof(text));
	return status;
}

int lp_fail_sys(lp_ctx *lp, const char *fmt, ...)
{
	int e = errno, status = LP_EIO;
	char what[sizeof(lp->err) - 128];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(what, sizeof(what), fmt, ap);
	va_end(ap);
	switch (e) {
	case ENOMEM:
		status = LP_ENOMEM;
		break;
	case ENOSPC:
#ifdef EDQUOT
	case EDQUOT:
#endif
		status = LP_ESPACE;
		break;
	case EACCES:
	case EPERM:
		status = LP_EPERM;
		break;
	}
	snprintf(lp->err, sizeof(lp->err), "%s: %s", what, strerror(e));
	return status;
}

int lp_nomem(lp_ctx *lp)
{
	return lp_fail(lp, LP_ENOMEM, "not enough memory");
}

void lp_warn(lp_ctx *lp, const char *fmt, ...)
{
	char text[1024];
	va_list ap;

	if (!lp->warn)
		return;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	lp->warn(lp->data, text);
}

/* --- buffers --------------------------------------------------------------- */

void lp_buf_add(struct lp_buf *b, const void *data, size_t n)
{
	if (b->failed)
		return;
	if (b->cap - b->len < n + 1) {
		size_t cap = b->cap ? b->cap : 256;
		char *p;

		while (cap - b->len < n + 1) {
			if (cap > SIZE_MAX / 2) {
				b->failed = 1;
				return;
			}
			cap *= 2;
		}
		p = realloc(b->p, cap);
		if (!p) {
			b->failed = 1;
			return;
		}
		b->p = p;
		b->cap = cap;
	}
	if (n)
		memcpy(b->p + b->len, data, n);
	b->len += n;
	b->p[b->len] = '\0';
}

void lp_buf_str(struct lp_buf *b, const char *s)
{
	lp_buf_add(b, s, strlen(s));
}

void lp_buf_fmt(struct lp_buf *b, const char *fmt, ...)
{
	char *s = NULL;
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vasprintf(&s, fmt, ap);
	va_end(ap);
	if (n < 0) {
		b->failed = 1;
		return;
	}
	lp_buf_add(b, s, (size_t)n);
	free(s);
}

void lp_buf_free(struct lp_buf *b)
{
	free(b->p);
	memset(b, 0, sizeof(*b));
}

char *lp_fmt(const char *fmt, ...)
{
	char *s = NULL;
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vasprintf(&s, fmt, ap);
	va_end(ap);
	return n < 0 ? NULL : s;
}

int lp_grow_(void **v, size_t *cap, size_t n, size_t size)
{
	size_t want;
	void *p;

	if (n < *cap)
		return 0;
	want = *cap ? *cap * 2 : 16;
	if (want > SIZE_MAX / 2 / size)
		return -1;
	p = realloc(*v, want * size);
	if (!p)
		return -1;
	*v = p;
	*cap = want;
	return 0;
}

int lp_strings_has(const struct lp_strings *s, const char *text)
{
	for (size_t i = 0; i < s->n; i++)
		if (strcmp(s->v[i], text) == 0)
			return 1;
	return 0;
}

int lp_cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

void lp_strings_sort(struct lp_strings *s)
{
	if (s->n > 1)
		qsort(s->v, s->n, sizeof(*s->v), lp_cmp_str);
}

/* --- checks ------------------------------------------------------------------ */

int lp_path_in(const char *path, const char *dir)
{
	size_t n = strlen(dir);

	return strncmp(path, dir, n) == 0 && (path[n] == '/' || !path[n]);
}

int64_t lp_now(const lp_ctx *lp)
{
	const char *s = lp->live ? NULL : getenv("SOURCE_DATE_EPOCH");

	if (s && *s) {
		char *end;
		long long v;

		errno = 0;
		v = strtoll(s, &end, 10);
		if (!errno && !*end && v >= 0)
			return v;
	}
	return (int64_t)time(NULL);
}

int lp_utf8_ok(const char *s, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;

	for (size_t i = 0; i < n;) {
		unsigned c = p[i], cp;
		size_t more;

		if (c < 0x80) {
			i++;
			continue;
		}
		if (c >= 0xc2 && c <= 0xdf) {
			more = 1;
			cp = c & 0x1f;
		} else if (c >= 0xe0 && c <= 0xef) {
			more = 2;
			cp = c & 0x0f;
		} else if (c >= 0xf0 && c <= 0xf4) {
			more = 3;
			cp = c & 0x07;
		} else {
			return 0;
		}
		if (n - i <= more)
			return 0;
		for (size_t k = 1; k <= more; k++) {
			if ((p[i + k] & 0xc0) != 0x80)
				return 0;
			cp = cp << 6 | (p[i + k] & 0x3f);
		}
		if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
		    cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
			return 0;
		i += more + 1;
	}
	return 1;
}

int lp_component_ok(const char *s)
{
	size_t n = strlen(s);

	if (!n || n > 255 || !strcmp(s, ".") || !strcmp(s, ".."))
		return 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c < 0x20 || c == 0x7f || c == '/' || c == '\\')
			return 0;
	}
	return lp_utf8_ok(s, n);
}

/* --- digests ------------------------------------------------------------------ */

int lp_sha_begin(struct lp_sha *h)
{
	EVP_MD_CTX *c = EVP_MD_CTX_new();

	h->ctx = c;
	if (!c)
		return -1;
	if (EVP_DigestInit_ex(c, EVP_sha256(), NULL) != 1) {
		lp_sha_drop(h);
		return -1;
	}
	return 0;
}

int lp_sha_add(struct lp_sha *h, const void *data, size_t n)
{
	return EVP_DigestUpdate(h->ctx, data, n) == 1 ? 0 : -1;
}

int lp_sha_end(struct lp_sha *h, unsigned char out[LP_SHA_LEN])
{
	unsigned len = 0;
	int ok = EVP_DigestFinal_ex(h->ctx, out, &len) == 1 &&
		 len == LP_SHA_LEN;

	lp_sha_drop(h);
	return ok ? 0 : -1;
}

void lp_sha_drop(struct lp_sha *h)
{
	EVP_MD_CTX_free(h->ctx);
	h->ctx = NULL;
}

int lp_sha_mem(const void *data, size_t n, unsigned char out[LP_SHA_LEN])
{
	struct lp_sha h;

	if (lp_sha_begin(&h))
		return -1;
	if (lp_sha_add(&h, data, n)) {
		lp_sha_drop(&h);
		return -1;
	}
	return lp_sha_end(&h, out);
}

void lp_hex(char *dst, const unsigned char *src, size_t n)
{
	static const char digits[] = "0123456789abcdef";

	for (size_t i = 0; i < n; i++) {
		dst[2 * i] = digits[src[i] >> 4];
		dst[2 * i + 1] = digits[src[i] & 15];
	}
	dst[2 * n] = '\0';
}

int lp_unhex(unsigned char *dst, const char *src, size_t n)
{
	for (size_t i = 0; i < 2 * n; i++) {
		char c = src[i];
		int v;

		if (c >= '0' && c <= '9')
			v = c - '0';
		else if (c >= 'a' && c <= 'f')
			v = c - 'a' + 10;
		else
			return -1;
		if (i & 1)
			dst[i / 2] = (unsigned char)(dst[i / 2] | v);
		else
			dst[i / 2] = (unsigned char)(v << 4);
	}
	return 0;
}
