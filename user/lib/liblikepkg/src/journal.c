/*
 * journal.c - the record of a transaction on disk
 *
 * /var/lib/likepkg/transactions/<number>/ holds "state" (one word) and
 * "journal": lines in the encoding of the service protocol, the first
 *
 *	likepkg-journal 1
 *
 * and the last "end <number of lines before it> <their SHA-256>".  Both
 * files appear with a rename, so neither is ever seen half written; the
 * digest is for a disk that lost something, because what the journal names
 * is moved and deleted without another question.
 *
 *	txn operation= time=
 *	op kind= id= version= old= previous= dir= explicit=
 *	do act= path= stage= backup= old= tree= mode= expect=
 *	row kind= path= owner= sum= type= perm=
 *	finish kind= name= source= sum=
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "likepkg/proto.h"
#include "lp_internal.h"

static const char *const g_state[] = {
	[LP_ST_NONE] = "", [LP_ST_CREATED] = "CREATED",
	[LP_ST_RESOLVED] = "RESOLVED", [LP_ST_STAGING] = "STAGING",
	[LP_ST_PREPARED] = "PREPARED", [LP_ST_COMMITTING] = "COMMITTING",
	[LP_ST_COMMITTED] = "COMMITTED",
	[LP_ST_ROLLING_BACK] = "ROLLING_BACK",
	[LP_ST_ROLLED_BACK] = "ROLLED_BACK",
};
static const char *const g_op[] = { "install", "update", "remove", "rollback",
				    "mark" };
static const char *const g_act[] = { "mkdir", "place", "remove", "rmdir" };
static const char *const g_row[] = { "add", "del", "tree", "untree",
				     "leftover", "unleft" };
static const char *const g_fin[] = { "applications", "schemas", "mime",
				     "icons", "shortcut" };

void lp_journal_free(struct lp_journal *j)
{
	free(j->operation);
	for (size_t i = 0; i < j->nops; i++) {
		free(j->ops[i].id);
		free(j->ops[i].version);
		free(j->ops[i].old);
		free(j->ops[i].previous);
		free(j->ops[i].dir);
	}
	free(j->ops);
	for (size_t i = 0; i < j->nacts; i++) {
		free(j->acts[i].path);
		free(j->acts[i].stage);
		free(j->acts[i].backup);
		free(j->acts[i].text);
		free(j->acts[i].source);
	}
	free(j->acts);
	for (size_t i = 0; i < j->nrows; i++) {
		free(j->rows[i].r.path);
		free(j->rows[i].r.owner);
		free(j->rows[i].r.sum);
		free(j->rows[i].r.type);
	}
	free(j->rows);
	for (size_t i = 0; i < j->nfins; i++) {
		free(j->fins[i].name);
		free(j->fins[i].source);
		free(j->fins[i].old_sum);
	}
	free(j->fins);
	memset(j, 0, sizeof(*j));
}

char *lp_txn_path(uint64_t id, const char *name)
{
	return lp_fmt(LP_TXN_DIR "/%06llu%s%s", (unsigned long long)id,
		      name[0] ? "/" : "", name);
}

static void put(struct lp_buf *b, struct lpp_line *l)
{
	long n = lpp_end(l);

	if (n < 0)
		b->failed = 1;
	else
		lp_buf_add(b, l->buf, (size_t)n);
}

int lp_journal_write(lp_ctx *lp, const struct lp_journal *j)
{
	char *line = malloc(LPP_LINE_MAX);
	char *path = lp_txn_path(j->id, "journal");
	struct lp_buf b = { 0 };
	unsigned char sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];
	struct lpp_line l;
	int r = LP_OK;

	if (!line || !path) {
		r = lp_nomem(lp);
		goto out;
	}
	lp_buf_str(&b, "likepkg-journal 1\n");
	lpp_begin(&l, line, "txn");
	lpp_kv(&l, "operation", j->operation);
	lpp_kv_i64(&l, "time", j->time);
	put(&b, &l);
	for (size_t i = 0; i < j->nops; i++) {
		const struct lp_jop *o = &j->ops[i];

		lpp_begin(&l, line, "op");
		lpp_kv(&l, "kind", g_op[o->kind]);
		lpp_kv(&l, "id", o->id);
		lpp_kv(&l, "version", o->version);
		lpp_kv(&l, "old", o->old);
		lpp_kv(&l, "previous", o->previous);
		lpp_kv(&l, "dir", o->dir);
		lpp_kv_u64(&l, "explicit", (uint64_t)o->is_explicit);
		put(&b, &l);
	}
	for (size_t i = 0; i < j->nacts; i++) {
		const struct lp_action *a = &j->acts[i];

		lpp_begin(&l, line, "do");
		lpp_kv(&l, "act", g_act[a->act]);
		lpp_kv(&l, "path", a->path);
		lpp_kv(&l, "stage", a->stage);
		lpp_kv(&l, "backup", a->backup);
		lpp_kv_u64(&l, "old", (uint64_t)a->old);
		lpp_kv_u64(&l, "tree", (uint64_t)a->tree);
		lpp_kv_u64(&l, "mode", a->mode);
		lpp_kv(&l, "expect", a->expect);
		put(&b, &l);
	}
	for (size_t i = 0; i < j->nrows; i++) {
		const struct lp_jrow *w = &j->rows[i];

		lpp_begin(&l, line, "row");
		lpp_kv(&l, "kind", g_row[w->kind]);
		lpp_kv(&l, "path", w->r.path);
		lpp_kv(&l, "owner", w->r.owner);
		lpp_kv(&l, "sum", w->r.sum);
		lpp_kv(&l, "type", w->r.type);
		lpp_kv_u64(&l, "perm", w->r.perm);
		put(&b, &l);
	}
	for (size_t i = 0; i < j->nfins; i++) {
		const struct lp_fin *f = &j->fins[i];

		lpp_begin(&l, line, "finish");
		lpp_kv(&l, "kind", g_fin[f->kind]);
		lpp_kv(&l, "name", f->name);
		lpp_kv(&l, "source", f->source);
		lpp_kv(&l, "sum", f->old_sum);
		put(&b, &l);
	}
	if (b.failed || lp_sha_mem(b.p, b.len, sum)) {
		r = lp_nomem(lp);
		goto out;
	}
	lp_hex(hex, sum, LP_SHA_LEN);
	lp_buf_fmt(&b, "end %zu %s\n",
		   2 + j->nops + j->nacts + j->nrows + j->nfins, hex);
	if (b.failed)
		r = lp_nomem(lp);
	else if (lpf_replace(lp, path, b.p, b.len, 0600))
		r = lp_fail_sys(lp, "%s", path);
out:
	lp_buf_free(&b);
	free(path);
	free(line);
	return r;
}

/* --- reading -------------------------------------------------------------------- */

