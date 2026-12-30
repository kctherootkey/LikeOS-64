/*
 * strtol.c - strtol() and its family: an integer from text.
 *
 * One parser for all of them.  It returns the digits' value and whether they
 * were more than fit; each function then applies its own range.  A number
 * outside of it sets ERANGE and becomes the nearest end of the range.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>

struct number {
	unsigned long long value;
	int negative;
	int overflow;
};

static int digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'Z')
		return c - 'A' + 10;
	return INT_MAX;
}

static struct number parse(const char *text, char **end, int base)
{
	struct number n = { 0, 0, 0 };
	const char *s = text;
	const char *digits;

	/* Where there is no number, *end is the start of the text. */
	if (end)
		*end = (char *)text;
	if (base < 0 || base == 1 || base > 36) {
		errno = EINVAL;
		return n;
	}

	while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
		s++;
	if (*s == '+' || *s == '-')
		n.negative = *s++ == '-';

	/* "0x" is a prefix only with a digit behind it; "0xg" is a zero. */
	if ((base == 0 || base == 16) && s[0] == '0' &&
	    (s[1] == 'x' || s[1] == 'X') && digit(s[2]) < 16) {
		s += 2;
		base = 16;
	} else if (base == 0) {
		base = *s == '0' ? 8 : 10;
	}

	for (digits = s; digit(*s) < base; s++) {
		if (__builtin_mul_overflow(n.value, (unsigned)base, &n.value) ||
		    __builtin_add_overflow(n.value, (unsigned)digit(*s),
					   &n.value))
			n.overflow = 1;
	}
	if (end && s != digits)
		*end = (char *)s;
	return n;
}

static long long to_signed(struct number n)
{
	unsigned long long limit = (unsigned long long)LLONG_MAX +
				   (unsigned)n.negative;

	if (n.overflow || n.value > limit) {
		errno = ERANGE;
		return n.negative ? LLONG_MIN : LLONG_MAX;
	}
	return (long long)(n.negative ? 0 - n.value : n.value);
}

/* A minus sign is allowed: the value is negated in the unsigned type. */
static unsigned long long to_unsigned(struct number n)
{
	if (n.overflow) {
		errno = ERANGE;
		return ULLONG_MAX;
	}
	return n.negative ? 0 - n.value : n.value;
}

_Static_assert(sizeof(long) == sizeof(long long) &&
	       sizeof(intmax_t) == sizeof(long long),
	       "the types differ in range");

long strtol(const char *nptr, char **endptr, int base)
{
	return to_signed(parse(nptr, endptr, base));
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
	return to_unsigned(parse(nptr, endptr, base));
}

long long strtoll(const char *nptr, char **endptr, int base)
{
	return to_signed(parse(nptr, endptr, base));
}

unsigned long long strtoull(const char *nptr, char **endptr, int base)
{
	return to_unsigned(parse(nptr, endptr, base));
}

intmax_t strtoimax(const char *nptr, char **endptr, int base)
{
	return to_signed(parse(nptr, endptr, base));
}

uintmax_t strtoumax(const char *nptr, char **endptr, int base)
{
	return to_unsigned(parse(nptr, endptr, base));
}
