/*
 * clients.c - the socket, the connections and their requests (likepkgd)
 *
 * Every connection is non-blocking and known by the credentials the kernel
 * recorded when it was made.  What it sent and what waits for it is
 * bounded; a line that is too long, or a client that takes nothing for a
 * minute, ends the connection.  One request at a time is looked at: while
 * it runs only CANCEL is taken from what follows.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "likepkgd.h"

struct client *g_clients;
static int g_nclients;

/* --- the listening socket ----------------------------------------------------- */

/* The directory of the socket: root's own, so that nobody can put another
 * socket there and be given passwords. */
static int run_dir(const char *path)
{
	char dir[108];
	struct stat st;
	char *s;

	snprintf(dir, sizeof(dir), "%s", path);
	s = strrchr(dir, '/');
	if (!s || s == dir)
		return -1;
	*s = '\0';
	if (mkdir(dir, 0755) && errno != EEXIST) {
		log_msg(LOG_ERR, "%s: %s", dir, strerror(errno));
		return -1;
	}
	if (lstat(dir, &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid != geteuid()) {
		log_msg(LOG_ERR, "%s is not a directory of root's", dir);
		return -1;
	}
	if ((st.st_mode & 07777) != 0755 && chmod(dir, 0755)) {
		log_msg(LOG_ERR, "%s: %s", dir, strerror(errno));
		return -1;
	}
	return 0;
}

int clients_listen(const char *path)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	struct stat st;
	int fd;

	if (strlen(path) >= sizeof(sa.sun_path) || run_dir(path))
		return -1;
	strcpy(sa.sun_path, path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		goto fail;
	if (!lstat(path, &st)) {
		if (S_ISSOCK(st.st_mode) &&
		    !connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
			log_msg(LOG_ERR, "another likepkgd is running");
			close(fd);
			return -1;
		}
		/* A socket that refused a connection does not serve. */
		close(fd);
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0 || (unlink(path) && errno != ENOENT))
			goto fail;
	}
	if (set_nonblock(fd) ||
	    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) ||
	    chmod(path, 0666) || listen(fd, 16))
		goto fail;
	return fd;
fail:
	log_msg(LOG_ERR, "%s: %s", path, strerror(errno));
	if (fd >= 0)
		close(fd);
	return -1;
}

/* Connections of a user, and processes working for ones that are gone. */
static int count_of(uint32_t uid)
{
	int n = 0;

	for (struct client *c = g_clients; c; c = c->next)
		n += !c->dead && c->peer.uid == uid;
	for (struct job *j = g_jobs; j; j = j->next)
		n += !j->client && j->uid == uid && j->state != JOB_ENDING;
	return n;
}

static void refuse(int fd, const char *why)
{
	char buf[256];
	ssize_t w;
	size_t len;

	len = (size_t)snprintf(buf, sizeof(buf), "ERR %s ",
			       lp_status_name(LP_ELOCKED));
	len += lpp_encode(buf + len, sizeof(buf) - len - 1, why, strlen(why));
	buf[len++] = '\n';
	w = send(fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
	(void)w;
	close(fd);
}

void clients_accept(int lfd)
{
	for (int i = 0; i < 16; i++) {
		struct ucred cred = { 0 };
		socklen_t len = sizeof(cred);
		struct client *c;
		int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			return;
		}
		if (set_nonblock(fd) ||
		    getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) ||
		    len < sizeof(cred) || cred.pid <= 0) {
			close(fd);
			continue;
		}
#ifdef LIKEPKGD_TEST
		{
			uint32_t uid;
			int32_t pid;

			if (!test_peer(fd, &uid, &pid)) {
				cred.uid = uid;
				cred.pid = pid;
			}
		}
#endif
		if (g_nclients >= LPD_MAX_CLIENTS ||
		    (cred.uid && count_of(cred.uid) >= LPD_MAX_PER_UID)) {
			refuse(fd, "too many connections to the package "
				   "service");
			continue;
		}
		c = calloc(1, sizeof(*c));
		if (c)
			c->in = malloc(LPP_LINE_MAX);
		if (!c || !c->in) {
			free(c);
			close(fd);
			continue;
		}
		c->fd = fd;
		c->infd = -1;
		c->peer.uid = cred.uid;
		c->peer.pid = cred.pid;
		peer_identify(&c->peer);
		c->next = g_clients;
		g_clients = c;
		g_nclients++;
	}
}