struct line {
	char *tok[16];
	int n;
	int bad;
};

static char *get(struct line *l, const char *key)
{
	const char *v = lpp_find(l->tok, l->n, 1, key, &l->bad);
	size_t n = v ? strlen(v) + 1 : 1;
	char *s = malloc(n);

	if (!v || !s || lpp_decode(s, n, v) < 0) {
		free(s);
		l->bad = 1;
		return NULL;
	}
	return s;
}

static uint64_t get_u64(struct line *l, const char *key, uint64_t max)
{
	const char *v = lpp_find(l->tok, l->n, 1, key, &l->bad);
	uint64_t n = 0;

	if (!v || lpp_parse_u64(v, max, &n))
		l->bad = 1;
	return n;
}

static int get_word(struct line *l, const char *key, const char *const *words,
		    size_t n)
{
	const char *v = lpp_find(l->tok, l->n, 1, key, &l->bad);

	for (size_t i = 0; v && i < n; i++)
		if (!strcmp(v, words[i]))
			return (int)i;
	l->bad = 1;
	return 0;
}

/* "/a/b": nothing that leads elsewhere, and not the root itself. */
static int path_ok(const char *p)
{
	if (!p || *p != '/')
		return 0;
	while (*p) {
		size_t n = strcspn(++p, "/");

		if (!n || (p[0] == '.' && (n == 1 || (n == 2 && p[1] == '.'))))
			return 0;
		p += n;
	}
	return 1;
}

/* The transaction's own places are deleted at the end: they have to look
 * like what install.c makes. */
