/*
 * netmgrd: logging and small helpers.
 *
 * Log lines go to stderr in one write() each; anything that came from the
 * outside (an SSID, a supplicant message) is cleaned of control characters
 * first, so it cannot forge log lines or drive a terminal.  Secrets are
 * never passed here.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "netmgrd.h"

int g_log_level = LOG_INFO;

static const char *const g_level_names[] = { "error", "warning", "info",
					      "debug" };

void log_msg(int level, const char *fmt, ...)
{
	char line[512];
	struct timespec ts;
	va_list ap;
	int n, m;
	size_t len;

	if (level > g_log_level)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	n = snprintf(line, sizeof(line), "netmgrd[%5lu.%03lu] %s: ",
		     (unsigned long)ts.tv_sec,
		     (unsigned long)(ts.tv_nsec / 1000000),
		     g_level_names[level < 0 ? 0 : level > 3 ? 3 : level]);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(line))
		n = (int)sizeof(line) - 1;
	va_start(ap, fmt);
	m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (m < 0)
		return;
	len = (size_t)n + (size_t)m;
	if (len > sizeof(line) - 2)
		len = sizeof(line) - 2;
	for (size_t i = (size_t)n; i < len; i++) {
		unsigned char c = (unsigned char)line[i];

		if (c < 0x20 || c == 0x7f)
			line[i] = '?';
	}
	line[len++] = '\n';
	{
		ssize_t w = write(STDERR_FILENO, line, len);
		(void)w;
	}
}

uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

int64_t wall_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec;
}

uint32_t rand32(void)
{
	static uint32_t pool[64];
	static int left;
	static uint32_t fallback = 0x9e3779b9u;

	if (!left) {
		ssize_t n = getrandom(pool, sizeof(pool), 0);

		if (n == (ssize_t)sizeof(pool)) {
			left = 64;
		} else {
			/* no entropy source: a weak generator, only for
			 * transaction ids and jitter */
			fallback ^= (uint32_t)now_ms();
			fallback = fallback * 1664525u + 1013904223u;
			return fallback;
		}
	}
	return pool[--left];
}

long read_file(const char *path, char *buf, size_t cap)
{
	size_t got = 0;
	int fd;

	if (!cap)
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	while (got + 1 < cap) {
		ssize_t n = read(fd, buf + got, cap - 1 - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	close(fd);
	buf[got] = '\0';
	return (long)got;
}

const char *ipstr(uint32_t a)
{
	static char buf[4][16];
	static int k;
	char *b = buf[k++ & 3];

	snprintf(b, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255,
		 (a >> 8) & 255, a & 255);
	return b;
}

const char *ssidstr(const uint8_t *ssid, int len)
{
	static char buf[2][32 * 4 + 1];
	static int k;
	char *b = buf[k++ & 1];
	size_t o = 0;

	for (int i = 0; i < len && i < 32; i++) {
		uint8_t c = ssid[i];

		if (c >= 0x20 && c < 0x7f && c != '\\') {
			b[o++] = (char)c;
		} else {
			snprintf(b + o, 5, "\\x%02x", c);
			o += 4;
		}
	}
	b[o] = '\0';
	return b;
}
