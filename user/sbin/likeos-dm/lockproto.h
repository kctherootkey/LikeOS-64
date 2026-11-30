/*
 * lockproto.h - the greeter protocol, as likeos-lock speaks it to the
 * login screen's greeter (lightdm-webkit2-greeter through liblightdm).
 *
 * Messages in both directions are an 8-byte header -- the message id and
 * the length of what follows, both 32-bit big-endian -- then the body:
 * 32-bit big-endian integers and strings, a string being its length (an
 * integer) and that many bytes, without a terminator.
 *
 * Kept apart from likeos-lock.c so it can be tested on the build machine
 * (tests/test_lockproto.c).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_LOCKPROTO_H
#define LIKEOS_LOCKPROTO_H

#include <stddef.h>
#include <stdint.h>

#define LP_HEADER_SIZE 8
/* The largest body accepted from a greeter: far more than any message it
 * sends (a handful of short strings); anything larger is a broken greeter. */
#define LP_MAX_BODY (64 * 1024)

/* Greeter -> likeos-lock */
enum {
	LP_GREETER_CONNECT = 0,
	LP_GREETER_AUTHENTICATE = 1,
	LP_GREETER_AUTHENTICATE_AS_GUEST = 2,
	LP_GREETER_CONTINUE_AUTHENTICATION = 3,
	LP_GREETER_START_SESSION = 4,
	LP_GREETER_CANCEL_AUTHENTICATION = 5,
	LP_GREETER_SET_LANGUAGE = 6,
	LP_GREETER_AUTHENTICATE_REMOTE = 7,
	LP_GREETER_ENSURE_SHARED_DIR = 8,
};

/* likeos-lock -> greeter */
enum {
	LP_SERVER_CONNECTED = 0,
	LP_SERVER_PROMPT_AUTHENTICATION = 1,
	LP_SERVER_END_AUTHENTICATION = 2,
	LP_SERVER_SESSION_RESULT = 3,
	LP_SERVER_SHARED_DIR_RESULT = 4,
	LP_SERVER_IDLE = 5,
	LP_SERVER_RESET = 6,
	LP_SERVER_CONNECTED_V2 = 7,
};

/* The protocol version spoken (the greeter's, if lower) */
#define LP_API_VERSION 1

/* A message being built.  The bytes are heap memory, cleared before they
 * are freed (a body may carry a password). */
struct lp_out {
	uint8_t *data;
	size_t len, cap;
	int failed;		/* out of memory: send nothing */
};

void lp_out_begin(struct lp_out *o, uint32_t id);
void lp_out_u32(struct lp_out *o, uint32_t v);
void lp_out_str(struct lp_out *o, const char *s);	/* NULL: empty */
/* Fill in the length; 0 if the message is complete, -1 if it failed. */
int lp_out_end(struct lp_out *o);
void lp_out_free(struct lp_out *o);

/* Reading a received body. */
struct lp_in {
	const uint8_t *p;
	size_t len, off;
	int bad;		/* read past the end, or a string too long */
};

void lp_in_init(struct lp_in *in, const uint8_t *body, size_t len);
int lp_in_more(const struct lp_in *in);	/* bytes left */
uint32_t lp_in_u32(struct lp_in *in);
/* A string as a new NUL-terminated heap copy ("" for an empty one), or
 * NULL when the body is too short for it (in->bad set) or memory runs out. */
char *lp_in_str(struct lp_in *in);

/* The header's fields; -1 when the length is over LP_MAX_BODY. */
int lp_parse_header(const uint8_t hdr[LP_HEADER_SIZE], uint32_t *id,
		    uint32_t *body_len);

/* Overwrite `n' bytes so a compiler cannot drop it. */
void lp_wipe(void *p, size_t n);
/* Wipe and free a string that may hold a secret. */
void lp_free_secret(char *s);

#endif
