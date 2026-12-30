/*
 * wcsto.c - numbers from wide text: wcstol(), wcstod() and their families.
 *
 * The number is copied to bytes and given to the function of the same name for
 * narrow text.  Every character a number can contain is ASCII, so the copy is
 * exact, and there is one parser rather than two that can disagree about, say,
 * hexadecimal fractions.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>

struct copy {
	const wchar_t *from;	/* the wide text behind the white space */
	char *text;
	char small[128];
};

/* Can c stand in a number?  Letters are digits in bases up to 36; "nan(_1)"
 * has the rest. */
static int in_number(wchar_t c)
{
	return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
	       (c >= L'A' && c <= L'Z') || c == L'+' || c == L'-' ||
	       c == L'.' || c == L'(' || c == L')' || c == L'_';
}

/* Copies what may be the number at s.  A long one goes to the heap. */
static int copy_number(struct copy *copy, const wchar_t *s)
{
	size_t n = 0;

	while (iswspace((wint_t)*s))
		s++;
	while (in_number(s[n]))
		n++;
	copy->from = s;
	copy->text = copy->small;
	if (n >= sizeof(copy->small)) {
		copy->text = malloc(n + 1);
		if (!copy->text)
			return -1;
	}
	for (size_t i = 0; i < n; i++)
		copy->text[i] = (char)s[i];
	copy->text[n] = '\0';
	return 0;
}

/* Without a number, *end is the start of the text, white space included. */
static void finish(struct copy *copy, const wchar_t *s, wchar_t **end,
		   const char *stop)
{
	if (end)
		*end = (wchar_t *)(stop == copy->text ?
				   s : copy->from + (stop - copy->text));
	if (copy->text != copy->small) {
		int saved = errno;

		free(copy->text);
		errno = saved;
	}
}

#define CONVERT(type, call)                                     \
	do {                                                    \
		struct copy copy;                               \
		char *stop;                                     \
		type value;                                     \
								\
		if (copy_number(&copy, s) != 0) {               \
			if (end)                                \
				*end = (wchar_t *)s;            \
			return 0;                               \
		}                                               \
		value = call;                                   \
		finish(&copy, s, end, stop);                    \
		return value;                                   \
	} while (0)

long wcstol(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(long, strtol(copy.text, &stop, base));
}

unsigned long wcstoul(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(unsigned long, strtoul(copy.text, &stop, base));
}

long long wcstoll(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(long long, strtoll(copy.text, &stop, base));
}

unsigned long long wcstoull(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(unsigned long long, strtoull(copy.text, &stop, base));
}

intmax_t wcstoimax(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(intmax_t, strtoimax(copy.text, &stop, base));
}

uintmax_t wcstoumax(const wchar_t *s, wchar_t **end, int base)
{
	CONVERT(uintmax_t, strtoumax(copy.text, &stop, base));
}

float wcstof(const wchar_t *s, wchar_t **end)
{
	CONVERT(float, strtof(copy.text, &stop));
}

double wcstod(const wchar_t *s, wchar_t **end)
{
	CONVERT(double, strtod(copy.text, &stop));
}

long double wcstold(const wchar_t *s, wchar_t **end)
{
	CONVERT(long double, strtold(copy.text, &stop));
}
