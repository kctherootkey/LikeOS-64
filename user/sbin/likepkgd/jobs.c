/*
 * jobs.c - the processes that carry out requests (likepkgd)
 *
 * Every job has a stream socket of its own to the service.  It writes the
 * lines the client gets, which are only passed on here; the last one says
 * that the request has ended.  The other way go single bytes: a job that
 * made a plan waits for the word to carry it out, and only here is decided
 * whether that word is given.
 *
 * A job has ended when its socket is closed; nothing else is waited for, so
 * no signal of a child is needed.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "likepkgd.h"

struct job *g_jobs;
static int g_njobs;
static uint64_t g_next_plan;
static uint64_t g_recover_at;	/* 0: nothing to recover */

#define END_GRACE_MS 10000

static void tell(struct job *j, char what)
{
	ssize_t n = send(j->fd, &what, 1, MSG_NOSIGNAL | MSG_DONTWAIT);

	(void)n;		/* gone already: its end is seen soon */
}

/* --- starting ------------------------------------------------------------------ */

/* The new process: keep nothing of the others' connections. */
static void child(int fd, struct client *c, enum job_kind kind,
		  struct request *rq, uint64_t plan)
{
	static const int sigs[] = { SIGTERM, SIGINT, SIGHUP, SIGCHLD };
	struct sigaction sa = { .sa_handler = SIG_DFL };
	long max = sysconf(_SC_OPEN_MAX);

	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);
	if (c && c->infd >= 0 && rq->fd == c->infd)
		c->infd = -1;	/* stays open: it is what is looked at */
	clients_forget(c);
	while (g_jobs) {
		struct job *j = g_jobs;

		g_jobs = j->next;
		free(j->in);
		free(j);
	}
	if (max < 256 || max > 4096)
		max = 4096;
	for (int i = 3; i < max; i++)
		if (i != fd && !(rq && i == rq->fd))
			close(i);
	switch (kind) {
	case JOB_AUTH:
		exit(auth_check(rq->password));
	case JOB_RECOVER:
		exit(worker_recover());
	default:
		worker_request(fd, rq, plan);
		exit(0);
	}
}

int job_start(struct client *c, enum job_kind kind, struct request *rq)
{
	uint32_t uid = c ? c->peer.uid : 0;
	struct job *j = NULL;
	int sv[2] = { -1, -1 }, mine = 0;

	for (struct job *k = g_jobs; k; k = k->next)
		mine += k->uid == uid;
	if (c && (g_njobs >= LPD_MAX_JOBS ||
		  (uid && mine >= LPD_MAX_JOBS_PER_UID))) {
		client_err(c, lp_status_name(LP_ELOCKED),
			   "the package service has too much to do; try again");
		return -1;
	}
	j = calloc(1, sizeof(*j));
	if (j)
		j->in = malloc(LPP_LINE_MAX);
	if (!j || !j->in ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) ||
	    set_nonblock(sv[0]))
		goto fail;
	j->kind = kind;
	j->uid = uid;
	j->has_file = rq && rq->fd >= 0;
	if (kind == JOB_PLAN)
		j->plan = ++g_next_plan;
	if (rq)
		rq->uid = uid;
	j->pid = fork();
	if (j->pid < 0)
		goto fail;
	if (!j->pid) {
		uint64_t plan = j->plan;

		close(sv[0]);
		free(j->in);
		free(j);
		child(sv[1], c, kind, rq, plan);
	}
	close(sv[1]);
	j->fd = sv[0];
	j->client = c;
	if (c)
		c->job = j;
	j->next = g_jobs;
	g_jobs = j;
	g_njobs++;
	return 0;
fail:
	log_msg(LOG_ERR, "a request cannot be carried out: %s",
		strerror(errno));
	if (sv[0] >= 0) {
		close(sv[0]);
		close(sv[1]);
	}
	if (j)
		free(j->in);
	free(j);
	if (c)
		client_err(c, lp_status_name(LP_ENOMEM),
			   "the package service cannot start a process");
	return -1;
}

/* --- steering -------------------------------------------------------------------- */

void job_commit(struct client *c)
{
	struct job *j = c->plan;

	j->state = JOB_COMMITTING;
	j->cancelled = 0;
	c->job = j;
	tell(j, TO_JOB_GO);
}

