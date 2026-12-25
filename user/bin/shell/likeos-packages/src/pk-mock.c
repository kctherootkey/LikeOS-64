// LikeOS -- package programs: a made-up package service (pk-backend.h).
//
// For tests and pictures, in builds for the build host only.  It knows a
// catalogue of eight applications with their libraries, installs, updates
// and removes them in memory by the same rules as the real one, and takes
// its time.  The administrator's password is "likeos".
//
// The scenario is a list of words separated by commas:
//
//   fast         no waiting
//   offline      the package server cannot be reached
//   nolist       ... and no package list was ever fetched
//   new          no package list was fetched yet; the server is there
//   noservice    the service is not running
//   running      HexChat is running, the first time it is asked to go
//   nospace      the disk is too full for an installation
//   baddownload  a download fails in the middle
//   uptodate     there are no updates
//   slow         a change takes long enough for a picture of it
//
// Copyright (C) 2026 The LikeOS Project

#include <stdlib.h>
#include <string.h>

#include "pk-backend.h"

#ifndef PK_MOCK_TREE
#error "PK_MOCK_TREE: the top of the source tree, for the pictures"
#endif

typedef struct {
	const char *id, *name, *version, *installed, *previous;
	gboolean application, chosen;
	int days;
	guint64 size, download;
	const char *category, *license, *summary, *description, *homepage;
	const char *desktop, *icon, *picture, *deps;
} MockSeed;

#include "pk-mock-data.h"

typedef struct {
	const MockSeed *s;
	char *installed;	/* its version, or NULL */
	char *previous;
	gboolean chosen;
	gint64 date;
	gboolean mark;
} Pkg;

typedef struct {
	PkBackend b;
	char **words;
	Pkg pkg[G_N_ELEMENTS(seeds)];
	guint timer[PK_N_LANES];
	gint64 authorized;	/* until then (monotonic, us) */
	gint64 index;
	guint64 plan;
	gboolean ran_once;
	/* the change under way */
	int phase;
	guint64 done, total;
	guint at;
	gboolean cancelled;
} Mock;

#define N G_N_ELEMENTS(seeds)

static gboolean word(Mock *m, const char *w)
{
	return g_strv_contains((const char *const *)m->words, w);
}

static Pkg *find(Mock *m, const char *id)
{
	for (guint i = 0; i < N; i++)
		if (!strcmp(m->pkg[i].s->id, id))
			return &m->pkg[i];
	return NULL;
}

/* The ids of what a package needs. */
static char **needs(const Pkg *p)
{
	return g_strsplit(p->s->deps, " ", -1);
}

static const char *available(Mock *m, const Pkg *p)
{
	if (!m->index)
		return "";
	return word(m, "uptodate") && p->installed ? p->installed :
						     p->s->version;
}

/* ---- answers ------------------------------------------------------------------ */

static char *picture(const Pkg *p, gboolean cde)
{
	static const char *const own[] = { "filezilla", "openssh" };

	if (!*p->s->picture)
		return g_strdup("");
	for (guint i = 0; i < G_N_ELEMENTS(own); i++)
		if (!strcmp(p->s->picture, own[i]))
			return g_strdup_printf(PK_MOCK_TREE
					       "/packages/%s/icon%s.png",
					       own[i], cde ? "-cde" : "");
	return g_strdup_printf(PK_MOCK_TREE "/res/xorg/icons/LikeOS%s/128x128/"
					    "apps/%s.png",
			       cde ? "-CDE" : "", p->s->picture);
}

