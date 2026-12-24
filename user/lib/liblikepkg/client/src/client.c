/*
 * client.c - the connection to the package service: requests, answers,
 * events
 *
 * There is one way a request is made and answered, the one that never
 * waits; the functions that wait poll() in front of it.  A line is taken out
 * of the buffer before anything is called because of it, so that what is
 * called may use the connection.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "likepkg/client.h"
#include "likepkg/proto.h"
#include "lp_shared.h"

#define CANCEL_LINE "CANCEL\n"
#define OUT_MAX (LPP_LINE_MAX + sizeof(CANCEL_LINE))
#define READS_AT_ONCE 16	/* then others in the program get a turn */
#define TURN_MS 250

struct lpc_client {
	int fd;			/* -1: the connection has ended */
	int depth;		/* inside lpc_process() */
	int doomed;		/* closed from inside of it */
	char *in, *out;
	size_t inlen, outlen, outpos;
	int passfd;		/* goes with the next bytes, or -1 */

	int running, cancellable, cancelled;
	int refreshing;
	struct lpc_result res;
	lpc_done_fn done;
	void *data;

	struct lpc_handlers h;
	char err[1024];
};

/* --- texts ---------------------------------------------------------- */

const char *lpc_strerror(int status)
{
	switch (status) {
	case LPC_EAUTH:
		return "the administrator's password is needed";
	case LPC_EDENIED:
		return "the password is wrong";
	case LPC_EPROTO:
		return "the package service gave an answer that is not "
		       "understood";
	case LPC_ENOSERVICE:
		return "the package service (likepkgd) is not running";
	case LPC_ECLOSED:
		return "the package service ended the connection";
	case LPC_EBUSYNOW:
		return "another request is still running";
	case LPC_EREFUSED:
		return "too many programs are connected to the package "
		       "service";
	}
	return lp_strerror(status);
}

const char *lpc_errmsg(const lpc_client *c)
{
	return c ? c->err : "";
}

static int fail(lpc_client *c, int status, const char *text)
{
	snprintf(c->err, sizeof(c->err), "%s",
		 text && *text ? text : lpc_strerror(status));
	return status;
}

/* --- plans ---------------------------------------------------------- */

void lpc_plan_free(struct lpc_plan *p)
{
	if (!p)
		return;
	for (size_t i = 0; i < p->nops; i++) {
		free((char *)p->ops[i].id);
		free((char *)p->ops[i].name);
		free((char *)p->ops[i].version);
		free((char *)p->ops[i].old_version);
	}
	free(p->ops);
	for (size_t i = 0; i < p->nkept; i++) {
		free((char *)p->kept[i].id);
		free((char *)p->kept[i].name);
		lp_strings_free((struct lp_strings *)p->kept[i].needed_by);
		free((struct lp_strings *)p->kept[i].needed_by);
	}
	free(p->kept);
	free(p);
}

static void result_free(struct lpc_result *r)
{
	lp_package_list_free(&r->packages);
	lp_strings_free(&r->needed_by_ids);
	lp_strings_free(&r->needed_by_names);
	lp_strings_free(&r->files);
	lpc_plan_free(r->plan);
	memset(r, 0, sizeof(*r));
}

/* --- the values of a line ------------------------------------------- */

struct words {
	char *tok[LPP_MAX_TOKENS];
	int n;
};

/* The decoded value of key, in place; NULL when it is missing or bad. */
static char *value(struct words *w, const char *key)
{
	char *v = (char *)lpp_find(w->tok, w->n, 1, key, NULL);

	return v && lpp_decode(v, strlen(v) + 1, v) >= 0 ? v : NULL;
}

static char *copy(struct words *w, const char *key, int *bad)
{
	const char *v = value(w, key);
	char *s = strdup(v ? v : "");

	*bad |= !s;
	return s;
}

static uint64_t number(struct words *w, const char *key)
{
	const char *v = lpp_find(w->tok, w->n, 1, key, NULL);
	uint64_t n;

	return v && !lpp_parse_u64(v, UINT64_MAX, &n) ? n : 0;
}

