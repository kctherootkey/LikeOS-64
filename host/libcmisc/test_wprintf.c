/* The C library's wprintf() and its family against the build machine's: the
 * text, what is returned, and what does not fit.  The numbers come from the
 * narrow printf(), here the build machine's own (host/test-printf.sh has the
 * C library's); width, precision, strings and counts are what is tested.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <stddef.h>
#include <string.h>

#include "rename.h"

static int bad;

/* The C library writes bytes to a wide stream, which the build machine's
 * refuses: its streams keep no orientation here. */
int lk_fwide(FILE *f, int mode)
{
	(void)f;
	return mode;
}

#define CHECK(...)                                                              \
	do {                                                                    \
		for (size_t size = 1; size <= 128; size += size < 20 ? 1 : 54)  \
			CHECK_SIZE(size, __VA_ARGS__);                          \
	} while (0)

#define CHECK_SIZE(size, ...)                                                   \
	do {                                                                    \
		wchar_t *a = malloc(size * sizeof(*a)), b[128];                 \
		int x, y;                                                       \
										\
		errno = 2;                                                      \
		x = lk_swprintf(a, size, __VA_ARGS__);                          \
		errno = 2;                                                      \
		y = swprintf(b, size, __VA_ARGS__);                             \
		if (x != y || (y >= 0 && wcscmp(a, b))) {                       \
			printf("FAIL %s, room for %zu: %d \"%ls\", "            \
			       "expected %d \"%ls\"\n", #__VA_ARGS__, size, x,  \
			       x < 0 ? L"" : a, y, y < 0 ? L"" : b);            \
			bad++;                                                  \
		}                                                               \
		free(a);                                                        \
	} while (0)

static void strings(void)
{
	static const wchar_t w[] = L"\u00e4\u20ac\U0001f600xyz";
	static const char s[] = "\xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80xyz";

	wchar_t room[8];

	CHECK(L"plain \u00e4 100%%");
	CHECK(L"%ls|%s", w, s);
	CHECK(L"%.2ls|%.2s", w, s);
	CHECK(L"%.0ls|%.0s|", w, s);
	CHECK(L"%8ls|%8s|", w, s);
	CHECK(L"%-8ls|%-8s|", w, s);
	CHECK(L"%8.3ls|%-8.3s|", w, s);
	CHECK(L"%*.*ls|", 7, 2, w);
	CHECK(L"%*.*s|", -7, -2, s);
	CHECK(L"%S|%C", w, (wint_t)0x20ac);
	CHECK(L"%c%lc|%3c|%-3lc|", 'a', (wint_t)0x20ac, 'b', (wint_t)0xe4);
	CHECK(L"%m|%.3m");
	CHECK(L"%s", "\xc3");
	/* No character by itself; the build machine stores WEOF. */
	if (lk_swprintf(room, 8, L"%c", 0xe4) != -1 || errno != EILSEQ) {
		puts("FAIL half a character as %c");
		bad++;
	}
}

static void numbers(void)
{
	static const int ints[] = { 0, 1, -1, 42, INT_MAX, INT_MIN };
	static const double doubles[] = { 0, -0.0, 1.5, -1e300, 1e-5, 0.1,
					  1.0 / 0.0, 123456789 };

	for (size_t i = 0; i < sizeof(ints) / sizeof(*ints); i++) {
		int v = ints[i];

		CHECK(L"%d|%i|%u|%o|%x|%X", v, v, v, v, v, v);
		CHECK(L"%+5d|%-5d|%05d|% d|%.3d|%8.3d|", v, v, v, v, v, v);
		CHECK(L"%#x|%#o|%*d|%-*d|", v, v, 6, v, 6, v);
		CHECK(L"%hhd|%hd|%hhu|%hu", v, v, v, v);
		CHECK(L"%ld|%lld|%zu|%jd|%td|%lx|%llu", (long)v, (long long)v,
		      (size_t)v, (intmax_t)v, (ptrdiff_t)v, (long)v,
		      (long long)v);
		CHECK(L"%p|%20p|", (void *)(long)v, (void *)(long)v);
	}
	for (size_t i = 0; i < sizeof(doubles) / sizeof(*doubles); i++) {
		double v = doubles[i];

		CHECK(L"%g|%e|%10.3g|%-10.1e|%+G|%a", v, v, v, v, v, v);
		CHECK(L"%f", v);
		CHECK(L"%.*f|%010.2f|%Lg|%.1Lf", 2, v / 1e299, v / 1e299,
		      (long double)v, (long double)v / 1e299L);
	}
}

static void streams(const char *dir)
{
	char path[512], text[64] = "";
	int count[2] = { 0, 0 };
	FILE *f;

	snprintf(path, sizeof(path), "%s/wprintf.txt", dir);
	f = fopen(path, "w");
	if (lk_fwprintf(f, L"\u20ac%d%n%ls", 7, &count[0], L"\u00e4") != 3 ||
	    count[0] != 2 || lk_fwprintf(f, L"") != 0) {
		puts("FAIL fwprintf counts wide characters");
		bad++;
	}
	/* Nothing of a text with a character that cannot be written. */
	if (lk_fwprintf(f, L"no %lc", (wint_t)0xd800) != -1) {
		puts("FAIL fwprintf of half a surrogate pair");
		bad++;
	}
	fclose(f);
	f = fopen(path, "r");
	if (!f || !fgets(text, sizeof(text), f) ||
	    strcmp(text, "\xe2\x82\xac" "7\xc3\xa4")) {
		printf("FAIL fwprintf wrote \"%s\"\n", text);
		bad++;
	}
	if (f)
		fclose(f);
	if (lk_swprintf(NULL, 0, L"x") != -1) {
		puts("FAIL swprintf without room");
		bad++;
	}
}

int main(int argc, char **argv)
{
	if (!setlocale(LC_ALL, "C.UTF-8")) {
		puts("FAIL no C.UTF-8 locale");
		return 1;
	}
	strings();
	numbers();
	streams(argc > 1 ? argv[1] : ".");
	printf("wprintf: %s\n", bad ? "FAIL" : "as expected");
	return bad != 0;
}