static void describe(Mock *m, const Pkg *p, struct lp_package *o)
{
	const char *shot = g_getenv("PK_MOCK_SCREENSHOT");
	char **deps = needs(p);
	guint n = g_strv_length(deps);

	memset(o, 0, sizeof(*o));
	o->id = g_strdup(p->s->id);
	o->name = g_strdup(p->s->name);
	o->version = g_strdup(p->installed ? p->installed : p->s->version);
	o->architecture = g_strdup("x86_64");
	o->kind = p->s->application ? LP_APPLICATION : LP_LIBRARY;
	o->publisher = g_strdup("The LikeOS Project");
	o->summary = g_strdup(p->s->summary);
	o->description = g_strdup(p->s->description);
	o->category = g_strdup(p->s->category);
	o->homepage = g_strdup(p->s->homepage);
	o->license = g_strdup(p->s->license);
	o->entrypoint = g_strdup("");
	o->desktop_entry = g_strdup(p->s->desktop);
	o->icon = g_strdup(p->s->icon);
	o->installed_size = p->s->size;
	o->deps = calloc(MAX(n, 1), sizeof(*o->deps));
	o->ndeps = n;
	for (guint i = 0; i < n; i++) {
		o->deps[i].name = g_strdup(deps[i]);
		o->deps[i].constraint = g_strdup("");
	}
	g_strfreev(deps);
	o->installed = p->installed != NULL;
	o->is_explicit = p->chosen;
	o->installed_version = g_strdup(p->installed ? p->installed : "");
	o->previous_version = g_strdup(p->previous ? p->previous : "");
	o->install_date = p->installed ? p->date : 0;
	o->available = m->index != 0;
	o->available_version = g_strdup(available(m, p));
	o->download_size = m->index ? p->s->download : 0;
	o->update = m->index && p->installed &&
		    strcmp(p->installed, available(m, p)) != 0;
	o->icon_file = picture(p, FALSE);
	o->icon_cde_file = picture(p, TRUE);
	o->screenshot_file = g_strdup(
		shot && !strcmp(p->s->id, "org.filezilla-project.filezilla") ? shot : "");
}

static gboolean provides(const struct lp_package *o, const char *id)
{
	for (size_t i = 0; i < o->nprovides; i++)
		if (!strcmp(o->provides[i].name, id))
			return TRUE;
	return FALSE;
}

/* LikeOS itself: it has whatever is needed and is no package. */
static void describe_system(Mock *m, struct lp_package *o)
{
	static const MockSeed seed = {
		.id = "net.likeos.system", .name = "LikeOS", .version = "0.2.9",
		.installed = "0.2.9", .category = "System", .license = "",
		.summary = "The operating system itself", .description = "",
		.homepage = "", .desktop = "", .icon = "", .picture = "",
		.deps = "",
	};
	Pkg p = { .s = &seed, .installed = (char *)seed.installed,
		  .chosen = TRUE };

	describe(m, &p, o);
	o->kind = LP_SYSTEM;
	o->available = o->update = 0;
	for (guint i = 0; i < N; i++) {
		char **deps = needs(&m->pkg[i]);

		for (char **d = deps; *d; d++) {
			if (find(m, *d) || provides(o, *d))
				continue;
			o->provides = realloc(o->provides,
					      (o->nprovides + 1) *
						      sizeof(*o->provides));
			o->provides[o->nprovides].name = g_strdup(*d);
			o->provides[o->nprovides++].constraint = g_strdup("1");
		}
		g_strfreev(deps);
	}
}

static void answer_list(Mock *m, unsigned what)
{
	struct lpc_result r = { 0 };

	r.message = "";
	r.packages.v = calloc(N + 1, sizeof(*r.packages.v));
	for (guint i = 0; i < N; i++) {
		Pkg *p = &m->pkg[i];
		gboolean want = (what & LP_LIST_INSTALLED && p->installed) ||
				(what & LP_LIST_AVAILABLE && m->index);

		if (!want || (!p->s->application &&
			      !(what & LP_LIST_LIBRARIES)))
			continue;
		describe(m, p, &r.packages.v[r.packages.n++]);
	}
	if (what & LP_LIST_SYSTEM)
		describe_system(m, &r.packages.v[r.packages.n++]);
	pk_answer(&m->b, PK_LANE_LOOK, &r);
	lp_package_list_free(&r.packages);
}

static void add_string(struct lp_strings *s, const char *v)
{
	s->v = realloc(s->v, (s->n + 1) * sizeof(*s->v));
	s->v[s->n++] = g_strdup(v);
}