void job_cancel(struct job *j)
{
	if (!j->cancelled)
		tell(j, TO_JOB_CANCEL);
	j->cancelled = 1;
}

static void detach(struct job *j)
{
	if (!j->client)
		return;
	if (j->client->job == j)
		j->client->job = NULL;
	if (j->client->plan == j)
		j->client->plan = NULL;
	j->client = NULL;
}

static void ending(struct job *j)
{
	detach(j);
	j->state = JOB_ENDING;
	j->kill_at = now_ms() + END_GRACE_MS;
}

void job_abandon(struct job *j)
{
	detach(j);
	switch (j->state) {
	case JOB_READY:
		tell(j, TO_JOB_QUIT);
		ending(j);
		break;
	case JOB_COMMITTING:
		/* Cancelled as long as nothing was changed; from then on it
		 * goes on to its end, with nobody to tell. */
		job_cancel(j);
		break;
	case JOB_RUNNING:
		if (j->kind == JOB_REFRESH) {
			job_cancel(j);
		} else if (j->kind == JOB_QUERY || j->kind == JOB_PLAN) {
			/* It changes nothing, and what it copied has no
			 * name and goes with it. */
			kill(j->pid, SIGKILL);
			ending(j);
		}
		/* A password that is being checked counts in any case. */
		break;
	case JOB_ENDING:
		break;
	}
}

int jobs_busy(void)
{
	for (struct job *j = g_jobs; j; j = j->next)
		if (j->state == JOB_COMMITTING ||
		    (j->kind == JOB_REFRESH && j->state == JOB_RUNNING))
			return 1;
	return 0;
}

int jobs_file_of(uint32_t uid)
{
	for (struct job *j = g_jobs; j; j = j->next)
		if (j->has_file && j->uid == uid && j->state != JOB_ENDING)
			return 1;
	return 0;
}

/* --- what a job says ---------------------------------------------------------------- */

static void answered(struct job *j, int ok)
{
	struct client *c = j->client;

	if (c)
		c->job = NULL;
	if (g_stopping) {		/* no plan waits any more */
		tell(j, TO_JOB_QUIT);
		ending(j);
	} else if (c && j->state == JOB_COMMITTING && !ok) {
		j->state = JOB_READY;	/* it may be tried again */
	} else if (c && j->state == JOB_RUNNING && j->kind == JOB_PLAN && ok) {
		j->state = JOB_READY;
		c->plan = j;
	} else {
		if (j->state == JOB_COMMITTING || j->kind == JOB_PLAN)
			tell(j, TO_JOB_QUIT);
		ending(j);
	}
}

static void line(struct job *j, const char *s, size_t n)
{
	int ok = n >= 3 && !memcmp(s, "OK", 2) && (s[2] == ' ' || s[2] == '\n');
	int last = ok || (n >= 4 && !memcmp(s, "ERR ", 4));
	struct client *c = j->client;

	if (j->state != JOB_RUNNING && j->state != JOB_COMMITTING)
		return;		/* nobody asked */
	/* What changes the system is never held up by who watches it. */
	if (c && !c->fatal && (last || c->outlen <= LPD_OUT_HIGH))
		client_send(c, s, n);
	if (last)
		answered(j, ok);
}

int job_wants_input(const struct job *j)
{
	return j->fd >= 0 && !(j->client && j->state == JOB_RUNNING &&
			       j->kind != JOB_REFRESH &&
			       j->client->outlen > LPD_OUT_HIGH);
}

static void auth_done(struct job *j, int st)
{
	enum auth_result r = !WIFEXITED(st) ? AUTH_BROKEN :
		WEXITSTATUS(st) == AUTH_EXIT_OK ? AUTH_OK :
		WEXITSTATUS(st) == AUTH_EXIT_WRONG ? AUTH_WRONG : AUTH_BROKEN;
	struct client *c = j->client;

	auth_ended(j->uid, r);
	if (!c)
		return;
	c->job = NULL;
	if (r == AUTH_OK) {
		struct lpp_line l;
		char *buf = malloc(LPP_LINE_MAX);
		long n;

		auth_grant(c);
		if (!buf) {
			c->dead = 1;
			return;
		}
		lpp_begin(&l, buf, "OK");
		lpp_kv_u64(&l, "seconds", g_conf.auth_seconds);
		n = lpp_end(&l);
		client_send(c, buf, (size_t)n);
		free(buf);
	} else if (r == AUTH_WRONG) {
		client_err(c, LPD_EDENIED, "the password is wrong");
	} else {
		client_err(c, lp_status_name(LP_EIO),
			   "the password could not be checked");
	}
}