static int side_ok(uint64_t id, const char *p)
{
	char *dir, *mark;
	size_t n;
	int ok = 0;

	if (!p || !*p)
		return p != NULL;
	if (!path_ok(p))
		return 0;
	dir = lp_txn_path(id, "");
	mark = lp_fmt("/.likepkg-%llu-", (unsigned long long)id);
	if (dir && mark) {
		n = strlen(dir);
		ok = !strncmp(strrchr(p, '/'), mark, strlen(mark)) ||
		     (!strncmp(p, dir, n) &&
		      (!strncmp(p + n, "/staged/", 8) ||
		       !strncmp(p + n, "/backups/", 9)));
	}
	free(dir);
	free(mark);
	return ok;
}

/* A digest, or nothing. */
static int get_sum(struct line *l, const char *key, char sum[LP_SHA_HEX])
{
	const char *v = lpp_find(l->tok, l->n, 1, key, &l->bad);
	size_t n = v ? strlen(v) : 1;

	if (n && (n != LP_SHA_HEX - 1 || v[strspn(v, "0123456789abcdef")])) {
		l->bad = 1;
		return -1;
	}
	if (n)
		memcpy(sum, v, n + 1);
	return 0;
}

static int action_ok(uint64_t id, const struct lp_action *a)
{
	return path_ok(a->path) && side_ok(id, a->stage) &&
	       side_ok(id, a->backup) &&
	       (a->act != LP_ACT_PLACE || a->stage[0]) &&
	       ((a->act != LP_ACT_REMOVE && !a->old) || a->backup[0]) &&
	       (!a->tree || lp_is_version_dir(a->path));
}

static int read_line(struct lp_journal *j, struct line *l)
{
	const char *w = l->tok[0];

	if (!strcmp(w, "txn")) {
		const char *t = lpp_find(l->tok, l->n, 1, "time", &l->bad);

		if (j->operation)
			return -1;
		j->operation = get(l, "operation");
		if (!t || lpp_parse_i64(t, &j->time))
			return -1;
	} else if (!strcmp(w, "op")) {
		struct lp_jop *o;

		if (LP_GROW(j->ops, j->cops, j->nops))
			return -1;
		o = &j->ops[j->nops++];
		memset(o, 0, sizeof(*o));
		o->kind = (enum lp_op_kind)get_word(l, "kind", g_op,
						    LP_COUNT(g_op));
		o->id = get(l, "id");
		o->version = get(l, "version");
		o->old = get(l, "old");
		o->previous = get(l, "previous");
		o->dir = get(l, "dir");
		o->is_explicit = (int)get_u64(l, "explicit", 1);
	} else if (!strcmp(w, "do")) {
		struct lp_action *a;

		if (LP_GROW(j->acts, j->cacts, j->nacts))
			return -1;
		a = &j->acts[j->nacts++];
		memset(a, 0, sizeof(*a));
		a->act = (enum lp_act)get_word(l, "act", g_act,
					       LP_COUNT(g_act));
		a->path = get(l, "path");
		a->stage = get(l, "stage");
		a->backup = get(l, "backup");
		a->old = (int)get_u64(l, "old", 1);
		a->tree = (int)get_u64(l, "tree", 1);
		a->mode = (unsigned)get_u64(l, "mode", 07777);
		get_sum(l, "expect", a->expect);
		if (l->bad || !action_ok(j->id, a))
			return -1;
	} else if (!strcmp(w, "row")) {
		struct lp_jrow *r;

		if (LP_GROW(j->rows, j->crows, j->nrows))
			return -1;
		r = &j->rows[j->nrows++];
		memset(r, 0, sizeof(*r));
		r->kind = (enum lp_jrow_kind)get_word(l, "kind", g_row,
						      LP_COUNT(g_row));
		r->r.path = get(l, "path");
		r->r.owner = get(l, "owner");
		r->r.sum = get(l, "sum");
		r->r.type = get(l, "type");
		r->r.perm = (unsigned)get_u64(l, "perm", 07777);
	} else if (!strcmp(w, "finish")) {
		struct lp_fin *f;

		if (LP_GROW(j->fins, j->cfins, j->nfins))
			return -1;
		f = &j->fins[j->nfins++];
		memset(f, 0, sizeof(*f));
		f->kind = (enum lp_fin_kind)get_word(l, "kind", g_fin,
						     LP_COUNT(g_fin));
		f->name = get(l, "name");
		f->source = get(l, "source");
		f->old_sum = get(l, "sum");
	} else {
		return -1;
	}
	return l->bad ? -1 : 0;
}

