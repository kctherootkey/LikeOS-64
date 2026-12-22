/*
 * Host unit test for the message-catalog reader of the C library
 * (user/lib/libc/src/misc/nl_catalog.c), built with the build machine's
 * compiler and sanitizers.  The functions are renamed lk_cat* on the
 * command line so they do not meet the build machine's own.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <nl_types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed, passed;

#define CHECK(name, cond)                                               \
	do {                                                            \
		if (cond) {                                             \
			passed++;                                       \
		} else {                                                \
			failed++;                                       \
			printf("FAIL %s (line %d)\n", name, __LINE__); \
		}                                                       \
	} while (0)

static char dir[PATH_MAX];

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

/* Sets 1 { 1 "one", 7 "seven" }, 3 { 2 "three-two" }. */
static size_t build(unsigned char *buf)
{
	static const char *strs[] = { "one", "seven", "three-two" };
	uint32_t sets[2][3] = { { 1, 2, 0 }, { 3, 1, 2 } };
	uint32_t msgs[3][3] = { { 1, 3, 0 }, { 7, 5, 4 }, { 2, 9, 10 } };
	size_t n = 20, mo, so, sp = 0;

	memset(buf, 0, 256);
	for (int i = 0; i < 2; i++, n += 12)
		for (int k = 0; k < 3; k++)
			put32(buf + n + 4 * k, sets[i][k]);
	mo = n - 20;
	for (int i = 0; i < 3; i++, n += 12)
		for (int k = 0; k < 3; k++)
			put32(buf + n + 4 * k, msgs[i][k]);
	so = n - 20;
	for (int i = 0; i < 3; i++) {
		size_t l = strlen(strs[i]) + 1;
		memcpy(buf + n + sp, strs[i], l);
		sp += l;
	}
	n += sp;
	put32(buf, 0xff88ff89u);
	put32(buf + 4, 2);
	put32(buf + 8, (uint32_t)(n - 20));
	put32(buf + 12, (uint32_t)mo);
	put32(buf + 16, (uint32_t)so);
	return n;
}

static void write_file(const char *path, const unsigned char *b, size_t n)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0 || write(fd, b, n) != (ssize_t)n) {
		perror(path);
		exit(2);
	}
	close(fd);
}

static int opens(const unsigned char *b, size_t n)
{
	char p[PATH_MAX + 16];
	nl_catd c;

	snprintf(p, sizeof(p), "%s/t.cat", dir);
	write_file(p, b, n);
	c = catopen(p, 0);
	if (c == (nl_catd)-1)
		return 0;
	/* Whatever was accepted must be safe to search. */
	for (int s = 0; s < 5; s++)
		for (int m = 0; m < 10; m++)
			(void)catgets(c, s, m, "d");
	catclose(c);
	return 1;
}

int main(void)
{
	unsigned char good[256], b[256];
	size_t n = build(good);
	char p[PATH_MAX + 64];
	nl_catd c;

	snprintf(dir, sizeof(dir), "%s/likeos-catalog-%d",
		 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
	mkdir(dir, 0755);

	/* lookups */
	snprintf(p, sizeof(p), "%s/good.cat", dir);
	write_file(p, good, n);
	c = catopen(p, 0);
	CHECK("valid catalog opens", c != (nl_catd)-1);
	if (c != (nl_catd)-1) {
		CHECK("set 1 msg 1", strcmp(catgets(c, 1, 1, "d"), "one") == 0);
		CHECK("set 1 msg 7", strcmp(catgets(c, 1, 7, "d"), "seven") == 0);
		CHECK("set 3 msg 2",
		      strcmp(catgets(c, 3, 2, "d"), "three-two") == 0);
		errno = 0;
		CHECK("missing message: default, ENOMSG",
		      strcmp(catgets(c, 1, 2, "dflt"), "dflt") == 0 &&
			      errno == ENOMSG);
		errno = 0;
		CHECK("missing set: default, ENOMSG",
		      strcmp(catgets(c, 2, 1, "dflt"), "dflt") == 0 &&
			      errno == ENOMSG);
		CHECK("negative ids", strcmp(catgets(c, -1, -1, "d"), "d") == 0);
		CHECK("catclose", catclose(c) == 0);
	}
	errno = 0;
	CHECK("catgets on a failed catd",
	      strcmp(catgets((nl_catd)-1, 1, 1, "d"), "d") == 0 &&
		      errno == EBADF);
	CHECK("catclose on a failed catd", catclose((nl_catd)-1) == -1);

	/* damaged files */
	CHECK("unchanged copy opens", opens(good, n));
	memcpy(b, good, n);
	b[0] ^= 1;
	CHECK("bad magic refused", !opens(b, n));
	CHECK("truncated refused", !opens(good, n - 1));
	CHECK("header only refused", !opens(good, 19));
	memcpy(b, good, n);
	put32(b + 4, 50);
	CHECK("too many sets refused", !opens(b, n));
	memcpy(b, good, n);
	put32(b + 12, 1000);
	CHECK("message table past the strings refused", !opens(b, n));
	memcpy(b, good, n);
	put32(b + 20 + 8, 5);
	CHECK("set's messages past the table refused", !opens(b, n));
	memcpy(b, good, n);
	put32(b + 20 + 24 + 8, 500);
	CHECK("string offset past the end refused", !opens(b, n));
	memcpy(b, good, n);
	b[n - 1] = 'x';
	CHECK("unterminated string pool refused", !opens(b, n));

	/* random damage: never a crash */
	srand(12345);
	for (int i = 0; i < 20000; i++) {
		memcpy(b, good, n);
		for (int k = 0; k < 1 + rand() % 4; k++)
			b[rand() % n] = (unsigned char)rand();
		(void)opens(b, 20 + (size_t)rand() % (n - 19));
	}
	CHECK("fuzzed catalogs survived", 1);

	/* NLSPATH */
	{
		char sub[PATH_MAX + 32];
		snprintf(sub, sizeof(sub), "%s/de", dir);
		mkdir(sub, 0755);
		snprintf(p, sizeof(p), "%s/de/app.cat", dir);
		write_file(p, good, n);
		snprintf(p, sizeof(p), "%s/%%l/%%N.cat", dir);
		setenv("NLSPATH", p, 1);
		setenv("LANG", "de_DE.UTF-8@euro", 1);
		c = catopen("app", 0);
		CHECK("NLSPATH %l from LANG", c != (nl_catd)-1);
		if (c != (nl_catd)-1)
			catclose(c);

		snprintf(p, sizeof(p), "%s/DE-UTF-8-%%-app.cat", dir);
		write_file(p, good, n);
		snprintf(p, sizeof(p), "/nonexistent/%%N::%s/%%t-%%c-%%%%-%%N.cat",
			 dir);
		setenv("NLSPATH", p, 1);
		c = catopen("app", 0);
		CHECK("NLSPATH %t %c %%, empty entry, later entry",
		      c != (nl_catd)-1);
		if (c != (nl_catd)-1)
			catclose(c);
		errno = 0;
		c = catopen("absent", 0);
		CHECK("not found: ENOENT", c == (nl_catd)-1 && errno == ENOENT);
		unsetenv("NLSPATH");
	}

	printf("catalog: %d passed, %d failed\n", passed, failed);
	{
		char cmd[PATH_MAX + 16];
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
		if (system(cmd) != 0)
			fprintf(stderr, "could not remove %s\n", dir);
	}
	return failed ? 1 : 0;
}