static gboolean depends(const Pkg *p, const char *id)
{
	char **d = needs(p);
	gboolean r = g_strv_contains((const char *const *)d, id);

	g_strfreev(d);
	return r;
}

static void answer_info(Mock *m, const char *id)
{
	struct lpc_result r = { 0 };
	Pkg *p = find(m, id);

	if (!p) {
		pk_answer_status(&m->b, PK_LANE_LOOK, LP_ENOTFOUND,
				 "there is no package of that name");
		return;
	}
	r.message = "";
	r.packages.v = calloc(1, sizeof(*r.packages.v));
	r.packages.n = 1;
	describe(m, p, r.packages.v);
	for (guint i = 0; i < N; i++)
		if (m->pkg[i].installed && depends(&m->pkg[i], id)) {
			add_string(&r.needed_by_ids, m->pkg[i].s->id);
			add_string(&r.needed_by_names, m->pkg[i].s->name);
		}
	pk_answer(&m->b, PK_LANE_LOOK, &r);
	lp_package_list_free(&r.packages);
	lp_strings_free(&r.needed_by_ids);
	lp_strings_free(&r.needed_by_names);
}

/* ---- plans --------------------------------------------------------------------- */

static struct lp_op *add_op(struct lpc_plan *pl, enum lp_op_kind kind,
			    const Pkg *p, const char *version)
{
	struct lp_op *o;

	pl->ops = realloc(pl->ops, (pl->nops + 1) * sizeof(*pl->ops));
	o = &pl->ops[pl->nops++];
	memset(o, 0, sizeof(*o));
	o->kind = kind;
	o->id = g_strdup(p->s->id);
	o->name = g_strdup(p->s->name);
	o->version = g_strdup(version);
	o->old_version = g_strdup(p->installed ? p->installed : "");
	o->size_change = kind == LP_OP_REMOVE  ? -(gint64)p->s->size :
			 kind == LP_OP_INSTALL ? (gint64)p->s->size :
						 (gint64)p->s->size / 40;
	if (kind == LP_OP_INSTALL || kind == LP_OP_UPDATE)
		o->download_size = p->s->download;
	pl->download_size += o->download_size;
	pl->size_change += o->size_change;
	return o;
}

static void plan_install(Mock *m, struct lpc_plan *pl, Pkg *p, gboolean asked)
{
	char **d;

	if (p->mark || (p->installed && !asked))
		return;
	p->mark = TRUE;
	d = needs(p);
	for (char **i = d; *i; i++) {
		Pkg *q = find(m, *i);

		if (q)
			plan_install(m, pl, q, FALSE);
	}
	g_strfreev(d);
	add_op(pl, p->installed ? LP_OP_UPDATE : LP_OP_INSTALL, p,
	       available(m, p))->automatic = !asked;
}

static void reach(Mock *m, Pkg *p)
{
	char **d;

	if (p->mark)
		return;
	p->mark = TRUE;
	d = needs(p);
	for (char **i = d; *i; i++) {
		Pkg *q = find(m, *i);

		if (q && q->installed)
			reach(m, q);
	}
	g_strfreev(d);
}

/* The libraries of what goes: with it, or kept because of others. */
static void plan_removal(Mock *m, struct lpc_plan *pl, Pkg *gone)
{
	for (guint i = 0; i < N; i++)
		if (m->pkg[i].installed && m->pkg[i].chosen &&
		    &m->pkg[i] != gone)
			reach(m, &m->pkg[i]);
	add_op(pl, LP_OP_REMOVE, gone, "");
	for (guint i = 0; i < N; i++) {
		Pkg *p = &m->pkg[i];
		struct lp_strings *by;
		struct lp_kept *k;

		if (p == gone || !p->installed)
			continue;
		if (!p->mark) {
			add_op(pl, LP_OP_REMOVE, p, "")->automatic = 1;
			continue;
		}
		if (!depends(gone, p->s->id))
			continue;
		pl->kept = realloc(pl->kept,
				   (pl->nkept + 1) * sizeof(*pl->kept));
		k = &pl->kept[pl->nkept++];
		by = calloc(1, sizeof(*by));
		for (guint j = 0; j < N; j++)
			if (m->pkg[j].installed && &m->pkg[j] != gone &&
			    depends(&m->pkg[j], p->s->id))
				add_string(by, m->pkg[j].s->name);
		k->id = g_strdup(p->s->id);
		k->name = g_strdup(p->s->name);
		k->needed_by = by;
	}
}

