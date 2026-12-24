/*
 * proto.h - the protocol of the package service (likepkgd)
 *
 * A stream socket at LPP_SOCKET_PATH, mode 0666; the service knows the
 * caller by its peer credentials.  Lines of at most LPP_LINE_MAX bytes with
 * the '\n', tokens separated by one space, values encoded as %XX (every
 * byte outside 0x21..0x7e, '%' and '='), as in devd's protocol.  One
 * request at a time per connection; every request ends in one line
 *
 *	OK [key=value ...]
 *	ERR <status name> <encoded message>
 *
 * where the status is one of lp_status_name(), EAUTH (the administrator's
 * password is needed: AUTH, then the request again), EDENIED (wrong
 * password) or EPROTO.  Before it come any number of result lines.
 *
 *   HELLO 1
 *	OK version=1
 *   LIST what=<installed|available|updates, or several with commas>
 *	[libraries=1] [system=1]
 *   SEARCH text=<text> what=<...> [libraries=1] [system=1]
 *   INFO id=<id>
 *	PACKAGE <the members of struct lp_package as key=value, but for deps
 *	   and provides; kind=<application|library|system>>
 *	DEP id=<id> name=<name> version=<constraint>	after its PACKAGE
 *	PROVIDES id=<id> name=<name> version=<version>	after its PACKAGE
 *	NEEDEDBY id=<id> name=<display name>		INFO only: the
 *	   installed packages that need this one
 *	A description too long for a line is cut.
 *   FILES id=<id>
 *	FILE path=<path>
 *   PLAN op=<install|update|remove|rollback|autoremove> [id=<id>]...
 *	[keep=1] [reinstall=1] [force=1]
 *   PLANFILE [reinstall=1]
 *	with one descriptor of a package file (SCM_RIGHTS), open for reading.
 *	One user has one such plan at a time.
 *	PACKAGE ...		PLANFILE only; also before an ERR when the
 *	   package itself is sound, but cannot be installed now
 *	OP kind=<install|update|remove|rollback|mark> id= name= version=
 *	   old= automatic= download= change=
 *	KEPT id= name= by=<names separated by '\n'>
 *	OK plan=<number> download=<bytes> change=<bytes>
 *	A connection has one plan; a new one replaces it.  A plan that could
 *	not be carried out stays, and may be committed again.
 *   AUTH password=<password>
 *	OK seconds=<how long it lasts>
 *	ERR EDENIED: it is wrong.  ERR ELOCKED: no password is taken for
 *	now, after too many wrong ones or while another is checked
 *   COMMIT plan=<number>
 *	PROGRESS phase=<download|check|unpack|commit|finish> id= name=
 *	   done= total=
 *	WARNING text=<text>	(before the end of any request)
 *   CANCEL	while COMMIT or REFRESH runs; answered by that request's
 *		ERR ECANCELLED, or by its OK when it was too late.  At any
 *		other time it is ignored, without an answer.  Closing the
 *		connection cancels in the same way; a commit that has begun
 *		to change the system is always completed.
 *   REFRESH
 *	PROGRESS ...
 *	OK time=<seconds since 1970>
 *   STATUS
 *	OK busy=<0|1> authorized=<seconds left> index=<time>
 *	busy: the service itself changes packages or refreshes the index
 *   SUBSCRIBE
 *	OK; from then on, between requests:
 *	EVENT changed		the installed packages changed
 *	EVENT index		a new index is in use
 *
 * Reading (LIST, SEARCH, INFO, FILES, STATUS, SUBSCRIBE), PLAN, PLANFILE
 * and REFRESH need no password.  COMMIT needs an authorization, given to
 * the user id and login session of the caller for LPP_AUTH_SECONDS (to the
 * connection, for a caller outside of any login); root needs none.  force=1
 * is root's alone.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEPKG_PROTO_H
#define LIKEPKG_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LPP_SOCKET_PATH "/var/run/likepkg/socket"
#define LPP_VERSION 1
#define LPP_LINE_MAX 65536	/* bytes, the '\n' included */
#define LPP_MAX_TOKENS 256
#define LPP_AUTH_SECONDS 300

/* Encode n bytes (NUL-terminated result).  Returns the length needed;
 * >= cap means it did not fit. */
size_t lpp_encode(char *dst, size_t cap, const char *src, size_t n);
/* Decode to a C string; the length, or -1 (malformed, holds a NUL, or does
 * not fit). */
long lpp_decode(char *dst, size_t cap, const char *src);
/* Split in place; the count, or -1 (empty token, control byte, too many). */
int lpp_split(char *line, char **tok, int max);
/* The still encoded value of key among tok[first..n-1], or NULL; *dup is
 * set to 1 when it appears twice (dup may be NULL). */
const char *lpp_find(char *const *tok, int n, int first, const char *key,
		     int *dup);
int lpp_parse_u64(const char *s, uint64_t max, uint64_t *out);
int lpp_parse_i64(const char *s, int64_t *out);

struct lpp_line {
	char *buf;		/* LPP_LINE_MAX bytes, the caller's */
	size_t len;
	int overflow;
};
void lpp_begin(struct lpp_line *l, char *buf, const char *word);
void lpp_word(struct lpp_line *l, const char *word);
void lpp_kv(struct lpp_line *l, const char *key, const char *value);
void lpp_kv_u64(struct lpp_line *l, const char *key, uint64_t v);
void lpp_kv_i64(struct lpp_line *l, const char *key, int64_t v);
void lpp_enc(struct lpp_line *l, const char *value);
long lpp_end(struct lpp_line *l);	/* the length, or -1: too long */

#ifdef __cplusplus
}
#endif

#endif
