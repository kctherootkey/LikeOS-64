/*
 * regexec() of the C library (src/regex/regex.c) against the build machine's:
 * the flag REG_STARTEND, with which sed goes through a line.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <regex.h>
#include <stdio.h>
#include <string.h>

int lk_regcomp(regex_t *re, const char *pattern, int flags);
int lk_regexec(const regex_t *re, const char *text, size_t n, regmatch_t m[],
	       int flags);
void lk_regfree(regex_t *re);

static int failures, checks;

static void check(const char *pattern, int cflags, const char *text, size_t len)
{
	regex_t ours, theirs;

	if (lk_regcomp(&ours, pattern, cflags) ||
	    regcomp(&theirs, pattern, cflags)) {
		printf("FAIL regcomp(\"%s\")\n", pattern);
		failures++;
		return;
	}
	for (size_t from = 0; from <= len; from++)
		for (size_t to = from; to <= len; to++)
			for (int e = 0; e < 4; e++) {
				regmatch_t a[3] = { { (regoff_t)from,
						      (regoff_t)to } };
				regmatch_t b[3] = { { (regoff_t)from,
						      (regoff_t)to } };
				int flags = REG_STARTEND |
					    (e & 1 ? REG_NOTBOL : 0) |
					    (e & 2 ? REG_NOTEOL : 0);
				int x = lk_regexec(&ours, text, 3, a, flags);
				int y = regexec(&theirs, text, 3, b, flags);

				checks++;
				if (!x != !y ||
				    (!x && !(cflags & REG_NOSUB) &&
				     memcmp(a, b, sizeof(a)))) {
					printf("FAIL \"%s\" in \"%s\" %zu-%zu, flags %d: %d (%d,%d), expected %d (%d,%d)\n",
					       pattern, text, from, to, e, x,
					       (int)a[0].rm_so, (int)a[0].rm_eo,
					       y, (int)b[0].rm_so,
					       (int)b[0].rm_eo);
					failures++;
				}
			}
	lk_regfree(&ours);
	regfree(&theirs);
}

int main(void)
{
	static const char zero[] = "ab\0ab\0b";
	regmatch_t m[1] = { { 3, 2 } };
	regex_t re;

	check("a", 0, "a banana", 8);
	check("a", REG_NOSUB, "a banana", 8);
	check("x*", 0, "axxb", 4);
	check("^a", 0, "aaba", 4);
	check("a$", 0, "aaba", 4);
	check("\\(n\\)\\(a*\\)", 0, "banana", 6);
	check("(an)+|b", REG_EXTENDED, "banana ban", 10);
	check("b", 0, zero, sizeof(zero) - 1);
	check("[^a]", 0, zero, sizeof(zero) - 1);
	check("^b", REG_NEWLINE, "a\nb\nab", 6);

	lk_regcomp(&re, "a", 0);
	if (lk_regexec(&re, "aaaa", 1, m, REG_STARTEND) != REG_NOMATCH) {
		printf("FAIL an end before the start\n");
		failures++;
	}
	lk_regfree(&re);
	printf("regexec: %d comparisons, %d failures\n", checks, failures);
	return failures != 0;
}