static void answer_plan(Mock *m, PkRequest *rq)
{
	struct lpc_result r = { 0 };
	struct lpc_plan *pl = calloc(1, sizeof(*pl));
	int status = 0;
	const char *why = NULL;

	for (guint i = 0; i < N; i++)
		m->pkg[i].mark = FALSE;
	if (rq->op == LPC_UPDATE && !rq->ids[0]) {
		for (guint i = 0; i < N; i++)
			if (m->pkg[i].installed &&
			    strcmp(m->pkg[i].installed,
				   available(m, &m->pkg[i])))
				plan_install(m, pl, &m->pkg[i], TRUE);
	}
	for (char **id = rq->ids; *id && !status; id++) {
		Pkg *p = find(m, *id);

		if (!p) {
			status = LP_ENOTFOUND;
			why = "there is no package of that name in the "
			      "repository";
		} else if (rq->op == LPC_REMOVE) {
			plan_removal(m, pl, p);
		} else if (rq->op == LPC_ROLLBACK) {
			if (p->previous)
				add_op(pl, LP_OP_ROLLBACK, p, p->previous);
			else
				status = LP_ENOTFOUND;
		} else if (word(m, "nospace")) {
			status = LP_ESPACE;
			why = "there is not enough disk space on /: 74 MB are "
			      "needed, 12 MB are free";
		} else {
			plan_install(m, pl, p, TRUE);
		}
	}
	if (!status && !pl->nops) {
		status = LP_ENOTHING;
		why = "everything is up to date";
	}
	if (status) {
		lpc_plan_free(pl);
		pk_answer_status(&m->b, PK_LANE_WORK, status, why);
		return;
	}
	pl->number = ++m->plan;
	r.message = "";
	r.plan = pl;
	pk_answer(&m->b, PK_LANE_WORK, &r);
	lpc_plan_free(r.plan);
}

/* Any file is FileZilla's package, unless it is no package at all. */
static void answer_file(Mock *m, int fd)
{
	Pkg *p = find(m, "org.filezilla-project.filezilla");
	struct lpc_result r = { 0 };
	char magic[4] = "";

	if (pread(fd, magic, 4, 0) != 4 || memcmp(magic, "PK\3\4", 4)) {
		pk_answer_status(&m->b, PK_LANE_WORK, LP_EFORMAT,
				 "not a valid package: it is no ZIP archive");
		return;
	}
	for (guint i = 0; i < N; i++)
		m->pkg[i].mark = FALSE;
	r.message = "";
	r.packages.v = calloc(1, sizeof(*r.packages.v));
	r.packages.n = 1;
	describe(m, p, r.packages.v);
	if (p->installed) {
		r.status = LP_ENOTHING;
		r.message = "already installed";
	} else {
		r.plan = calloc(1, sizeof(*r.plan));
		plan_install(m, r.plan, p, TRUE);
		r.plan->number = ++m->plan;
		r.plan->download_size -= p->s->download;
		r.plan->ops[r.plan->nops - 1].download_size = 0;
	}
	pk_answer(&m->b, PK_LANE_WORK, &r);
	lp_package_list_free(&r.packages);
	lpc_plan_free(r.plan);
}

/* ---- changes --------------------------------------------------------------------- */