/* --- output -------------------------------------------------------------------- */

void client_send(struct client *c, const char *data, size_t n)
{
	if (c->dead)
		return;
	if (c->outcap - c->outlen < n) {
		size_t cap = c->outcap ? c->outcap : 4096;
		char *p;

		while (cap - c->outlen < n)
			cap *= 2;
		if (cap > LPD_OUT_MAX)
			cap = LPD_OUT_MAX;
		p = cap - c->outlen < n ? NULL : realloc(c->out, cap);
		if (!p) {
			c->dead = 1;
			return;
		}
		c->out = p;
		c->outcap = cap;
	}
	if (!c->outlen)
		c->out_moved = now_ms();
	memcpy(c->out + c->outlen, data, n);
	c->outlen += n;
}

void client_flush(struct client *c)
{
	size_t done = 0;

	while (!c->dead && done < c->outlen) {
		ssize_t n = send(c->fd, c->out + done, c->outlen - done,
				 MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				c->dead = 1;
			break;
		}
		if (!n)
			break;
		done += (size_t)n;
	}
	if (!done)
		return;
	c->out_moved = now_ms();
	c->outlen -= done;
	memmove(c->out, c->out + done, c->outlen);
	if (!c->outlen) {
		free(c->out);
		c->out = NULL;
		c->outcap = 0;
	}
}

static void send_line(struct client *c, struct lpp_line *l)
{
	long n = lpp_end(l);

	if (n > 0)
		client_send(c, l->buf, (size_t)n);
	else
		c->dead = 1;	/* cannot be: they are short */
}

/* One buffer for the lines the service itself makes. */
static char g_line[LPP_LINE_MAX];

void client_err(struct client *c, const char *status, const char *text)
{
	struct lpp_line l;

	lpp_begin(&l, g_line, "ERR");
	lpp_word(&l, status);
	lpp_enc(&l, text);
	send_line(c, &l);
}

static void tell_events(struct client *c)
{
	if (c->job || c->fatal)
		return;		/* only between requests */
	if (c->tell_changed)
		client_send(c, "EVENT changed\n", 14);
	if (c->tell_index)
		client_send(c, "EVENT index\n", 12);
	c->tell_changed = c->tell_index = 0;
}

void clients_event(int changed, int index)
{
	for (struct client *c = g_clients; c; c = c->next)
		if (c->subscribed) {
			c->tell_changed |= changed;
			c->tell_index |= index;
		}
}

/* --- requests --------------------------------------------------------------------- */

/*
 * A package file handed over must be a regular file that the sender may
 * read itself: a descriptor opened for writing only, or for nothing
 * (O_PATH), shows nothing of that.
 */
static const char *check_file(int fd)
{
	int fl = fcntl(fd, F_GETFL);
	struct stat st;

	if (fl < 0 || (fl & O_ACCMODE) == O_WRONLY)
		return "the package file is not open for reading";
#ifdef O_PATH
	if (fl & O_PATH)
		return "the package file is not open for reading";
#endif
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return "not a package file";
	return NULL;
}

static void req_planfile(struct client *c, struct request *rq)
{
	const char *why;

	if (c->infd < 0) {
		client_err(c, LPD_EPROTO, "no package file came with the "
					  "request");
		return;
	}
	why = check_file(c->infd);
	if (why) {
		client_err(c, lp_status_name(LP_EFORMAT), why);
	} else if (jobs_file_of(c->peer.uid)) {
		client_err(c, lp_status_name(LP_ELOCKED),
			   "another package file of yours is open in the "
			   "package installer; close it first");
	} else {
		rq->fd = c->infd;
		job_start(c, JOB_PLAN, rq);
	}
	close(c->infd);
	c->infd = -1;
}

static void req_auth(struct client *c, struct request *rq)
{
	char buf[100];
	const char *why;

	if (!c->peer.uid) {
		struct lpp_line l;

		lpp_begin(&l, g_line, "OK");
		lpp_kv_u64(&l, "seconds", g_conf.auth_seconds);
		send_line(c, &l);
		return;
	}
	why = auth_may_try(c->peer.uid, buf, sizeof(buf));
	if (why)
		client_err(c, lp_status_name(LP_ELOCKED), why);
	else if (!job_start(c, JOB_AUTH, rq))
		auth_begun(c->peer.uid);
}

