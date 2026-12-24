/*
 * likepkgd.h - what the parts of the package service share
 *
 * The service itself (one process, one poll loop, no threads) never opens a
 * package, the database or the network: it knows who is connected, who gave
 * the administrator's password, and which requests are allowed.  Every
 * request that needs the package engine is carried out by a process of its
 * own, forked for it:
 *
 * - nothing a request does, however long, holds up the others;
 * - an engine context, and the plan made in it, belongs to one thread by
 *   rule; here it belongs to one process, and a plan lives exactly as long
 *   as the process that made it: that process executes what was shown, and
 *   its copy of a package file is gone when it ends;
 * - the engine starts programs and children that change their user, which a
 *   process with threads cannot do safely;
 * - a package that crashes the code reading it ends one request, not the
 *   service, and a commit goes on when the service ends.
 *
 * Between those processes the engine's own locks decide, as they do between
 * the service and root's likepkg command.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEPKGD_H
#define LIKEPKGD_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "likepkg/likepkg.h"
#include "likepkg/proto.h"

#define LPD_MAX_CLIENTS 64
#define LPD_MAX_PER_UID 8
#define LPD_MAX_JOBS 160
#define LPD_MAX_JOBS_PER_UID 24
/* Output waiting for a client: above HIGH a query pauses and progress is
 * left out, MAX is never reached by a client that is served this way. */
#define LPD_OUT_HIGH (2 * LPP_LINE_MAX)
#define LPD_OUT_MAX (5 * LPP_LINE_MAX)
#define LPD_LINES_PER_ROUND 8

/* Status words that are not the engine's. */
#define LPD_EAUTH "EAUTH"
#define LPD_EDENIED "EDENIED"
#define LPD_EPROTO "EPROTO"

struct lpd_config {
	const char *root;	/* the system worked on; NULL: this one */
	const char *socket;
	const char *proc;
	unsigned auth_seconds;
	unsigned stall_ms;	/* a client that takes no byte for so long */
	unsigned fail_delay_ms;	/* after a wrong password */
	unsigned lockout_ms;	/* after too many wrong ones */
	uint64_t reserve;	/* bytes left free beside a package's copy */
	const char *hold;	/* tests only: where a commit waits */
};
extern struct lpd_config g_conf;

/* --- util.c --------------------------------------------------------------- */

