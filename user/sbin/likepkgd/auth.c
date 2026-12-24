/*
 * auth.c - who may change the installed packages (likepkgd)
 *
 * Root, and for LPP_AUTH_SECONDS whoever gave root's password.  That is
 * remembered for the user id together with the login session the caller's
 * process belongs to, in memory only: another user, and another login of the
 * same user, have to give it themselves.  A caller that belongs to no login
 * is remembered for its connection.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <security/pam_appl.h>

#include "likepkgd.h"

#define SESSION_UNSET 4294967295ULL

#define MAX_GRANTS 64
#define MAX_TRIERS 64
#define MAX_WRONG 5		/* by one user, until the lockout */
#define MAX_WRONG_ALL 25	/* by all of them */
#define MAX_CHECKS 4		/* at the same time */

/* --- the caller's login session ----------------------------------------------- */

/* A field of /proc/<pid>/stat holds spaces and brackets of the program's
 * choice; the numbers follow the last bracket. */
static int start_time(int32_t pid, uint64_t *started)
{
	char path[256], text[512], *p;

	snprintf(path, sizeof(path), "%s/%d/stat", g_conf.proc, (int)pid);
	if (read_small(path, text, sizeof(text)) <= 0)
		return -1;
	p = strrchr(text, ')');
	/* field 3 follows; the start is field 22 */
	for (int i = 2; p && i < 22; i++) {
		p = strchr(p, ' ');
		if (p)
			p++;
	}
	if (!p)
		return -1;
	p[strcspn(p, " \n")] = '\0';
	return lpp_parse_u64(p, UINT64_MAX, started);
}

/*
 * The login session of a process, and when it was started: read before and
 * after, so that both belong to one process and not to one that ended and
 * another that got its number.
 */
static int session_of(int32_t pid, uint32_t *session, uint64_t *started)
{
	char path[256], text[32];
	uint64_t v, again;
	long n;

	if (pid <= 0 || start_time(pid, started))
		return -1;
	snprintf(path, sizeof(path), "%s/%d/sessionid", g_conf.proc, (int)pid);
	n = read_small(path, text, sizeof(text));
	if (n <= 0)
		return -1;
	if (text[n - 1] == '\n')
		text[n - 1] = '\0';
	if (lpp_parse_u64(text, SESSION_UNSET, &v) || v == SESSION_UNSET ||
	    start_time(pid, &again) || again != *started)
		return -1;
	*session = (uint32_t)v;
	return 0;
}

void peer_identify(struct peer *p)
{
	p->has_session = !session_of(p->pid, &p->session, &p->started);
}

/* Whether the process that connected is still there and still in the
 * session it was in then.  Its number may belong to another one by now,
 * while the connection was handed on. */
static int still_in_session(const struct peer *p)
{
	uint32_t session;
	uint64_t started;

	return p->has_session && !session_of(p->pid, &session, &started) &&
	       session == p->session && started == p->started;
}

/* --- what is remembered --------------------------------------------------------- */

static struct {
	uint32_t uid, session;
	uint64_t until;		/* 0: free */
} g_grants[MAX_GRANTS];

static unsigned seconds_to(uint64_t until)
{
	uint64_t now = now_ms();

	return until > now ? (unsigned)((until - now + 999) / 1000) : 0;
}

unsigned auth_left(const struct client *c)
{
	unsigned left = seconds_to(c->grant_until);

	if (!c->peer.uid)
		return g_conf.auth_seconds;
	if (left || !still_in_session(&c->peer))
		return left;
	for (size_t i = 0; i < MAX_GRANTS; i++)
		if (g_grants[i].until && g_grants[i].uid == c->peer.uid &&
		    g_grants[i].session == c->peer.session)
			return seconds_to(g_grants[i].until);
	return 0;
}

void auth_grant(struct client *c)
{
	uint64_t until = now_ms() + (uint64_t)g_conf.auth_seconds * 1000;
	size_t at = 0;

	if (!still_in_session(&c->peer)) {
		c->grant_until = until;
		return;
	}
	/* Its own place, else the one that ends (or ended) first. */
	for (size_t i = 0; i < MAX_GRANTS; i++) {
		if (g_grants[i].until && g_grants[i].uid == c->peer.uid &&
		    g_grants[i].session == c->peer.session) {
			at = i;
			break;
		}
		if (g_grants[i].until < g_grants[at].until)
			at = i;
	}
	g_grants[at].uid = c->peer.uid;
	g_grants[at].session = c->peer.session;
	g_grants[at].until = until;
}