static int64_t signed_number(struct words *w, const char *key)
{
	const char *v = lpp_find(w->tok, w->n, 1, key, NULL);
	int64_t n;

	return v && !lpp_parse_i64(v, &n) ? n : 0;
}

/* The place of v, one of n words; -1: none of them. */
static int word_of(const char *v, const char *const *words, int n)
{
	for (int i = 0; v && i < n; i++)
		if (!strcmp(v, words[i]))
			return i;
	return -1;
}

/* Room for one more element of an array that grows at powers of two. */
static void *one_more(void *v, size_t n, size_t size)
{
	if (n & (n - 1))
		return v;
	return realloc(v, (n ? n * 2 : 1) * size);
}

/* --- result lines --------------------------------------------------- */

static int on_package(struct lpc_result *r, struct words *w)
{
	static const char *const kinds[] = { "application", "library",
					     "system" };
	static const struct {
		const char *key;
		size_t at;
	} texts[] = {
#define T(name) { #name, offsetof(struct lp_package, name) }
		T(id), T(name), T(version), T(architecture), T(publisher),
		T(summary), T(description), T(category), T(homepage),
		T(license), T(entrypoint), T(desktop_entry), T(icon),
		T(installed_version), T(previous_version),
		T(available_version), T(icon_file), T(icon_cde_file),
		T(screenshot_file),
#undef T
	};
	int kind = word_of(value(w, "kind"), kinds, 3), bad = 0;
	struct lp_package *v, *p;

	if (kind < 0)
		return LPC_EPROTO;
	v = one_more(r->packages.v, r->packages.n, sizeof(*v));
	if (!v)
		return LP_ENOMEM;
	r->packages.v = v;
	p = &v[r->packages.n];
	memset(p, 0, sizeof(*p));
	r->packages.n++;
	for (size_t i = 0; i < LP_COUNT(texts); i++)
		*(char **)((char *)p + texts[i].at) =
			copy(w, texts[i].key, &bad);
	p->kind = (enum lp_kind)kind;
	p->installed_size = number(w, "installed_size");
	p->installed = number(w, "installed") != 0;
	p->is_explicit = number(w, "is_explicit") != 0;
	p->install_date = signed_number(w, "install_date");
	p->available = number(w, "available") != 0;
	p->download_size = number(w, "download_size");
	p->update = number(w, "update") != 0;
	return bad ? LP_ENOMEM : LP_OK;
}

static int on_dep(struct lpc_result *r, struct words *w, int provides)
{
	const char *id = value(w, "id"), *name = value(w, "name");
	const char *version = value(w, "version");
	struct lp_package *p;

	if (!id || !name || !version || !r->packages.n)
		return LPC_EPROTO;
	p = &r->packages.v[r->packages.n - 1];
	if (strcmp(p->id, id))
		return LPC_EPROTO;
	return lp_dep_add(provides ? &p->provides : &p->deps,
			  provides ? &p->nprovides : &p->ndeps, name,
			  version) ? LP_ENOMEM : LP_OK;
}

static int need_plan(struct lpc_result *r)
{
	if (!r->plan)
		r->plan = calloc(1, sizeof(*r->plan));
	return r->plan ? LP_OK : LP_ENOMEM;
}

static int on_op(struct lpc_result *r, struct words *w)
{
	static const char *const kinds[] = { "install", "update", "remove",
					     "rollback", "mark" };
	int kind = word_of(value(w, "kind"), kinds, 5), bad = 0;
	struct lp_op *v, *o;

	if (kind < 0)
		return LPC_EPROTO;
	if (need_plan(r))
		return LP_ENOMEM;
	v = one_more(r->plan->ops, r->plan->nops, sizeof(*v));
	if (!v)
		return LP_ENOMEM;
	r->plan->ops = v;
	o = &v[r->plan->nops++];
	memset(o, 0, sizeof(*o));
	o->kind = (enum lp_op_kind)kind;
	o->id = copy(w, "id", &bad);
	o->name = copy(w, "name", &bad);
	o->version = copy(w, "version", &bad);
	o->old_version = copy(w, "old", &bad);
	o->automatic = number(w, "automatic") != 0;
	o->download_size = number(w, "download");
	o->size_change = signed_number(w, "change");
	return bad ? LP_ENOMEM : LP_OK;
}