enum { LOG_ERR, LOG_WARN, LOG_INFO, LOG_DEBUG };
extern int g_log_level;
/* One line to stderr, free of control characters. */
void log_msg(int level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
uint64_t now_ms(void);	/* monotonic */
/* Read a small file; the length, or -1.  NUL-terminated. */
long read_small(const char *path, char *buf, size_t cap);
int set_nonblock(int fd);
#ifdef LIKEPKGD_TEST
void test_config(void);
int test_peer(int fd, uint32_t *uid, int32_t *pid);
#endif

/* --- request.c: one line of a client, taken apart -------------------------- */

enum verb {
	V_HELLO, V_LIST, V_SEARCH, V_INFO, V_FILES, V_PLAN, V_PLANFILE,
	V_AUTH, V_COMMIT, V_CANCEL, V_REFRESH, V_STATUS, V_SUBSCRIBE
};
enum plan_op { P_INSTALL, P_UPDATE, P_REMOVE, P_ROLLBACK, P_AUTOREMOVE };

struct request {
	enum verb verb;
	unsigned what;		/* enum lp_list_what */
	const char *text;	/* SEARCH */
	const char *id;		/* INFO, FILES */
	enum plan_op op;
	unsigned flags;		/* enum lp_plan_flags */
	const char *ids[LPP_MAX_TOKENS];
	size_t nids;
	char *password;		/* AUTH: decoded, inside the line */
	uint64_t plan;		/* COMMIT */
	/* set by the service for the process that carries it out */
	int fd;			/* PLANFILE: the package file */
	uint32_t uid;
	int busy;
	unsigned authorized;
};
/* Take a line without its '\n' apart, in place.  NULL, or why it is no
 * request. */
const char *request_parse(char *line, struct request *rq);

/* --- auth.c: who may change something --------------------------------------- */

struct peer {
	uint32_t uid;
	int32_t pid;
	/* the login session of the process that connected */
	int has_session;
	uint32_t session;
	uint64_t started;	/* tells a process from a later one with
				 * the same pid */
};
void peer_identify(struct peer *p);

struct client;
/* Seconds the caller may still change something; 0: a password is needed. */
unsigned auth_left(const struct client *c);
void auth_grant(struct client *c);
/* Whether a password may be tried now; else the text for the user. */
const char *auth_may_try(uint32_t uid, char *buf, size_t cap);
void auth_begun(uint32_t uid);
enum auth_result { AUTH_OK, AUTH_WRONG, AUTH_BROKEN };
void auth_ended(uint32_t uid, enum auth_result r);
/* In a process of its own: ask PAM; its exit status. */
int auth_check(char *password);
#define AUTH_EXIT_OK 77		/* nothing that ends by accident says this */
#define AUTH_EXIT_WRONG 78

/* --- clients.c -------------------------------------------------------------- */

struct job;

struct client {
	struct client *next;
	int fd;
	struct peer peer;
	uint64_t grant_until;	/* a caller without a login session */
	int dead;		/* to be closed at once */
	int fatal;		/* to be closed once everything is written */
	int eof;		/* sends nothing more */
	int subscribed, tell_changed, tell_index;
	char *in;		/* LPP_LINE_MAX bytes */
	size_t inlen;
	int infd;		/* a descriptor that came, or -1 */
	char *out;
	size_t outlen, outcap;
	uint64_t out_moved;	/* when the client last took something */
	struct job *job;	/* carries out its request, or NULL */
	struct job *plan;	/* holds its plan, or NULL */
};
extern struct client *g_clients;

int clients_listen(const char *path);
void clients_accept(int lfd);
void client_read(struct client *c);
void client_process(struct client *c);
int client_has_line(const struct client *c);
int client_wants_input(const struct client *c);
void client_flush(struct client *c);
void client_send(struct client *c, const char *data, size_t n);
void client_err(struct client *c, const char *status, const char *text);
void clients_event(int changed, int index);
/* When the next silent client is given up, in ms from now; -1: none. */
int clients_timeout(uint64_t now);
void clients_reap(uint64_t now);
void clients_close_all(void);
/* In a new process: drop what belongs to the clients, passwords too; of keep
 * (may be NULL) the line stays that its request points into. */
void clients_forget(struct client *keep);

/* --- jobs.c: the processes that carry out requests ---------------------------- */

enum job_kind { JOB_QUERY, JOB_PLAN, JOB_REFRESH, JOB_AUTH, JOB_RECOVER };
enum job_state {
	JOB_RUNNING,
	JOB_READY,		/* a plan is made and waits */
	JOB_COMMITTING,
	JOB_ENDING		/* nobody wants it any more */
};

struct job {
	struct job *next;
	struct client *client;	/* who waits for it, or NULL */
	enum job_kind kind;
	enum job_state state;
	uint32_t uid;
	pid_t pid;
	int fd;
	int has_file;		/* keeps a copy of a package file */
	int answered;		/* its last line has come */
	int cancelled;		/* it was told so */
	uint64_t plan;		/* the number of its plan */
	uint64_t kill_at;	/* 0, or when it is ended by force */
	char *in;		/* LPP_LINE_MAX bytes */
	size_t inlen;
};
extern struct job *g_jobs;

/* 0, or -1 after the client was told why not. */
int job_start(struct client *c, enum job_kind kind, struct request *rq);
void job_commit(struct client *c);
void job_cancel(struct job *j);
/* The client goes, or wants another plan. */
void job_abandon(struct job *j);
int job_wants_input(const struct job *j);
void job_handle(struct job *j);
void jobs_reap(void);
int jobs_timeout(uint64_t now);
void jobs_tick(uint64_t now);
int jobs_busy(void);
int jobs_file_of(uint32_t uid);
void jobs_stop(void);
void recover_soon(uint64_t when);

/* What main sends to a job, one byte each. */
#define TO_JOB_GO 'G'
#define TO_JOB_CANCEL 'C'
#define TO_JOB_QUIT 'X'

/* --- worker.c: in a job's process --------------------------------------------- */

void worker_request(int fd, struct request *rq, uint64_t plan);
int worker_recover(void);	/* the exit status */
#define RECOVER_LOCKED 3

/* --- watch.c: changes made by others ------------------------------------------- */

void watch_open(void);		/* again when it could not before */
int watch_fd(void);
void watch_read(void);
int watch_timeout(uint64_t now);
void watch_tick(uint64_t now);

/* --- main.c --------------------------------------------------------------------- */

extern int g_stopping;

#endif
