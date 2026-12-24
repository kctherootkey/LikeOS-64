/*
 * be_service.c - the package service does the work (see backend.h)
 *
 * What everybody may read, and the service has no request for (the owner of
 * a file, comparing installed files, looking into a package file), is
 * answered by the engine here in this process, from the published copy of
 * the database.
 *
 * The administrator's password is asked for on the terminal, only when the
 * service wants it, and is wiped as soon as it was sent.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "backend.h"
#include "likepkg/client.h"

#define MAX_TRIES 3
#define MAX_PASSWORD 512

struct service {
	lpc_client *c;
	struct be_options opt;
	struct backend engine;	/* opened when it is first needed */
	int have_engine;
	char err[1024];

	lp_progress_fn progress;
	void *progress_data;
	int cancel;
};

static volatile sig_atomic_t g_interrupted;

static void on_interrupt(int sig)
{
	(void)sig;
	g_interrupted = 1;
}

static int say(struct service *s, int status, const char *text)
{
	snprintf(s->err, sizeof(s->err), "%s", text);
	return status;
}

/* The status of a call to the client library; its text is kept. */
static int told(struct service *s, int status)
{
	return status ? say(s, status, lpc_errmsg(s->c)) : LP_OK;
}

static const char *s_errmsg(struct backend *be)
{
	struct service *s = be->priv;

	return s ? s->err : lp_strerror(LP_ENOMEM);
}

/* --- the connection --------------------------------------------------------- */

static void s_warning(void *data, const char *text)
{
	struct service *s = data;

	if (s->opt.warn)
		s->opt.warn(s->opt.data, text);
}

static void s_progress(void *data, const struct lp_progress *p)
{
	struct service *s = data;

	if (s->progress && s->progress(s->progress_data, p))
		s->cancel = 1;
}

static int s_cancel(void *data)
{
	struct service *s = data;

	return s->cancel || g_interrupted;
}

static int s_open(struct backend *be, const struct be_options *opt)
{
	struct service *s = calloc(1, sizeof(*s));
	struct lpc_handlers h = {
		.progress = s_progress, .warning = s_warning,
		.cancel = s_cancel, .data = s,
	};
	int r;

	be->priv = s;
	if (!s)
		return LP_ENOMEM;
	s->opt = *opt;
	s->opt.read_only = 1;	/* for the engine */
#ifdef LPC_TEST
	s->opt.root = getenv("LIKEPKG_TEST_ROOT");
#endif
	r = lpc_open(&s->c);
	if (r == LPC_ENOSERVICE)
		return say(s, r, "the package service (likepkgd) is not "
				 "running; without it only root can change "
				 "the installed packages");
	if (r)
		return say(s, r, lpc_strerror(r));
	lpc_set_handlers(s->c, &h);
	return LP_OK;
}

static void s_close(struct backend *be)
{
	struct service *s = be->priv;

	if (!s)
		return;
	if (s->have_engine)
		s->engine.close(&s->engine);
	lpc_close(s->c);
	free(s);
	be->priv = NULL;
}

/* --- questions to the service ------------------------------------------------ */

static int s_list(struct backend *be, const char *text, unsigned what,
		  struct lp_package_list *out)
{
	struct service *s = be->priv;

	return told(s, lpc_list(s->c, text, what, out));
}

static int s_info(struct backend *be, const char *id, struct lp_package *out,
		  struct lp_strings *needed_by)
{
	struct service *s = be->priv;

	return told(s, lpc_info(s->c, id, out, needed_by, NULL));
}

static int s_files(struct backend *be, const char *id, struct lp_strings *out)
{
	struct service *s = be->priv;

	return told(s, lpc_files(s->c, id, out));
}

static int64_t s_index_time(struct backend *be)
{
	struct service *s = be->priv;
	struct lpc_state st;

	return told(s, lpc_get_state(s->c, &st)) ? 0 : st.index_time;
}

/* --- questions to the engine --------------------------------------------------- */

/* The status of a call to the engine; its text is kept. */
static int by_engine(struct service *s, int status)
{
	return status ? say(s, status, s->engine.errmsg(&s->engine)) : LP_OK;
}