static int on_kept(struct lpc_result *r, struct words *w)
{
	struct lp_strings *by;
	struct lp_kept *v, *k;
	char *names = value(w, "by");
	int bad = 0;

	if (!names)
		return LPC_EPROTO;
	if (need_plan(r))
		return LP_ENOMEM;
	v = one_more(r->plan->kept, r->plan->nkept, sizeof(*v));
	if (!v)
		return LP_ENOMEM;
	r->plan->kept = v;
	by = calloc(1, sizeof(*by));
	if (!by)
		return LP_ENOMEM;
	k = &v[r->plan->nkept++];
	k->id = copy(w, "id", &bad);
	k->name = copy(w, "name", &bad);
	k->needed_by = by;
	while (*names) {
		size_t n = strcspn(names, "\n");
		int more = names[n] != '\0';

		names[n] = '\0';
		bad |= lp_strings_add(by, names) != 0;
		names += n + (size_t)more;
	}
	return bad ? LP_ENOMEM : LP_OK;
}

static int on_progress(lpc_client *c, struct words *w)
{
	static const char *const phases[] = { "download", "check", "unpack",
					      "commit", "finish" };
	int phase = word_of(value(w, "phase"), phases, 5);
	struct lp_progress p;

	if (phase < 0)
		return LPC_EPROTO;
	p.phase = (enum lp_phase)phase;
	p.id = value(w, "id");
	p.name = value(w, "name");
	p.done = number(w, "done");
	p.total = number(w, "total");
	if (!p.id || !p.name)
		return LPC_EPROTO;
	if (c->h.progress)
		c->h.progress(c->h.data, &p);
	return LP_OK;
}

static int on_result(lpc_client *c, struct words *w)
{
	struct lpc_result *r = &c->res;
	const char *word = w->tok[0], *a, *b;

	if (!strcmp(word, "PACKAGE"))
		return on_package(r, w);
	if (!strcmp(word, "DEP") || !strcmp(word, "PROVIDES"))
		return on_dep(r, w, *word == 'P');
	if (!strcmp(word, "OP"))
		return on_op(r, w);
	if (!strcmp(word, "KEPT"))
		return on_kept(r, w);
	if (!strcmp(word, "PROGRESS"))
		return on_progress(c, w);
	if (!strcmp(word, "NEEDEDBY")) {
		a = value(w, "id");
		b = value(w, "name");
		if (!a || !b)
			return LPC_EPROTO;
		return lp_strings_add(&r->needed_by_ids, a) ||
		       lp_strings_add(&r->needed_by_names, b) ? LP_ENOMEM :
								LP_OK;
	}
	if (!strcmp(word, "FILE")) {
		a = value(w, "path");
		if (!a)
			return LPC_EPROTO;
		return lp_strings_add(&r->files, a) ? LP_ENOMEM : LP_OK;
	}
	return LPC_EPROTO;
}

/* --- the end of a request ------------------------------------------- */

static void finish(lpc_client *c, int status, const char *text)
{
	struct lpc_result r = c->res;
	lpc_done_fn done = c->done;
	char message[sizeof(c->err)];
	void *data = c->data;

	memset(&c->res, 0, sizeof(c->res));
	c->running = 0;
	c->done = NULL;
	r.status = status;
	if (status)
		fail(c, status, text);
	if (status && r.plan) {
		lpc_plan_free(r.plan);
		r.plan = NULL;
	}
	/* Not c->err: the next request may be made from inside of done. */
	snprintf(message, sizeof(message), "%s", status ? c->err : "");
	r.message = message;
	if (done && !c->doomed)
		done(c, &r, data);
	result_free(&r);
}