static void req_commit(struct client *c, struct request *rq)
{
	if (!c->plan || c->plan->plan != rq->plan) {
		client_err(c, lp_status_name(LP_ESTALE),
			   "that plan is not the one shown last");
		return;
	}
	if (!auth_left(c)) {
		client_err(c, LPD_EAUTH,
			   "the administrator's password is needed");
		return;
	}
	job_commit(c);
}

/* line: its '\n' is at line[len].  Taken apart in place; the caller wipes
 * it. */
static void handle(struct client *c, char *line, size_t len)
{
	struct request rq;
	const char *why;

	line[len] = '\0';
	why = memchr(line, '\0', len) ? "malformed request" :
					request_parse(line, &rq);
	if (!why && c->infd >= 0 && rq.verb != V_PLANFILE)
		why = "a file came with a request that takes none";
	if (why) {
		client_err(c, LPD_EPROTO, why);
		if (c->infd >= 0)
			close(c->infd);
		c->infd = -1;
		return;
	}
	if (c->plan && (rq.verb == V_PLAN || rq.verb == V_PLANFILE))
		job_abandon(c->plan);	/* a connection has one */
	switch (rq.verb) {
	case V_HELLO:
		client_send(c, "OK version=1\n", 13);
		break;
	case V_LIST:
	case V_SEARCH:
	case V_INFO:
	case V_FILES:
		job_start(c, JOB_QUERY, &rq);
		break;
	case V_STATUS:
		rq.busy = jobs_busy();
		rq.authorized = auth_left(c);
		job_start(c, JOB_QUERY, &rq);
		break;
	case V_PLAN:
		if ((rq.flags & LP_FORCE_RUNNING) && c->peer.uid)
			client_err(c, lp_status_name(LP_EPERM),
				   "only root may do this while the program "
				   "is running");
		else
			job_start(c, JOB_PLAN, &rq);
		break;
	case V_PLANFILE:
		req_planfile(c, &rq);
		break;
	case V_AUTH:
		req_auth(c, &rq);
		break;
	case V_COMMIT:
		req_commit(c, &rq);
		break;
	case V_REFRESH:
		job_start(c, JOB_REFRESH, &rq);
		break;
	case V_SUBSCRIBE:
		c->subscribed = 1;
		client_send(c, "OK\n", 3);
		break;
	case V_CANCEL:
		/* Nothing runs: it crossed with the answer, which was the
		 * answer to it, too. */
		break;
	}
	explicit_bzero(&rq, sizeof(rq));
}

/* Whether what runs for a client can be cancelled. */
static int can_cancel(const struct client *c)
{
	return c->job && (c->job->state == JOB_COMMITTING ||
			  c->job->kind == JOB_REFRESH);
}

int client_has_line(const struct client *c)
{
	const char *nl = memchr(c->in, '\n', c->inlen);

	if (c->dead || c->fatal || g_stopping || !nl)
		return 0;
	return !c->job || (nl - c->in == 6 && !memcmp(c->in, "CANCEL", 6));
}

void client_process(struct client *c)
{
	for (int i = 0; i < LPD_LINES_PER_ROUND && client_has_line(c); i++) {
		size_t len = (size_t)((char *)memchr(c->in, '\n', c->inlen) -
				      c->in);

		if (!c->job)
			handle(c, c->in, len);
		else if (can_cancel(c))
			job_cancel(c->job);
		c->inlen -= len + 1;
		memmove(c->in, c->in + len + 1, c->inlen);
		/* It may have been a password. */
		explicit_bzero(c->in + c->inlen, len + 1);
	}
	if (!c->dead && !c->fatal && c->inlen == LPP_LINE_MAX &&
	    !memchr(c->in, '\n', c->inlen)) {
		if (c->job)
			c->dead = 1;	/* an answer is still to come */
		else
			client_err(c, LPD_EPROTO, "the request is too long");
		c->fatal = 1;
	}
	/* Nobody waits for the end of this any more. */
	if (c->eof && can_cancel(c))
		job_cancel(c->job);
	tell_events(c);
}

