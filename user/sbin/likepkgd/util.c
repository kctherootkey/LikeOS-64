/*
 * util.c - logging, the clock, small files (likepkgd)
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "likepkgd.h"

struct lpd_config g_conf = {
	.root = NULL,
	.socket = LPP_SOCKET_PATH,
	.proc = "/proc",
	.auth_seconds = LPP_AUTH_SECONDS,
	.stall_ms = 60000,
	.fail_delay_ms = 2000,
	.lockout_ms = 60000,
	.reserve = (uint64_t)256 << 20,
};

int g_log_level = LOG_INFO;

void log_msg(int level, const char *fmt, ...)
{
	static const char *const names[] = { "error", "warning", "info",
					     "debug" };
	char line[1024];
	size_t len, start;
	va_list ap;
	ssize_t w;
	int n;

	if (level > g_log_level)
		return;
	n = snprintf(line, sizeof(line), "likepkgd: %s: ", names[level]);
	start = len = (size_t)n;
	va_start(ap, fmt);
	n = vsnprintf(line + len, sizeof(line) - len, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	len += (size_t)n;
	if (len > sizeof(line) - 2)
		len = sizeof(line) - 2;
	/* Names and paths come from others: they forge no lines. */
	for (size_t i = start; i < len; i++)
		if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f)
			line[i] = '?';
	line[len++] = '\n';
	w = write(2, line, len);
	(void)w;
}

uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

long read_small(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	size_t got = 0;

	if (fd < 0)
		return -1;
	while (got < cap - 1) {
		ssize_t n = read(fd, buf + got, cap - 1 - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			close(fd);
			return -1;
		}
		if (!n)
			break;
		got += (size_t)n;
	}
	close(fd);
	buf[got] = '\0';
	return (long)got;
}

int set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL);

	return fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ? -1 : 0;
}

#ifdef LIKEPKGD_TEST
/* The build for the tests works on a tree of its own, with peers the tests
 * invent.  Nothing of this is in the program for LikeOS. */
static void number(const char *name, unsigned *v)
{
	if (getenv(name))
		*v = (unsigned)strtoul(getenv(name), NULL, 10);
}

void test_config(void)
{
	unsigned mb = (unsigned)(g_conf.reserve >> 20);

	g_conf.root = getenv("LIKEPKGD_TEST_ROOT");
	g_conf.socket = getenv("LIKEPKGD_TEST_SOCKET");
	g_conf.proc = getenv("LIKEPKGD_TEST_PROC");
	g_conf.hold = getenv("LIKEPKGD_TEST_HOLD");
	if (!g_conf.root || !g_conf.socket || !g_conf.proc) {
		fputs("likepkgd: a test build needs LIKEPKGD_TEST_*\n",
		      stderr);
		exit(2);
	}
	number("LIKEPKGD_TEST_AUTH_SECONDS", &g_conf.auth_seconds);
	number("LIKEPKGD_TEST_STALL_MS", &g_conf.stall_ms);
	number("LIKEPKGD_TEST_DELAY_MS", &g_conf.fail_delay_ms);
	number("LIKEPKGD_TEST_LOCKOUT_MS", &g_conf.lockout_ms);
	number("LIKEPKGD_TEST_RESERVE_MB", &mb);
	g_conf.reserve = (uint64_t)mb << 20;
}

/* A test's client says who it is by the abstract name it is bound to:
 * "lpd-test.<uid>.<pid>.<anything>". */
int test_peer(int fd, uint32_t *uid, int32_t *pid)
{
	struct sockaddr_un sa;
	socklen_t len = sizeof(sa) - 1;
	unsigned u;
	int p;

	memset(&sa, 0, sizeof(sa));
	if (getpeername(fd, (struct sockaddr *)&sa, &len) < 0 ||
	    sa.sun_path[0] ||
	    sscanf(sa.sun_path + 1, "lpd-test.%u.%d.", &u, &p) != 2)
		return -1;
	*uid = u;
	*pid = p;
	return 0;
}
#endif