/* The connection is of no use any more. */
static int broken(lpc_client *c, int status, const char *text)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
	if (c->passfd >= 0)
		close(c->passfd);
	c->passfd = -1;
	explicit_bzero(c->out, OUT_MAX);
	c->outlen = c->outpos = 0;
	if (c->running)
		finish(c, status, text);
	else
		fail(c, status, text);
	return status;
}

static void on_ok(lpc_client *c, struct words *w)
{
	struct lpc_result *r = &c->res;

	if (lpp_find(w->tok, w->n, 1, "plan", NULL)) {
		if (need_plan(r)) {
			finish(c, LP_ENOMEM, NULL);
			return;
		}
		r->plan->number = number(w, "plan");
		r->plan->download_size = number(w, "download");
		r->plan->size_change = signed_number(w, "change");
	}
	r->state.busy = number(w, "busy") != 0;
	r->state.authorized = (unsigned)(number(w, "authorized") +
					 number(w, "seconds"));
	r->state.index_time = signed_number(w, c->refreshing ? "time" :
							       "index");
	finish(c, LP_OK, NULL);
}

static void on_err(lpc_client *c, struct words *w)
{
	const char *name = w->n > 1 ? w->tok[1] : "";
	char *text = w->n > 2 ? w->tok[2] : NULL;
	int status = !strcmp(name, "EAUTH") ? LPC_EAUTH :
		     !strcmp(name, "EDENIED") ? LPC_EDENIED :
		     !strcmp(name, "EPROTO") ? LPC_EPROTO :
					       lp_status_from_name(name);

	if (text && lpp_decode(text, strlen(text) + 1, text) < 0)
		text = NULL;
	if (!status)		/* "ERR OK" */
		status = LPC_EPROTO;
	for (char *p = text; p && *p; p++)
		if ((unsigned char)*p < 0x20 || *p == 0x7f)
			*p = ' ';
	finish(c, status, text);
}

/* One line, without its '\n'. */
static int on_line(lpc_client *c, char *line)
{
	struct words w;
	const char *word;
	int r;

	w.n = lpp_split(line, w.tok, LPP_MAX_TOKENS);
	if (w.n <= 0)
		return broken(c, LPC_EPROTO, NULL);
	word = w.tok[0];
	if (!strcmp(word, "EVENT") && w.n >= 2) {
		int changed = !strcmp(w.tok[1], "changed");

		if (c->h.event && (changed || !strcmp(w.tok[1], "index")))
			c->h.event(c->h.data, changed ? LPC_EVENT_CHANGED :
							LPC_EVENT_INDEX);
		return LP_OK;
	}
	if (!strcmp(word, "WARNING")) {
		const char *text = value(&w, "text");

		if (text && c->h.warning)
			c->h.warning(c->h.data, text);
		return LP_OK;
	}
	/* An answer to nothing: refused before anything was asked, or the
	 * two do not understand each other. */
	if (!c->running)
		return broken(c, LPC_EPROTO, NULL);
	if (!strcmp(word, "OK")) {
		on_ok(c, &w);
	} else if (!strcmp(word, "ERR")) {
		on_err(c, &w);
	} else {
		r = on_result(c, &w);
		if (r)
			return broken(c, r, NULL);
	}
	return LP_OK;
}

/* --- the socket ----------------------------------------------------- */

static void flush_out(lpc_client *c)
{
	while (c->fd >= 0 && c->outpos < c->outlen) {
		union {
			struct cmsghdr h;
			char space[CMSG_SPACE(sizeof(int))];
		} ctl;
		struct iovec iov = { c->out + c->outpos,
				     c->outlen - c->outpos };
		struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
		ssize_t n;

		if (c->passfd >= 0) {
			struct cmsghdr *h;

			memset(&ctl, 0, sizeof(ctl));
			m.msg_control = ctl.space;
			m.msg_controllen = sizeof(ctl.space);
			h = CMSG_FIRSTHDR(&m);
			h->cmsg_level = SOL_SOCKET;
			h->cmsg_type = SCM_RIGHTS;
			h->cmsg_len = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(h), &c->passfd, sizeof(int));
		}
		n = sendmsg(c->fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n < 0)	/* why, is still to be read */
			n = (ssize_t)(c->outlen - c->outpos);
		if (c->passfd >= 0)
			close(c->passfd);
		c->passfd = -1;
		/* It may have been the password. */
		explicit_bzero(c->out + c->outpos, (size_t)n);
		c->outpos += (size_t)n;
	}
	c->outlen = c->outpos = 0;
}