static void apply(Mock *m, const struct lpc_plan *pl)
{
	for (size_t i = 0; i < pl->nops; i++) {
		const struct lp_op *o = &pl->ops[i];
		Pkg *p = find(m, o->id);
		char *old = p->installed;

		p->installed = NULL;
		if (o->kind == LP_OP_REMOVE) {
			g_clear_pointer(&p->previous, g_free);
			g_free(old);
			continue;
		}
		p->installed = g_strdup(o->version);
		g_free(p->previous);
		p->previous = o->kind == LP_OP_UPDATE ? g_strdup(old) : NULL;
		if (o->kind == LP_OP_INSTALL)
			p->chosen = !o->automatic;
		p->date = g_get_real_time() / G_USEC_PER_SEC;
		g_free(old);
	}
}

static gboolean step(gpointer data)
{
	Mock *m = data;
	const struct lpc_plan *pl = m->b.running[PK_LANE_WORK]->plan;
	const struct lp_op *o = &pl->ops[MIN(m->at, pl->nops - 1)];
	struct lp_progress p = { 0 };
	gboolean slow = word(m, "slow"), bytes;

	if (m->cancelled && m->phase < LP_PHASE_COMMIT) {
		m->timer[PK_LANE_WORK] = 0;
		pk_answer_status(&m->b, PK_LANE_WORK, LP_ECANCELLED,
				 "cancelled");
		return G_SOURCE_REMOVE;
	}
	bytes = m->phase == LP_PHASE_DOWNLOAD || m->phase == LP_PHASE_UNPACK;
	if (m->phase == LP_PHASE_DOWNLOAD && word(m, "baddownload") &&
	    m->done > m->total / 2) {
		m->timer[PK_LANE_WORK] = 0;
		pk_answer_status(&m->b, PK_LANE_WORK, LP_ENETWORK,
				 "https://packages.systemtrap.com/"
				 "filezilla.lpkg: the connection was reset");
		return G_SOURCE_REMOVE;
	}
	p.phase = (enum lp_phase)m->phase;
	p.id = bytes ? o->id : "";
	p.name = bytes ? o->name : "";
	p.done = m->done;
	p.total = m->total;
	if (m->b.h.progress)
		m->b.h.progress(&p, m->b.h.data);
	if (m->done < m->total) {
		m->done += MAX(1, bytes ? m->total / (slow ? 400 : 40) : 1);
		m->done = MIN(m->done, m->total);
		m->at = (guint)(pl->nops * m->done / MAX(1, m->total));
		return G_SOURCE_CONTINUE;
	}
	m->done = 0;
	m->at = 0;
	if (m->phase < LP_PHASE_FINISH) {
		m->phase++;
		m->total = m->phase == LP_PHASE_UNPACK ? 40000000 : 6;
		return G_SOURCE_CONTINUE;
	}
	apply(m, pl);
	m->timer[PK_LANE_WORK] = 0;
	pk_answer_status(&m->b, PK_LANE_WORK, LP_OK, NULL);
	pk_emit(&m->b, PK_EVENT_CHANGED);
	return G_SOURCE_REMOVE;
}

static void commit(Mock *m, PkRequest *rq)
{
	if (g_get_monotonic_time() > m->authorized) {
		pk_answer_status(&m->b, PK_LANE_WORK, LPC_EAUTH, NULL);
		return;
	}
	if (word(m, "running") && !m->ran_once) {
		m->ran_once = TRUE;
		pk_answer_status(&m->b, PK_LANE_WORK, LP_EBUSY,
				 "HexChat is in use; close these programs "
				 "first: hexchat (process 1412)");
		return;
	}
	m->cancelled = FALSE;
	m->at = 0;
	m->done = 0;
	m->phase = rq->plan->download_size ? LP_PHASE_DOWNLOAD :
					     LP_PHASE_UNPACK;
	m->total = rq->plan->download_size ? rq->plan->download_size :
					     20000000;
	m->timer[PK_LANE_WORK] = g_timeout_add(word(m, "fast") ? 1 : 60, step,
					       m);
}

/* ---- requests ---------------------------------------------------------------------- */

