/*
 * test_lockproto.c - host tests for the greeter protocol's messages
 * (lockproto.c): encoding as the greeter's library reads it, decoding of
 * what it sends, and refusal of broken input.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "lockproto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond)                                                          \
	do {                                                                 \
		checks++;                                                    \
		if (!(cond)) {                                               \
			failures++;                                          \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, \
				__LINE__, #cond);                            \
		}                                                            \
	} while (0)

static void test_encode(void)
{
	struct lp_out o;
	static const uint8_t want[] = {
		0, 0, 0, 2,		/* END_AUTHENTICATION */
		0, 0, 0, 17,		/* 4 + (4 + 5) + 4 */
		0, 0, 0, 7,		/* sequence */
		0, 0, 0, 5, 'a', 'l', 'i', 'c', 'e',
		0, 0, 0, 0,		/* PAM_SUCCESS */
	};

	lp_out_begin(&o, LP_SERVER_END_AUTHENTICATION);
	lp_out_u32(&o, 7);
	lp_out_str(&o, "alice");
	lp_out_u32(&o, 0);
	CHECK(lp_out_end(&o) == 0);
	CHECK(o.len == sizeof(want));
	CHECK(memcmp(o.data, want, sizeof(want)) == 0);
	lp_out_free(&o);
	CHECK(o.data == NULL);

	/* NULL and "" are both an empty string */
	lp_out_begin(&o, LP_SERVER_SHARED_DIR_RESULT);
	lp_out_str(&o, NULL);
	lp_out_str(&o, "");
	CHECK(lp_out_end(&o) == 0);
	CHECK(o.len == LP_HEADER_SIZE + 8);
	CHECK(o.data[7] == 8);
	lp_out_free(&o);

	/* A body that grows past the first allocation */
	lp_out_begin(&o, LP_SERVER_PROMPT_AUTHENTICATION);
	for (int i = 0; i < 1000; i++)
		lp_out_str(&o, "Password: ");
	CHECK(lp_out_end(&o) == 0);
	CHECK(o.len == LP_HEADER_SIZE + 1000 * 14);
	lp_out_free(&o);

	/* Too large: refused, not truncated */
	char *big = malloc(LP_MAX_BODY + 2);
	memset(big, 'x', LP_MAX_BODY + 1);
	big[LP_MAX_BODY + 1] = '\0';
	lp_out_begin(&o, LP_SERVER_RESET);
	lp_out_str(&o, big);
	CHECK(lp_out_end(&o) == -1);
	lp_out_free(&o);
	free(big);
}

static void test_decode(void)
{
	static const uint8_t body[] = {
		0, 0, 0, 2,		/* two secrets */
		0, 0, 0, 3, 'a', 'b', 'c',
		0, 0, 0, 0,
	};
	struct lp_in in;
	char *s;

	lp_in_init(&in, body, sizeof(body));
	CHECK(lp_in_u32(&in) == 2);
	s = lp_in_str(&in);
	CHECK(s && strcmp(s, "abc") == 0);
	lp_free_secret(s);
	s = lp_in_str(&in);
	CHECK(s && s[0] == '\0');
	free(s);
	CHECK(!lp_in_more(&in));
	CHECK(!in.bad);

	/* Reading past the end */
	CHECK(lp_in_u32(&in) == 0);
	CHECK(in.bad);
	CHECK(lp_in_str(&in) == NULL);

	/* A string longer than what is left */
	static const uint8_t short_body[] = { 0, 0, 0, 9, 'a', 'b' };
	lp_in_init(&in, short_body, sizeof(short_body));
	CHECK(lp_in_str(&in) == NULL);
	CHECK(in.bad);

	/* A length that would wrap */
	static const uint8_t huge[] = { 0xff, 0xff, 0xff, 0xff, 'a' };
	lp_in_init(&in, huge, sizeof(huge));
	CHECK(lp_in_str(&in) == NULL);
	CHECK(in.bad);

	/* Truncated integer */
	static const uint8_t three[] = { 0, 0, 1 };
	lp_in_init(&in, three, sizeof(three));
	CHECK(lp_in_u32(&in) == 0 && in.bad);

	/* Empty body */
	lp_in_init(&in, NULL, 0);
	CHECK(!lp_in_more(&in));
}

static void test_header(void)
{
	uint8_t h[LP_HEADER_SIZE] = { 0, 0, 0, 3, 0, 0, 0x10, 0 };
	uint32_t id, len;

	CHECK(lp_parse_header(h, &id, &len) == 0);
	CHECK(id == LP_GREETER_CONTINUE_AUTHENTICATION && len == 0x1000);
	h[5] = 0x01;	/* 64 KiB + 4 KiB */
	CHECK(lp_parse_header(h, &id, &len) == -1);
	h[4] = 0xff;
	CHECK(lp_parse_header(h, &id, &len) == -1);
}

/* Round trip: what is built reads back the same. */
static void test_round_trip(void)
{
	struct lp_out o;
	struct lp_in in;
	uint32_t id, len;
	char *s;

	lp_out_begin(&o, LP_SERVER_CONNECTED_V2);
	lp_out_u32(&o, 1);
	lp_out_str(&o, "1.32.0");
	lp_out_u32(&o, 1);
	lp_out_str(&o, "lock-screen");
	lp_out_str(&o, "true");
	CHECK(lp_out_end(&o) == 0);
	CHECK(lp_parse_header(o.data, &id, &len) == 0);
	CHECK(id == LP_SERVER_CONNECTED_V2);
	CHECK(len == o.len - LP_HEADER_SIZE);
	lp_in_init(&in, o.data + LP_HEADER_SIZE, len);
	CHECK(lp_in_u32(&in) == 1);
	s = lp_in_str(&in);
	CHECK(s && !strcmp(s, "1.32.0"));
	free(s);
	CHECK(lp_in_u32(&in) == 1);
	s = lp_in_str(&in);
	CHECK(s && !strcmp(s, "lock-screen"));
	free(s);
	s = lp_in_str(&in);
	CHECK(s && !strcmp(s, "true"));
	free(s);
	CHECK(!lp_in_more(&in) && !in.bad);
	lp_out_free(&o);
}

/* Random bytes never read out of bounds (ASan watches). */
static void test_fuzz(void)
{
	unsigned int seed = 2026;
	uint8_t buf[256];

	for (int round = 0; round < 200000; round++) {
		size_t n = (size_t)(rand_r(&seed) % sizeof(buf));
		struct lp_in in;

		for (size_t i = 0; i < n; i++) {
			buf[i] = (uint8_t)rand_r(&seed);
			/* small lengths often, so strings do parse */
			if (i % 4 < 2 && rand_r(&seed) % 2)
				buf[i] = 0;
		}
		uint8_t *copy = malloc(n ? n : 1);
		memcpy(copy, buf, n);
		lp_in_init(&in, copy, n);
		while (lp_in_more(&in)) {
			if (rand_r(&seed) % 2) {
				(void)lp_in_u32(&in);
			} else {
				char *s = lp_in_str(&in);
				free(s);
			}
		}
		free(copy);
	}
	CHECK(1);
}

int main(void)
{
	test_encode();
	test_decode();
	test_header();
	test_round_trip();
	test_fuzz();
	if (failures) {
		fprintf(stderr, "test_lockproto: %d of %d checks failed\n",
			failures, checks);
		return 1;
	}
	printf("test_lockproto: %d checks ok\n", checks);
	return 0;
}