int lpc_fd(const lpc_client *c)
{
	return c->fd;
}

short lpc_poll_events(const lpc_client *c)
{
	return (short)(POLLIN | (c->outpos < c->outlen ? POLLOUT : 0));
}

int lpc_is_running(const lpc_client *c)
{
	return c->running;
}

/* Handle the lines that are here. */
static int lines(lpc_client *c)
{
	char *nl;

	while (c->fd >= 0 && (nl = memchr(c->in, '\n', c->inlen))) {
		size_t len = (size_t)(nl - c->in);
		char *line = malloc(len + 1);
		int r;

		if (!line)
			return broken(c, LP_ENOMEM, NULL);
		memcpy(line, c->in, len);
		line[len] = '\0';
		c->inlen -= len + 1;
		memmove(c->in, nl + 1, c->inlen);
		r = memchr(line, '\0', len) ? broken(c, LPC_EPROTO, NULL) :
					      on_line(c, line);
		free(line);
		if (r)
			return r;
	}
	if (c->fd >= 0 && c->inlen == LPP_LINE_MAX)
		return broken(c, LPC_EPROTO, NULL);
	return LP_OK;
}

static int process(lpc_client *c)
{
	int r = LP_OK;

	flush_out(c);
	for (int i = 0; i < READS_AT_ONCE && c->fd >= 0 && !r; i++) {
		ssize_t n = recv(c->fd, c->in + c->inlen,
				 LPP_LINE_MAX - c->inlen, MSG_DONTWAIT);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		if (n <= 0)
			return broken(c, LPC_ECLOSED, NULL);
		c->inlen += (size_t)n;
		r = lines(c);
	}
	return r ? r : c->fd < 0 ? LPC_ECLOSED : LP_OK;
}

static void destroy(lpc_client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	if (c->passfd >= 0)
		close(c->passfd);
	if (c->out)
		explicit_bzero(c->out, OUT_MAX);
	free(c->in);
	free(c->out);
	result_free(&c->res);
	free(c);
}

int lpc_process(lpc_client *c)
{
	int r;

	c->depth++;
	r = process(c);
	if (--c->depth || !c->doomed)
		return r;
	destroy(c);
	return LPC_ECLOSED;
}

void lpc_close(lpc_client *c)
{
	if (!c)
		return;
	if (!c->depth) {
		destroy(c);
		return;
	}
	/* Called from inside lpc_process(), which tidies up. */
	c->doomed = 1;
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
}

/* --- making requests ------------------------------------------------ */

static int begin(lpc_client *c, struct lpp_line *l, const char *word)
{
	if (c->fd < 0)
		return fail(c, LPC_ECLOSED, NULL);
	if (c->running)
		return fail(c, LPC_EBUSYNOW, NULL);
	/* All of an earlier one is out: it has been answered. */
	c->outlen = c->outpos = 0;
	lpp_begin(l, c->out, word);
	return LP_OK;
}

static int submit(lpc_client *c, struct lpp_line *l, lpc_done_fn done,
		  void *data)
{
	long n = lpp_end(l);

	if (n < 0) {
		explicit_bzero(c->out, OUT_MAX);
		return fail(c, LP_EINVAL, "the request is too long");
	}
	c->outlen = (size_t)n;
	c->done = done;
	c->data = data;
	c->running = 1;
	c->cancellable = c->cancelled = c->refreshing = 0;
	c->err[0] = '\0';
	flush_out(c);
	return LP_OK;
}

