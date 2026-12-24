/*
 * version.c - package ids, versions and constraints
 *
 * A version is upstream[-revision].  Upstream parts are compared run by run:
 * digits as numbers of any length, other bytes as text with '~' before
 * everything including the end and letters before other bytes.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdlib.h>
#include <string.h>

#include "lp_internal.h"

static int is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static int is_alpha(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int lp_id_valid(const char *id)
{
	size_t n = id ? strlen(id) : 0;
	int dot = 0;

	if (!n || n > 100 || id[0] == '.' || id[0] == '-' ||
	    id[n - 1] == '.' || id[n - 1] == '-')
		return 0;
	for (size_t i = 0; i < n; i++) {
		char c = id[i];

		if (c == '.') {
			if (id[i + 1] == '.')
				return 0;
			dot = 1;
		} else if (!is_digit(c) && !(c >= 'a' && c <= 'z') &&
			   c != '-') {
			return 0;
		}
	}
	return dot;
}

static int version_ok(const char *v, size_t n)
{
	size_t i = 0;

	if (!n || n > 64 || !is_digit(v[0]))
		return 0;
	while (i < n && v[i] != '-') {
		if (!is_digit(v[i]) && !is_alpha(v[i]) && v[i] != '.' &&
		    v[i] != '+' && v[i] != '~')
			return 0;
		i++;
	}
	if (i == n)
		return 1;
	if (++i == n)
		return 0;
	for (; i < n; i++)
		if (!is_digit(v[i]))
			return 0;
	return 1;
}

int lp_version_valid(const char *v)
{
	return v && version_ok(v, strlen(v));
}

/* Where a byte stands in a run of text: '~' before the end, the end (and
 * the digit that ends the run) before letters, letters before the rest. */
static int order(const char *s, const char *end)
{
	if (s == end || is_digit(*s))
		return 0;
	if (*s == '~')
		return -1;
	if (is_alpha(*s))
		return (unsigned char)*s;
	return (unsigned char)*s + 256;
}

static int cmp_upstream(const char *a, const char *ae, const char *b,
			const char *be)
{
	while (a < ae || b < be) {
		int first = 0;

		while ((a < ae && !is_digit(*a)) || (b < be && !is_digit(*b))) {
			int d = order(a, ae) - order(b, be);

			if (d)
				return d;
			if (a < ae)
				a++;
			if (b < be)
				b++;
		}
		while (a < ae && *a == '0')
			a++;
		while (b < be && *b == '0')
			b++;
		while (a < ae && b < be && is_digit(*a) && is_digit(*b)) {
			if (!first)
				first = *a - *b;
			a++;
			b++;
		}
		if (a < ae && is_digit(*a))
			return 1;
		if (b < be && is_digit(*b))
			return -1;
		if (first)
			return first;
	}
	return 0;
}

static const char *upstream_end(const char *v)
{
	return v + strcspn(v, "-");
}

int lp_version_cmp(const char *a, const char *b)
{
	const char *ae = upstream_end(a), *be = upstream_end(b);
	int d = cmp_upstream(a, ae, b, be);

	if (d)
		return d;
	if (*ae)
		ae++;
	if (*be)
		be++;
	return cmp_upstream(ae, ae + strlen(ae), be, be + strlen(be));
}

enum cmp_op { OP_GE, OP_GT, OP_LE, OP_LT, OP_EQ };

struct part {
	enum cmp_op op;
	char version[65];
};

/* Take a constraint apart; the number of comparisons (0: any version), or
 * -1. */
static int parse(const char *c, struct part part[2])
{
	int n = 0, lower = 0, upper = 0;

	if (!*c)
		return 0;
	for (;;) {
		struct part *p;
		size_t len;

		if (n == 2)
			return -1;
		p = &part[n++];
		if (c[0] == '>' || c[0] == '<') {
			int eq = c[1] == '=';

			p->op = c[0] == '>' ? (eq ? OP_GE : OP_GT) :
					      (eq ? OP_LE : OP_LT);
			c += 1 + eq;
		} else if (c[0] == '=') {
			p->op = OP_EQ;
			c++;
		} else {
			return -1;
		}
		len = strcspn(c, " ");
		if (!version_ok(c, len))
			return -1;
		memcpy(p->version, c, len);
		p->version[len] = '\0';
		lower += p->op == OP_GE || p->op == OP_GT || p->op == OP_EQ;
		upper += p->op == OP_LE || p->op == OP_LT || p->op == OP_EQ;
		if (lower > 1 || upper > 1)
			return -1;
		c += len;
		if (!*c)
			return n;
		c++;		/* the one space */
	}
}

int lp_constraint_valid(const char *c)
{
	struct part p[2];

	return c && parse(c, p) >= 0;
}

int lp_constraint_match(const char *c, const char *version)
{
	struct part p[2];
	int n = parse(c, p);

	if (n < 0)
		return 0;
	for (int i = 0; i < n; i++) {
		const char *v = p[i].version;
		int d, ok = 0;

		/* Without a revision "=" and "<=" mean every revision. */
		if ((p[i].op == OP_EQ || p[i].op == OP_LE) && !strchr(v, '-'))
			d = cmp_upstream(version, upstream_end(version), v,
					 v + strlen(v));
		else
			d = lp_version_cmp(version, v);
		switch (p[i].op) {
		case OP_GE:
			ok = d >= 0;
			break;
		case OP_GT:
			ok = d > 0;
			break;
		case OP_LE:
			ok = d <= 0;
			break;
		case OP_LT:
			ok = d < 0;
			break;
		case OP_EQ:
			ok = d == 0;
			break;
		}
		if (!ok)
			return 0;
	}
	return 1;
}

int lp_constraint_split(const char *c, char **min, char **max)
{
	struct part p[2];
	int n = parse(c, p);
	size_t first = strcspn(c, " ");

	*min = *max = NULL;
	if (n < 0)
		return -1;
	*min = strdup("");
	*max = strdup("");
	for (int i = 0; i < n && *min && *max; i++) {
		char *s = i ? strdup(c + first + 1) : strndup(c, first);

		if (p[i].op != OP_LE && p[i].op != OP_LT) {
			free(*min);
			*min = s;
		}
		if (p[i].op == OP_EQ)
			s = s ? strdup(s) : NULL;
		if (p[i].op == OP_LE || p[i].op == OP_LT || p[i].op == OP_EQ) {
			free(*max);
			*max = s;
		}
	}
	if (!*min || !*max) {
		free(*min);
		free(*max);
		*min = *max = NULL;
		return -1;
	}
	return 0;
}

char *lp_constraint_join(const char *min, const char *max)
{
	if (!*max || !strcmp(min, max))
		return strdup(min);
	if (!*min)
		return strdup(max);
	return lp_fmt("%s %s", min, max);
}
