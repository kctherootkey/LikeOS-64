/* The C library's strtof(), strtod() and strtold() against the build machine's:
 * the same bits and the same end, for chosen texts and for random numbers
 * written with too few, enough and too many digits.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

float lk_strtof(const char *, char **);
double lk_strtod(const char *, char **);
long double lk_strtold(const char *, char **);

static int bad;

#define CHECK(type, size, ours, theirs)                                         \
	do {                                                                    \
		char *a, *b;                                                    \
		type x = ours(s, &a), y = theirs(s, &b);                        \
		if (a != b || (memcmp(&x, &y, size) && !(x != x && y != y))) {  \
			printf("FAIL " #theirs " \"%s\": %.20Lg end %d, "       \
			       "expected %.20Lg end %d\n", s, (long double)x,   \
			       (int)(a - s), (long double)y, (int)(b - s));     \
			bad++;                                                  \
		}                                                               \
	} while (0)

static void check(const char *text)
{
	/* On the heap, so that reading past the end is noticed. */
	char *s = strdup(text);

	CHECK(float, 4, lk_strtof, strtof);
	CHECK(double, 8, lk_strtod, strtod);
	CHECK(long double, 10, lk_strtold, strtold);
	free(s);
}

int main(void)
{
	static const char *const texts[] = {
		"0.1em", "1e", "1e+", "1e-x", "1em", ".5", "5.", ".", "", "abc",
		" -3.25e2z", "\t\n+7", "+-1", "1..2", "1.2.3", "1,5", "000123",
		"0", "-0", "-0.0e", "0e5", "0e99999999999999999999", "1e-9999",
		"1.7976931348623157e+308", "-1.7976931348623157e+308",
		"1.7976931348623159e308", "1.8e308", "1e99999999999", "4.9e-324",
		"2.4e-324", "2.2250738585072011e-308", "2.2250738585072014e-308",
		"3.4028234663852886e38", "3.4028236e38", "1.4e-45", "7e-46",
		"1.18973149535723176502e4932", "3.6e-4951", "9007199254740993",
		"16777217", "123456789012345678901234567890",
		"0.000000000000000000000000000001234", "inf", "INFINITYx", "infi",
		"-inf", "nan", "NaN(12)", "nan(1", "nan(", "0x1.8p3", "0x", "0x.p1",
		"0xg", "0x1p", "0x1p-1074", "0x1.fffffffffffffp1023",
		"0x1.fffffffffffff8p1023", "0x.8", "0x1.00000000000008p0",
	};
	char s[1200];

	for (size_t i = 0; i < sizeof(texts) / sizeof(*texts); i++)
		check(texts[i]);
	/* 1100 digits; the last decides which way to round. */
	memset(s, '0', sizeof(s));
	memcpy(s, "9007199254740993.", 17);
	s[1100] = 0;
	check(s);
	s[1099] = '1';
	check(s);

	srand48(7);
	for (int i = 0; i < 300000 && bad < 20; i++) {
		static const char *const forms[] = { "%.17g", "%.6g", "%.25e",
						     "%a", "%.9g" };
		uint64_t bits = ((uint64_t)mrand48() << 32) ^ (uint32_t)mrand48();
		double d;
		float f;

		memcpy(&d, &bits, 8);
		memcpy(&f, &bits, 4);
		snprintf(s, sizeof(s), forms[i % 5], i & 1 ? d : (double)f);
		check(s);
	}
	printf("strtof, strtod, strtold: %s\n", bad ? "FAIL" : "as expected");
	return bad != 0;
}