/* Its socket is closed: the process has ended, or does so now. */
static void ended(struct job *j)
{
	struct client *c = j->client;
	int st = 0;

	while (waitpid(j->pid, &st, 0) < 0 && errno == EINTR)
		;
	close(j->fd);
	j->fd = -1;
	if (j->kind == JOB_AUTH) {
		auth_done(j, st);
	} else if (j->kind == JOB_RECOVER) {
		if (WIFEXITED(st) && WEXITSTATUS(st) == RECOVER_LOCKED)
			recover_soon(now_ms() + 5000);
	} else if (j->state == JOB_RUNNING || j->state == JOB_COMMITTING) {
		log_msg(LOG_ERR, "a process ended without an answer (%s %d)",
			WIFSIGNALED(st) ? "signal" : "status",
			WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
		if (j->state == JOB_COMMITTING)
			recover_soon(now_ms());
		if (c && !c->fatal)
			client_err(c, lp_status_name(LP_EIO),
				   "the package service could not finish the "
				   "request");
	}
	detach(j);
	watch_open();
}

void job_handle(struct job *j)
{
	while (job_wants_input(j)) {
		ssize_t n = recv(j->fd, j->in + j->inlen,
				 LPP_LINE_MAX - j->inlen, MSG_DONTWAIT);
		size_t at = 0;

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n <= 0) {
			ended(j);
			return;
		}
		j->inlen += (size_t)n;
		for (;;) {
			char *nl = memchr(j->in + at, '\n', j->inlen - at);
			size_t len;

			if (!nl)
				break;
			len = (size_t)(nl - (j->in + at)) + 1;
			line(j, j->in + at, len);
			at += len;
		}
		j->inlen -= at;
		memmove(j->in, j->in + at, j->inlen);
		if (j->inlen == LPP_LINE_MAX) {
			/* No line is that long: it has gone wrong. */
			kill(j->pid, SIGKILL);
			j->inlen = 0;
		}
	}
}

/* --- time ------------------------------------------------------------------------------ */

void recover_soon(uint64_t when)
{
	if (!g_recover_at || when < g_recover_at)
		g_recover_at = when ? when : 1;
}

void jobs_reap(void)
{
	struct job **pp = &g_jobs;

	while (*pp) {
		struct job *j = *pp;

		if (j->fd >= 0) {
			pp = &j->next;
			continue;
		}
		*pp = j->next;
		free(j->in);
		free(j);
		g_njobs--;
	}
}

int jobs_timeout(uint64_t now)
{
	uint64_t at = g_stopping ? 0 : g_recover_at;

	for (struct job *j = g_jobs; j; j = j->next)
		if (j->kill_at && (!at || j->kill_at < at))
			at = j->kill_at;
	return !at ? -1 : at > now ? (int)(at - now) : 0;
}

void jobs_tick(uint64_t now)
{
	int recovering = 0;

	for (struct job *j = g_jobs; j; j = j->next) {
		recovering |= j->kind == JOB_RECOVER;
		if (!j->kill_at || now < j->kill_at)
			continue;
		kill(j->pid, SIGKILL);
		j->kill_at = 0;
	}
	if (g_recover_at && now >= g_recover_at && !g_stopping) {
		g_recover_at = 0;
		if (recovering || job_start(NULL, JOB_RECOVER, NULL))
			g_recover_at = now + 5000;
	}
}

/* The service is to end: what has not begun to change the system does not
 * begin any more, what has is waited for. */
void jobs_stop(void)
{
	for (struct job *j = g_jobs; j; j = j->next) {
		if (j->state == JOB_READY) {
			tell(j, TO_JOB_QUIT);
			ending(j);
		} else if (j->state == JOB_COMMITTING) {
			job_cancel(j);
		} else if (j->state == JOB_RUNNING &&
			   j->kind == JOB_REFRESH) {
			job_cancel(j);
			j->kill_at = now_ms() + END_GRACE_MS;
		} else if (j->state == JOB_RUNNING &&
			   j->kind != JOB_RECOVER) {
			kill(j->pid, SIGKILL);
		}
	}
}