static int need_engine(struct service *s)
{
	int r;

	if (s->have_engine)
		return LP_OK;
	backend_engine(&s->engine);
	r = by_engine(s, s->engine.open(&s->engine, &s->opt));
	if (r)
		s->engine.close(&s->engine);
	s->have_engine = !r;
	return r;
}

static int s_file_info(struct backend *be, int fd, struct lp_package *out)
{
	struct service *s = be->priv;
	int r = need_engine(s);

	return r ? r : by_engine(s, s->engine.file_info(&s->engine, fd, out));
}

static int s_owner(struct backend *be, const char *path, char **id)
{
	struct service *s = be->priv;
	int r = need_engine(s);

	return r ? r : by_engine(s, s->engine.owner(&s->engine, path, id));
}

static int s_verify(struct backend *be, const char *id,
		    struct lp_problem_list *out)
{
	struct service *s = be->priv;
	int r = need_engine(s);

	return r ? r : by_engine(s, s->engine.verify(&s->engine, id, out));
}

/* --- plans ------------------------------------------------------------------------ */

static void s_plan_free(struct backend *be, struct be_plan *plan)
{
	(void)be;
	free(plan->ops);
	free(plan->kept);
	lpc_plan_free(plan->priv);
	memset(plan, 0, sizeof(*plan));
}

static int s_plan(struct backend *be, const struct be_request *req,
		  struct be_plan *out)
{
	static const enum lpc_operation ops[] = {
		[BE_INSTALL] = LPC_INSTALL, [BE_UPDATE] = LPC_UPDATE,
		[BE_REMOVE] = LPC_REMOVE, [BE_ROLLBACK] = LPC_ROLLBACK,
		[BE_AUTOREMOVE] = LPC_AUTOREMOVE,
	};
	struct service *s = be->priv;
	struct lpc_plan *p = NULL;
	const char **ids;
	size_t files = 0;
	int r;

	memset(out, 0, sizeof(*out));
	for (size_t i = 0; i < req->n; i++)
		files += req->src[i].fd >= 0;
	if (files && req->n > 1)
		return say(s, LP_EINVAL, "install one package file at a time, "
					 "and nothing else with it");
	if (files) {
		if (req->flags & LP_FORCE_RUNNING)
			return say(s, LP_EPERM,
				   "only root may use --force");
		r = lpc_plan_file(s->c, req->src[0].fd, req->flags, NULL, &p);
	} else {
		ids = calloc(req->n + 1, sizeof(*ids));
		if (!ids)
			return LP_ENOMEM;
		for (size_t i = 0; i < req->n; i++)
			ids[i] = req->src[i].id;
		r = lpc_plan(s->c, ops[req->op], ids, req->n, req->flags, &p);
		free(ids);
	}
	if (r)
		return told(s, r);
	out->priv = p;
	out->nops = p->nops;
	out->nkept = p->nkept;
	out->ops = calloc(p->nops + 1, sizeof(*out->ops));
	out->kept = calloc(p->nkept + 1, sizeof(*out->kept));
	if (!out->ops || !out->kept) {
		s_plan_free(be, out);
		return LP_ENOMEM;
	}
	for (size_t i = 0; i < p->nops; i++)
		out->ops[i] = &p->ops[i];
	for (size_t i = 0; i < p->nkept; i++)
		out->kept[i] = &p->kept[i];
	out->download_size = p->download_size;
	out->size_change = p->size_change;
	return LP_OK;
}

/* --- the password -------------------------------------------------------------------- */

static void put_tty(int fd, const char *text)
{
	ssize_t n = write(fd, text, strlen(text));

	(void)n;
}

/* A line from the terminal that is not shown.  LP_OK, LP_ECANCELLED after
 * Ctrl-C or at the end of input, or another status. */