/* --- input --------------------------------------------------------------------------- */

int client_wants_input(const struct client *c)
{
	return !c->dead && !c->fatal && !c->eof && !g_stopping &&
	       c->inlen < LPP_LINE_MAX;
}

/* The descriptors of a message.  One may wait for its request; whatever
 * else came, or came incomplete, is closed and ends the connection. */
static int take_files(struct client *c, struct msghdr *m)
{
	int bad = !!(m->msg_flags & MSG_CTRUNC);

	for (struct cmsghdr *h = CMSG_FIRSTHDR(m); h; h = CMSG_NXTHDR(m, h)) {
		size_t n;

		if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS)
			continue;
		n = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < n; i++) {
			int fd;

			memcpy(&fd, CMSG_DATA(h) + i * sizeof(int),
			       sizeof(int));
			if (c->infd < 0 && !bad) {
				c->infd = fd;
			} else {
				close(fd);
				bad = 1;
			}
		}
	}
	if (bad && c->infd >= 0) {
		close(c->infd);
		c->infd = -1;
	}
	return bad ? -1 : 0;
}

void client_read(struct client *c)
{
	while (client_wants_input(c)) {
		union {
			struct cmsghdr h;
			char space[CMSG_SPACE(8 * sizeof(int))];
		} ctl;
		struct iovec iov = { c->in + c->inlen,
				     LPP_LINE_MAX - c->inlen };
		struct msghdr m = {
			.msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = ctl.space,
			.msg_controllen = sizeof(ctl.space),
		};
		ssize_t n = recvmsg(c->fd, &m, MSG_CMSG_CLOEXEC |
					       MSG_DONTWAIT);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				c->dead = 1;
			return;
		}
		if (take_files(c, &m)) {
			client_err(c, LPD_EPROTO, "more files came than the "
						  "protocol allows");
			explicit_bzero(c->in, LPP_LINE_MAX);
			c->inlen = 0;
			c->fatal = 1;
			return;
		}
		if (!n) {
			c->eof = 1;
			return;
		}
		c->inlen += (size_t)n;
	}
}

/* --- the end --------------------------------------------------------------------------- */

int clients_timeout(uint64_t now)
{
	int left = -1;

	for (struct client *c = g_clients; c; c = c->next) {
		uint64_t end = c->out_moved + g_conf.stall_ms;
		int ms = end > now ? (int)(end - now) : 0;

		if (c->outlen && !c->dead && (left < 0 || ms < left))
			left = ms;
	}
	return left;
}

static void client_free(struct client *c)
{
	close(c->fd);
	if (c->infd >= 0)
		close(c->infd);
	explicit_bzero(c->in, LPP_LINE_MAX);
	free(c->in);
	free(c->out);
	free(c);
}

void clients_reap(uint64_t now)
{
	struct client **pp = &g_clients;

	while (*pp) {
		struct client *c = *pp;

		/* It may have taken something after now was looked up. */
		if (!c->dead && c->outlen &&
		    now >= c->out_moved + g_conf.stall_ms) {
			log_msg(LOG_INFO, "a client of uid %u does not read "
				"its replies; disconnected",
				(unsigned)c->peer.uid);
			c->dead = 1;
		}
		if (!c->outlen &&
		    (c->fatal || (c->eof && !c->job && !client_has_line(c))))
			c->dead = 1;
		if (!c->dead) {
			pp = &c->next;
			continue;
		}
		*pp = c->next;
		if (c->job && c->job != c->plan)
			job_abandon(c->job);
		if (c->plan)
			job_abandon(c->plan);
		client_free(c);
		g_nclients--;
	}
}

void clients_close_all(void)
{
	for (struct client *c = g_clients; c; c = c->next)
		c->dead = 1;
	clients_reap(now_ms());
}

void clients_forget(struct client *keep)
{
	while (g_clients) {
		struct client *c = g_clients;

		g_clients = c->next;
		if (c != keep)
			client_free(c);
	}
	g_nclients = 0;
	/* The list again, with that one only: its line is still read. */
	g_clients = keep;
	if (keep)
		keep->next = NULL;
}