static void put_flag(struct lpp_line *l, const char *key, int on)
{
	if (on)
		lpp_kv_u64(l, key, 1);
}

int lpc_start_list(lpc_client *c, const char *text, unsigned what,
		   lpc_done_fn done, void *data)
{
	struct lpp_line l;
	char list[40] = "";
	int r = begin(c, &l, text ? "SEARCH" : "LIST");

	if (r)
		return r;
	if (what & LP_LIST_INSTALLED)
		strcat(list, ",installed");
	if (what & LP_LIST_AVAILABLE)
		strcat(list, ",available");
	if (what & LP_LIST_UPDATES)
		strcat(list, ",updates");
	if (text)
		lpp_kv(&l, "text", text);
	lpp_kv(&l, "what", list[0] ? list + 1 : "");
	put_flag(&l, "libraries", !!(what & LP_LIST_LIBRARIES));
	put_flag(&l, "system", !!(what & LP_LIST_SYSTEM));
	return submit(c, &l, done, data);
}

static int start_id(lpc_client *c, const char *word, const char *id,
		    lpc_done_fn done, void *data)
{
	struct lpp_line l;
	int r = begin(c, &l, word);

	if (r)
		return r;
	lpp_kv(&l, "id", id);
	return submit(c, &l, done, data);
}

int lpc_start_info(lpc_client *c, const char *id, lpc_done_fn done,
		   void *data)
{
	return start_id(c, "INFO", id, done, data);
}

int lpc_start_files(lpc_client *c, const char *id, lpc_done_fn done,
		    void *data)
{
	return start_id(c, "FILES", id, done, data);
}

int lpc_start_plan(lpc_client *c, enum lpc_operation op,
		   const char *const *ids, size_t n, unsigned flags,
		   lpc_done_fn done, void *data)
{
	static const char *const ops[] = { "install", "update", "remove",
					   "rollback", "autoremove" };
	struct lpp_line l;
	int r = begin(c, &l, "PLAN");

	if (r)
		return r;
	/* The word, the operation and three flags are words, too. */
	if (n > LPP_MAX_TOKENS - 5)
		return fail(c, LP_EINVAL, "too many packages at once");
	lpp_kv(&l, "op", ops[op]);
	for (size_t i = 0; i < n; i++)
		lpp_kv(&l, "id", ids[i]);
	put_flag(&l, "keep", !!(flags & LP_KEEP_DEPENDENCIES));
	put_flag(&l, "reinstall", !!(flags & LP_REINSTALL));
	put_flag(&l, "force", !!(flags & LP_FORCE_RUNNING));
	return submit(c, &l, done, data);
}

int lpc_start_plan_file(lpc_client *c, int fd, unsigned flags,
			lpc_done_fn done, void *data)
{
	struct lpp_line l;
	int r = begin(c, &l, "PLANFILE");

	if (r)
		return r;
	put_flag(&l, "reinstall", !!(flags & LP_REINSTALL));
	c->passfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (c->passfd < 0)
		return fail(c, LP_EINVAL, strerror(errno));
	return submit(c, &l, done, data);
}

int lpc_start_auth(lpc_client *c, const char *password, lpc_done_fn done,
		   void *data)
{
	struct lpp_line l;
	int r = begin(c, &l, "AUTH");

	if (r)
		return r;
	lpp_kv(&l, "password", password);
	return submit(c, &l, done, data);
}

int lpc_start_commit(lpc_client *c, const struct lpc_plan *plan,
		     lpc_done_fn done, void *data)
{
	struct lpp_line l;
	int r = begin(c, &l, "COMMIT");

	if (r)
		return r;
	lpp_kv_u64(&l, "plan", plan->number);
	r = submit(c, &l, done, data);
	c->cancellable = !r;
	return r;
}

static int start_word(lpc_client *c, const char *word, lpc_done_fn done,
		      void *data)
{
	struct lpp_line l;
	int r = begin(c, &l, word);

	return r ? r : submit(c, &l, done, data);
}

