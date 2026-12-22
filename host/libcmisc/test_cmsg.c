/*
 * Host unit test for the C library's control-message functions
 * (CMSG_FIRSTHDR, CMSG_NXTHDR, CMSG_DATA in <sys/socket.h>), built against
 * the C library's headers only, with the build machine's sanitizers.  The
 * functions are inline in the header; nothing of the C library is linked.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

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

int main(void)
{
	union {
		struct cmsghdr h;
		unsigned char b[3 * CMSG_SPACE(sizeof(long))];
	} u;
	struct msghdr m;
	struct cmsghdr *c;
	long i;
	int n = 0, good = 1;

	memset(&u, 0, sizeof(u));
	memset(&m, 0, sizeof(m));
	m.msg_control = u.b;
	m.msg_controllen = sizeof(u.b);

	c = CMSG_FIRSTHDR(&m);
	CHECK("first header at the buffer", c == &u.h);
	for (i = 0; i < 3 && c; i++) {
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = (int)i + 100;
		c->cmsg_len = CMSG_LEN(sizeof(long));
		memcpy(CMSG_DATA(c), &i, sizeof(i));
		c = CMSG_NXTHDR(&m, c);
	}
	CHECK("three records fill the buffer, then NULL", i == 3 && c == NULL);
	for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		long v = -1;

		memcpy(&v, CMSG_DATA(c), sizeof(v));
		if (v != n || c->cmsg_type != n + 100 ||
		    CMSG_DATA(c) != (unsigned char *)c + CMSG_LEN(0))
			good = 0;
		n++;
	}
	CHECK("walk finds the three in order", n == 3 && good);
	CHECK("data after the aligned header", CMSG_LEN(0) == 16 &&
						       CMSG_SPACE(1) == 24);

	/* A record shorter than its header ends the walk. */
	c = CMSG_FIRSTHDR(&m);
	c->cmsg_len = 0;
	CHECK("cmsg_len 0: NULL", CMSG_NXTHDR(&m, c) == NULL);
	c->cmsg_len = sizeof(struct cmsghdr) - 1;
	CHECK("cmsg_len below the header: NULL", CMSG_NXTHDR(&m, c) == NULL);

	/* A record whose length runs past the buffer ends it. */
	c->cmsg_len = sizeof(u.b) + 8;
	CHECK("cmsg_len past the end: NULL", CMSG_NXTHDR(&m, c) == NULL);

	/* A buffer too short for even a header has no first record. */
	m.msg_controllen = sizeof(struct cmsghdr) - 1;
	CHECK("short buffer: no first header", CMSG_FIRSTHDR(&m) == NULL);

	/* The last record exactly at the end: no next one, no read past. */
	m.msg_controllen = CMSG_SPACE(sizeof(long));
	c = CMSG_FIRSTHDR(&m);
	c->cmsg_len = CMSG_LEN(sizeof(long));
	CHECK("single record: NULL after it", CMSG_NXTHDR(&m, c) == NULL);

	printf("cmsg: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