/* --- guessing -------------------------------------------------------------------- */

struct tries {
	uint32_t uid;
	unsigned wrong;
	int running;
	uint64_t last;		/* when the last wrong one was given */
};
static struct tries g_tries[MAX_TRIERS], g_all;

static void forget_old(struct tries *t, uint64_t now)
{
	if (t->wrong && now - t->last >= g_conf.lockout_ms)
		t->wrong = 0;
}

static struct tries *tries_of(uint32_t uid)
{
	struct tries *at = NULL;
	uint64_t now = now_ms();

	for (size_t i = 0; i < MAX_TRIERS; i++) {
		struct tries *t = &g_tries[i];

		forget_old(t, now);
		if (t->uid == uid && (t->running || t->wrong))
			return t;
		if (!t->running && !t->wrong && !at)
			at = t;
	}
	/* No place: as many users are guessing at the same time. */
	if (at)
		*at = (struct tries){ .uid = uid };
	return at;
}

const char *auth_may_try(uint32_t uid, char *buf, size_t cap)
{
	struct tries *t = tries_of(uid), *full = NULL;
	uint64_t now = now_ms();

	forget_old(&g_all, now);
	if (!t || t->running || g_all.running >= MAX_CHECKS)
		return "another password is being checked; try again";
	if (t->wrong >= MAX_WRONG)
		full = t;
	else if (g_all.wrong >= MAX_WRONG_ALL)
		full = &g_all;
	if (!full)
		return NULL;
	snprintf(buf, cap, "too many wrong passwords; try again in %u seconds",
		 seconds_to(full->last + g_conf.lockout_ms));
	return buf;
}

void auth_begun(uint32_t uid)
{
	struct tries *t = tries_of(uid);

	if (t)
		t->running++;
	g_all.running++;
}

void auth_ended(uint32_t uid, enum auth_result r)
{
	struct tries *t = tries_of(uid);

	if (g_all.running)
		g_all.running--;
	if (!t)
		return;
	if (t->running)
		t->running--;
	if (r == AUTH_OK) {
		t->wrong = 0;
	} else if (r == AUTH_WRONG) {
		t->wrong++;
		g_all.wrong++;
		t->last = g_all.last = now_ms();
		log_msg(LOG_WARN, "uid %u gave a wrong administrator password",
			(unsigned)uid);
	}
}

/* --- the check ---------------------------------------------------------------------- */

static int answer(int n, const struct pam_message **msg,
		  struct pam_response **resp, void *data)
{
	struct pam_response *r;

	if (n <= 0 || n > 32)
		return PAM_CONV_ERR;
	r = calloc((size_t)n, sizeof(*r));
	if (!r)
		return PAM_BUF_ERR;
	for (int i = 0; i < n; i++) {
		if (msg[i]->msg_style != PAM_PROMPT_ECHO_OFF)
			continue;
		r[i].resp = strdup(data);	/* wiped and freed by PAM */
		if (r[i].resp)
			continue;
		while (i--)
			if (r[i].resp) {
				explicit_bzero(r[i].resp, strlen(r[i].resp));
				free(r[i].resp);
			}
		free(r);
		return PAM_BUF_ERR;
	}
	*resp = r;
	return PAM_SUCCESS;
}

int auth_check(char *password)
{
	struct pam_conv conv = { answer, password };
	pam_handle_t *pamh = NULL;
	int rc = pam_start("likepkgd", "root", &conv, &pamh);

	if (rc != PAM_SUCCESS) {
		explicit_bzero(password, strlen(password));
		return 1;
	}
	pam_fail_delay(pamh, g_conf.fail_delay_ms * 1000);
	rc = pam_authenticate(pamh, 0);
	explicit_bzero(password, strlen(password));
	if (rc == PAM_SUCCESS) {
		rc = pam_acct_mgmt(pamh, 0);
		/* Still root's password, though due for a change. */
		if (rc == PAM_NEW_AUTHTOK_REQD)
			rc = PAM_SUCCESS;
	}
	pam_end(pamh, rc);
	return rc == PAM_SUCCESS ? AUTH_EXIT_OK : AUTH_EXIT_WRONG;
}