static void carry_out(Mock *m, PkLane lane)
{
	PkRequest *rq = m->b.running[lane];
	struct lpc_result r = { 0 };

	r.message = "";
	if (word(m, "noservice")) {
		pk_emit(&m->b, PK_EVENT_LOST);
		pk_answer_status(&m->b, lane, LPC_ENOSERVICE, NULL);
		return;
	}
	switch (rq->kind) {
	case PK_DO_LIST:
		answer_list(m, rq->what);
		break;
	case PK_DO_INFO:
		answer_info(m, rq->ids[0]);
		break;
	case PK_DO_STATE:
		r.state.index_time = m->index;
		pk_answer(&m->b, lane, &r);
		break;
	case PK_DO_PLAN:
		answer_plan(m, rq);
		break;
	case PK_DO_PLAN_FILE:
		answer_file(m, rq->fd);
		break;
	case PK_DO_AUTH:
		if (strcmp(rq->password, "likeos")) {
			pk_answer_status(&m->b, lane, LPC_EDENIED,
					 "the password is wrong");
			break;
		}
		m->authorized = g_get_monotonic_time() +
				(gint64)300 * G_USEC_PER_SEC;
		r.state.authorized = 300;
		pk_answer(&m->b, lane, &r);
		break;
	case PK_DO_COMMIT:
		commit(m, rq);
		break;
	default:
		if (word(m, "offline") || word(m, "nolist")) {
			pk_answer_status(&m->b, lane, LP_ENETWORK,
					 "https://packages.systemtrap.com/"
					 "index.json: could not resolve host");
			break;
		}
		m->index = g_get_real_time() / G_USEC_PER_SEC;
		r.state.index_time = m->index;
		pk_answer(&m->b, lane, &r);
		pk_emit(&m->b, PK_EVENT_INDEX);
		break;
	}
}

#define LANE_TIMER(name, lane)                       \
	static gboolean name(gpointer data)          \
	{                                            \
		((Mock *)data)->timer[lane] = 0;     \
		carry_out(data, lane);               \
		return G_SOURCE_REMOVE;              \
	}
LANE_TIMER(on_look, PK_LANE_LOOK)
LANE_TIMER(on_work, PK_LANE_WORK)
LANE_TIMER(on_fetch, PK_LANE_FETCH)

static void mock_start(PkBackend *b, PkRequest *rq)
{
	static const GSourceFunc on[] = { on_look, on_work, on_fetch };
	Mock *m = (Mock *)b;
	guint ms = word(m, "fast")	       ? 1 :
		   rq->lane == PK_LANE_FETCH   ? 1200 :
		   rq->kind == PK_DO_AUTH      ? 700 :
		   rq->lane == PK_LANE_WORK    ? 250 :
						 40;

	m->timer[rq->lane] = g_timeout_add(ms, on[rq->lane], m);
}

static void mock_cancel(PkBackend *b, PkLane lane)
{
	if (lane == PK_LANE_WORK)
		((Mock *)b)->cancelled = TRUE;
}

static void mock_free(PkBackend *b)
{
	Mock *m = (Mock *)b;

	for (int i = 0; i < PK_N_LANES; i++)
		if (m->timer[i])
			g_source_remove(m->timer[i]);
	for (guint i = 0; i < N; i++) {
		g_free(m->pkg[i].installed);
		g_free(m->pkg[i].previous);
	}
	g_strfreev(m->words);
}

static const PkBackendClass mock_class = { mock_start, mock_cancel,
					   mock_free };

PkBackend *pk_backend_mock_new(const char *scenario)
{
	Mock *m = g_new0(Mock, 1);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	pk_backend_init(&m->b, &mock_class);
	m->words = g_strsplit(scenario ? scenario : "", ",", -1);
	for (guint i = 0; i < N; i++) {
		Pkg *p = &m->pkg[i];

		p->s = &seeds[i];
		if (*p->s->installed)
			p->installed = g_strdup(p->s->installed);
		if (*p->s->previous)
			p->previous = g_strdup(p->s->previous);
		p->chosen = p->s->chosen;
		p->date = now - (gint64)p->s->days * 86400;
	}
	if (!word(m, "nolist") && !word(m, "new"))
		m->index = now - 2 * 86400;
	return &m->b;
}