int lpc_start_refresh(lpc_client *c, lpc_done_fn done, void *data)
{
	int r = start_word(c, "REFRESH", done, data);

	if (!r)
		c->cancellable = c->refreshing = 1;
	return r;
}

int lpc_start_get_state(lpc_client *c, lpc_done_fn done, void *data)
{
	return start_word(c, "STATUS", done, data);
}

int lpc_start_subscribe(lpc_client *c, lpc_done_fn done, void *data)
{
	return start_word(c, "SUBSCRIBE", done, data);
}

void lpc_cancel(lpc_client *c)
{
	size_t n = sizeof(CANCEL_LINE) - 1;

	if (c->fd < 0 || !c->running || !c->cancellable || c->cancelled)
		return;
	c->cancelled = 1;
	if (c->outpos == c->outlen)
		c->outpos = c->outlen = 0;
	memcpy(c->out + c->outlen, CANCEL_LINE, n);
	c->outlen += n;
	flush_out(c);
}

void lpc_set_handlers(lpc_client *c, const struct lpc_handlers *h)
{
	c->h = *h;
}

/* --- waiting -------------------------------------------------------- */

struct wait {
	int over;
	struct lpc_result r;
};

static void on_done(lpc_client *c, struct lpc_result *r, void *data)
{
	struct wait *w = data;

	(void)c;
	w->over = 1;
	w->r = *r;
	memset(r, 0, sizeof(*r));
}

/* started: what lpc_start_...() returned. */
static int wait_for(lpc_client *c, struct wait *w, int started)
{
	if (started)
		return started;
	while (!w->over) {
		struct pollfd p = { c->fd, lpc_poll_events(c), 0 };

		if (poll(&p, 1, TURN_MS) < 0 && errno != EINTR &&
		    errno != EAGAIN)
			broken(c, LP_EIO, strerror(errno));
		if (!w->over && c->h.cancel && c->h.cancel(c->h.data))
			lpc_cancel(c);
		if (!w->over)
			lpc_process(c);
	}
	return w->r.status;
}

int lpc_list(lpc_client *c, const char *text, unsigned what,
	     struct lp_package_list *out)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_list(c, text, what, on_done, &w));

	memset(out, 0, sizeof(*out));
	if (!r) {
		*out = w.r.packages;
		memset(&w.r.packages, 0, sizeof(w.r.packages));
	}
	result_free(&w.r);
	return r;
}

/* Take the one package out of an answer; one without an id when there is
 * none. */
static void take_package(struct lpc_result *r, struct lp_package *out)
{
	memset(out, 0, sizeof(*out));
	if (r->packages.n) {
		*out = r->packages.v[0];
		memset(&r->packages.v[0], 0, sizeof(*out));
	}
}

static void take_strings(struct lp_strings *s, struct lp_strings *out)
{
	if (!out)
		return;
	*out = *s;
	memset(s, 0, sizeof(*s));
}

int lpc_info(lpc_client *c, const char *id, struct lp_package *out,
	     struct lp_strings *needed_by_ids,
	     struct lp_strings *needed_by_names)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_info(c, id, on_done, &w));

	if (!r && !w.r.packages.n)
		r = fail(c, LPC_EPROTO, NULL);
	if (r)
		result_free(&w.r);
	take_package(&w.r, out);
	take_strings(&w.r.needed_by_ids, needed_by_ids);
	take_strings(&w.r.needed_by_names, needed_by_names);
	result_free(&w.r);
	return r;
}

int lpc_files(lpc_client *c, const char *id, struct lp_strings *out)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_files(c, id, on_done, &w));

	if (r)
		result_free(&w.r);
	take_strings(&w.r.files, out);
	result_free(&w.r);
	return r;
}

static int take_plan(lpc_client *c, struct wait *w, int r,
		     struct lpc_plan **out)
{
	*out = NULL;
	if (!r && !w->r.plan)
		r = fail(c, LPC_EPROTO, NULL);
	if (!r) {
		*out = w->r.plan;
		w->r.plan = NULL;
	}
	result_free(&w->r);
	return r;
}