static int read_password(struct service *s, char *buf, size_t cap)
{
	struct sigaction ign = { .sa_handler = SIG_IGN }, tstp;
	int fd = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
	struct termios old, quiet;
	int r = LP_OK, over = 0;
	size_t len = 0;

	if (fd < 0 || tcgetattr(fd, &old)) {
		if (fd >= 0)
			close(fd);
		return say(s, LP_EPERM, "the administrator's password is "
					"needed, and there is no terminal to "
					"ask for it");
	}
	/* Suspended in the middle of it, the shell would get a terminal that
	 * shows nothing. */
	sigaction(SIGTSTP, &ign, &tstp);
	quiet = old;
	quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHOE | ECHOK | ECHONL);
	quiet.c_lflag |= ICANON | ISIG;
	tcsetattr(fd, TCSAFLUSH, &quiet);
	put_tty(fd, "Administrator password: ");
	for (;;) {
		char ch;
		ssize_t n = g_interrupted ? 0 : read(fd, &ch, 1);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			r = say(s, LP_ECANCELLED, lp_strerror(LP_ECANCELLED));
			break;
		}
		if (ch == '\n')
			break;
		if (len + 1 < cap)
			buf[len++] = ch;
		else
			over = 1;
		explicit_bzero(&ch, 1);
	}
	buf[len] = '\0';
	tcsetattr(fd, TCSAFLUSH, &old);
	sigaction(SIGTSTP, &tstp, NULL);
	put_tty(fd, "\n");
	close(fd);
	if (!r && over)
		r = say(s, LP_EINVAL, "that is too long for a password");
	return r;
}

static int authorize(struct service *s, int *tries)
{
	char password[MAX_PASSWORD];
	int r;

	for (;;) {
		r = read_password(s, password, sizeof(password));
		if (!r)
			r = told(s, lpc_auth(s->c, password));
		explicit_bzero(password, sizeof(password));
		if (r != LPC_EDENIED || ++*tries >= MAX_TRIES)
			return r;
		fprintf(stderr, "likepkg: %s; try again\n", s->err);
	}
}

/* --- changes ----------------------------------------------------------------------------- */

/* While something can be cancelled Ctrl-C does that, instead of ending this
 * program and leaving the user without an answer. */
struct interrupt {
	struct sigaction intr, term, hup;
};

static void catch_interrupts(struct interrupt *old)
{
	struct sigaction sa = { .sa_handler = on_interrupt };

	g_interrupted = 0;
	sigaction(SIGINT, &sa, &old->intr);
	sigaction(SIGTERM, &sa, &old->term);
	sigaction(SIGHUP, &sa, &old->hup);
}

static void release_interrupts(const struct interrupt *old)
{
	sigaction(SIGINT, &old->intr, NULL);
	sigaction(SIGTERM, &old->term, NULL);
	sigaction(SIGHUP, &old->hup, NULL);
}

static void watch_progress(struct service *s, lp_progress_fn fn, void *data)
{
	s->progress = fn;
	s->progress_data = data;
	s->cancel = 0;
}

static int s_execute(struct backend *be, struct be_plan *plan,
		     lp_progress_fn fn, void *data)
{
	struct service *s = be->priv;
	struct interrupt old;
	int r, tries = 0;

	watch_progress(s, fn, data);
	catch_interrupts(&old);
	do {
		r = told(s, lpc_commit(s->c, plan->priv));
		if (r != LPC_EAUTH)
			break;
		r = authorize(s, &tries);
	} while (!r);
	if (r == LPC_ECLOSED)
		say(s, r, "the package service ended before it was done; what "
			  "it had begun is finished or undone when it starts "
			  "again");
	release_interrupts(&old);
	watch_progress(s, NULL, NULL);
	return r;
}

static int s_refresh(struct backend *be, lp_progress_fn fn, void *data)
{
	struct service *s = be->priv;
	struct interrupt old;
	int r;

	watch_progress(s, fn, data);
	catch_interrupts(&old);
	r = told(s, lpc_refresh(s->c));
	release_interrupts(&old);
	watch_progress(s, NULL, NULL);
	return r;
}

static int s_recover(struct backend *be, int *nrecovered)
{
	*nrecovered = 0;
	return say(be->priv, LP_EPERM, "only root can do this; the package "
				       "service does it by itself when it "
				       "starts");
}

void backend_service(struct backend *be)
{
	*be = (struct backend){
		.open = s_open, .close = s_close, .errmsg = s_errmsg,
		.list = s_list, .info = s_info, .file_info = s_file_info,
		.files = s_files, .owner = s_owner, .verify = s_verify,
		.index_time = s_index_time, .plan = s_plan,
		.plan_free = s_plan_free, .execute = s_execute,
		.refresh = s_refresh, .recover = s_recover,
	};
}
