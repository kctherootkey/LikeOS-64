/* The C library's strtol() and wcstol() families, and wcstof() and its
 * siblings, against the build machine's: value, end and errno, for chosen
 * texts in every base and for random ones.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <errno.h>
#include <locale.h>
#include <string.h>

#include "rename.h"

static int bad;

#define CHECK(type, print, chars, s, ours, theirs, ...)                         \
	do {                                                                    \
		chars *a = NULL, *b = NULL;                                     \
		int e, f;                                                       \
		type x, y;                                                      \
										\
		errno = 0;                                                      \
		x = ours(s, &a, ##__VA_ARGS__);                                 \
		e = errno;                                                      \
		errno = 0;                                                      \
		y = theirs(s, &b, ##__VA_ARGS__);                               \
		f = errno;                                                      \
		/* EINVAL for a text without a number is optional. */           \
		if (f == EINVAL && e == 0 && b == s)                            \
			f = 0;                                                  \
		if ((x != y && (x == x || y == y)) || a != b || e != f) {       \
			printf("FAIL " #theirs " \"%s\" " #__VA_ARGS__           \
			       " %d: " print " end %d errno %d, expected "      \
			       print " end %d errno %d\n", text, base, x,       \
			       (int)(a - s), e, y, (int)(b - s), f);            \
			bad++;                                                  \
		}                                                               \
	} while (0)

static void check(const char *text, int base)
{
	/* On the heap, so that reading past the end is noticed. */
	char *s = strdup(text);
	size_t n = strlen(text) + 1;
	wchar_t *w = malloc(n * sizeof(*w));

	mbstowcs(w, text, n);
	CHECK(long, "%ld", char, s, lk_strtol, strtol, base);
	CHECK(unsigned long, "%lu", char, s, lk_strtoul, strtoul, base);
	CHECK(long long, "%lld", char, s, lk_strtoll, strtoll, base);
	CHECK(unsigned long long, "%llu", char, s, lk_strtoull, strtoull, base);
	CHECK(intmax_t, "%jd", char, s, lk_strtoimax, strtoimax, base);
	CHECK(uintmax_t, "%ju", char, s, lk_strtoumax, strtoumax, base);
	CHECK(long, "%ld", wchar_t, w, lk_wcstol, wcstol, base);
	CHECK(unsigned long, "%lu", wchar_t, w, lk_wcstoul, wcstoul, base);
	CHECK(long long, "%lld", wchar_t, w, lk_wcstoll, wcstoll, base);
	CHECK(unsigned long long, "%llu", wchar_t, w, lk_wcstoull, wcstoull, base);
	CHECK(intmax_t, "%jd", wchar_t, w, lk_wcstoimax, wcstoimax, base);
	CHECK(uintmax_t, "%ju", wchar_t, w, lk_wcstoumax, wcstoumax, base);
	CHECK(float, "%g", wchar_t, w, lk_wcstof, wcstof);
	CHECK(double, "%g", wchar_t, w, lk_wcstod, wcstod);
	CHECK(long double, "%Lg", wchar_t, w, lk_wcstold, wcstold);
	free(s);
	free(w);
}

int main(void)
{
	static const char *const texts[] = {
		"", " ", "abc", "  abc", "+", "-", "+-1", "- 1", "0", "-0", "00",
		"0x", "0xg", "-0x", "0x1F", " \t\n\v\f\r-0XfFz", "0x-1", "09",
		"077", "z", "Zz9", "12 34", "1.5e3x", "1e", " -.5e-3)", "inf",
		"-nan(12)x", "0x1.8p3", "2147483647", "2147483648",
		"9223372036854775807", "9223372036854775808",
		"-9223372036854775808", "-9223372036854775809",
		"18446744073709551615", "18446744073709551616",
		"-18446744073709551615", "-18446744073709551616",
		"99999999999999999999999999999", "-99999999999999999999999999",
		"0x7fffffffffffffff", "0xffffffffffffffff",
		"0x10000000000000000", "01777777777777777777777",
		"02000000000000000000000", "1\xc3\xbc", "\xc3\xbc" "1",
		"1e400", "1e-400", "1e39",
	};
	static const char alphabet[] = "0123456789abcdefxXzZ+-. \t";
	char s[300];

	setlocale(LC_CTYPE, "C.UTF-8");
	for (size_t i = 0; i < sizeof(texts) / sizeof(*texts); i++)
		for (int base = 0; base <= 36; base++)
			if (base != 1)
				check(texts[i], base);
	for (int base = -1; base <= 37; base += base == -1 ? 2 : 36) {
		char *end = NULL;
		wchar_t *wend = NULL;
		static const wchar_t w[] = L" 7";

		errno = 0;
		if (lk_strtol(" 7", NULL, base) || errno != EINVAL ||
		    lk_strtoull(texts[2], &end, base) || end != texts[2] ||
		    lk_wcstol(w, &wend, base) || wend != w) {
			printf("FAIL base %d\n", base);
			bad++;
		}
	}
	/* Longer than any number that fits. */
	memset(s, '0', sizeof(s));
	strcpy(s + 280, "123");
	check(s, 10);
	memset(s, '7', 280);
	check(s, 10);
	s[0] = '-';
	check(s, 10);

	srand48(7);
	for (int i = 0; i < 80000 && bad < 20; i++) {
		static const int bases[] = { 0, 10, 16, 8, 2, 36 };
		int n = (int)(lrand48() % 24);

		for (int k = 0; k < n; k++)
			s[k] = alphabet[lrand48() % ((i & 1) ? 10 :
						     (int)sizeof(alphabet) - 1)];
		s[n] = 0;
		check(s, bases[i % 6]);
	}
	printf("strtol, wcstol, wcstod and their families: %s\n",
	       bad ? "FAIL" : "as expected");
	return bad != 0;
}