int lpc_plan(lpc_client *c, enum lpc_operation op, const char *const *ids,
	     size_t n, unsigned flags, struct lpc_plan **out)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_plan(c, op, ids, n, flags, on_done,
					       &w));

	return take_plan(c, &w, r, out);
}

int lpc_plan_file(lpc_client *c, int fd, unsigned flags,
		  struct lp_package *package, struct lpc_plan **out)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_plan_file(c, fd, flags, on_done,
						    &w));

	if (package)
		take_package(&w.r, package);
	return take_plan(c, &w, r, out);
}

/* For requests whose answer is only yes or no. */
static int plain(lpc_client *c, struct wait *w, int started)
{
	int r = wait_for(c, w, started);

	result_free(&w->r);
	return r;
}

int lpc_auth(lpc_client *c, const char *password)
{
	struct wait w = { 0 };

	return plain(c, &w, lpc_start_auth(c, password, on_done, &w));
}

int lpc_commit(lpc_client *c, const struct lpc_plan *plan)
{
	struct wait w = { 0 };

	return plain(c, &w, lpc_start_commit(c, plan, on_done, &w));
}

int lpc_refresh(lpc_client *c)
{
	struct wait w = { 0 };

	return plain(c, &w, lpc_start_refresh(c, on_done, &w));
}

int lpc_subscribe(lpc_client *c)
{
	struct wait w = { 0 };

	return plain(c, &w, lpc_start_subscribe(c, on_done, &w));
}

int lpc_get_state(lpc_client *c, struct lpc_state *out)
{
	struct wait w = { 0 };
	int r = wait_for(c, &w, lpc_start_get_state(c, on_done, &w));

	*out = w.r.state;
	result_free(&w.r);
	return r;
}

/* --- connecting ----------------------------------------------------- */

static int dial(void)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	const char *path = LPP_SOCKET_PATH;
	int fd;

#ifdef LPC_TEST
	if (getenv("LIKEPKG_TEST_SOCKET"))
		path = getenv("LIKEPKG_TEST_SOCKET");
#endif
	if (strlen(path) >= sizeof(sa.sun_path))
		return -1;
	strcpy(sa.sun_path, path);
	for (;;) {
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
#ifdef LPC_TEST
		if (getenv("LIKEPKG_TEST_PEER")) {	/* "<uid>.<pid>" */
			struct sockaddr_un me = { .sun_family = AF_UNIX };
			static int count;
			int n = snprintf(me.sun_path + 1,
					 sizeof(me.sun_path) - 1,
					 "lpd-test.%s.%d-%d",
					 getenv("LIKEPKG_TEST_PEER"),
					 (int)getpid(), count++);

			if (bind(fd, (struct sockaddr *)&me,
				 (socklen_t)(offsetof(struct sockaddr_un,
						      sun_path) + 1 +
					     (size_t)n)))
				perror("LIKEPKG_TEST_PEER");
		}
#endif
		if (!connect(fd, (struct sockaddr *)&sa, sizeof(sa)))
			return fd;
		close(fd);
		if (errno != EINTR)
			return -1;
	}
}

int lpc_open(lpc_client **out)
{
	lpc_client *c = calloc(1, sizeof(*c));
	struct wait w = { 0 };
	struct lpp_line l;
	int r;

	*out = NULL;
	if (!c)
		return LP_ENOMEM;
	c->fd = c->passfd = -1;
	c->in = malloc(LPP_LINE_MAX);
	c->out = malloc(OUT_MAX);
	if (!c->in || !c->out) {
		destroy(c);
		return LP_ENOMEM;
	}
	c->fd = dial();
	if (c->fd < 0) {
		destroy(c);
		return LPC_ENOSERVICE;
	}
	lpp_begin(&l, c->out, "HELLO");
	lpp_word(&l, "1");
	r = plain(c, &w, submit(c, &l, on_done, &w));
	if (r) {
		destroy(c);
		return r == LP_ELOCKED ? LPC_EREFUSED : r;
	}
	*out = c;
	return LP_OK;
}