/* LP_ENOTFOUND: there is none (the transaction never got that far). */
int lp_journal_read(lp_ctx *lp, uint64_t id, struct lp_journal *j)
{
	char *path = lp_txn_path(id, "journal"), *text, *p, *e;
	unsigned char sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];
	size_t n, lines = 0;
	int r, ended = 0, bad = 0;

	memset(j, 0, sizeof(*j));
	if (!path)
		return lp_nomem(lp);
	r = lpf_read(lp, path, (size_t)256 << 20, &text, &n);
	if (r) {
		free(path);
		return r;
	}
	j->id = id;
	/* The digest is of everything before the last line. */
	for (p = text + (n ? n - 1 : 0); p > text && p[-1] != '\n'; p--)
		;
	if (lp_sha_mem(text, (size_t)(p - text), sum)) {
		free(text);
		free(path);
		return lp_nomem(lp);
	}
	lp_hex(hex, sum, LP_SHA_LEN);
	for (p = text; p < text + n && !bad && !ended; p = e + 1) {
		struct line l = { .bad = 0 };

		e = memchr(p, '\n', (size_t)(text + n - p));
		if (!e) {
			bad = 1;
			break;
		}
		*e = '\0';
		l.n = lpp_split(p, l.tok, 16);
		if (l.n < 1) {
			bad = 1;
		} else if (!lines) {
			bad = l.n != 2 || strcmp(l.tok[0], "likepkg-journal") ||
			      strcmp(l.tok[1], "1");
		} else if (!strcmp(l.tok[0], "end")) {
			uint64_t count;

			bad = l.n != 3 ||
			      lpp_parse_u64(l.tok[1], UINT64_MAX, &count) ||
			      count != lines || strcmp(l.tok[2], hex) ||
			      e + 1 != text + n;
			ended = 1;
		} else {
			bad = read_line(j, &l);
		}
		lines++;
	}
	free(text);
	if (bad || !ended || !j->operation) {
		lp_journal_free(j);
		r = lp_fail(lp, LP_EFORMAT, "%s is damaged", path);
	}
	free(path);
	return r;
}

/* --- the state -------------------------------------------------------------------- */

static int state_text(lp_ctx *lp, uint64_t id, const char *name,
		      enum lp_state st)
{
	char *path = lp_txn_path(id, name), text[32];
	int r = LP_OK;

	if (!path)
		return lp_nomem(lp);
	snprintf(text, sizeof(text), "%s\n", g_state[st]);
	if (lpf_replace(lp, path, text, strlen(text), 0600))
		r = lp_fail_sys(lp, "%s", path);
	free(path);
	return r;
}

int lp_state_reserve(lp_ctx *lp, uint64_t id)
{
	int r = LP_OK;

	for (int st = LP_ST_COMMITTING; st <= LP_ST_ROLLED_BACK && !r; st++)
		r = state_text(lp, id, g_state[st], (enum lp_state)st);
	return r;
}

int lp_state_write(lp_ctx *lp, uint64_t id, enum lp_state st)
{
	char *from = lp_txn_path(id, g_state[st]);
	char *to = lp_txn_path(id, "state"), *dir = lp_txn_path(id, "");
	int r = LP_OK;

	if (!from || !to || !dir)
		r = lp_nomem(lp);
	else if (st < LP_ST_COMMITTING || lpf_exists(lp, from) != 1)
		r = state_text(lp, id, "state", st);
	else if (lpf_rename(lp, from, to) || lpf_sync_dir(lp, dir))
		r = lp_fail_sys(lp, "%s", to);
	free(from);
	free(to);
	free(dir);
	return r;
}

int lp_state_read(lp_ctx *lp, uint64_t id, enum lp_state *st)
{
	char *path = lp_txn_path(id, "state"), *text;
	size_t n;
	int r;

	*st = LP_ST_NONE;
	if (!path)
		return lp_nomem(lp);
	r = lpf_read(lp, path, 64, &text, &n);
	free(path);
	if (r)
		return r == LP_ENOTFOUND ? LP_OK : r;
	*st = LP_ST_BAD;
	if (n && text[n - 1] == '\n')
		text[n - 1] = '\0';
	for (int i = LP_ST_CREATED; i <= LP_ST_ROLLED_BACK; i++)
		if (!strcmp(text, g_state[i]))
			*st = (enum lp_state)i;
	free(text);
	return LP_OK;
}
