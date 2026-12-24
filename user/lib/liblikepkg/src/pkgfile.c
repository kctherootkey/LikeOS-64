/*
 * pkgfile.c - an opened package file: archive, signed list and manifest
 * brought together and checked against each other
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lp_internal.h"

int lp_sum_next(char **pos, char *end, struct lp_sum *s)
{
	char *p = *pos, *e;
	uint64_t size = 0;
	uint32_t mode = 0;
	int i;

	if (p == end)
		return 0;
	e = memchr(p, '\n', (size_t)(end - p));
	/* digest, space, mode, space, a digit, space, a byte */
	if (!e || e - p < 64 + 1 + 6 + 1 + 1 + 1 + 1 ||
	    memchr(p, 0, (size_t)(e - p)))
		return -1;
	*e = '\0';
	if (strspn(p, "0123456789abcdef") != 64 || p[64] != ' ')
		return -1;
	memcpy(s->sha, p, 64);
	s->sha[64] = '\0';
	p += 65;
	for (i = 0; i < 6; i++) {
		if (p[i] < '0' || p[i] > '7')
			return -1;
		mode = mode << 3 | (uint32_t)(p[i] - '0');
	}
	if (p[6] != ' ')
		return -1;
	p += 7;
	if (p[0] == '0' && p[1] != ' ')
		return -1;
	for (i = 0; p[i] >= '0' && p[i] <= '9'; i++) {
		if (i == 10)
			return -1;
		size = size * 10 + (unsigned)(p[i] - '0');
	}
	if (!i || p[i] != ' ' || !p[i + 1])
		return -1;
	s->mode = mode;
	s->size = size;
	s->path = p + i + 1;
	*pos = e + 1;
	return 1;
}

/* Every entry has its line and every line its entry, in byte order. */
static int match_sums(lp_ctx *lp, struct lp_zip *z, char *text, size_t n)
{
	char *p = text, *end = text + n;
	struct lp_sum s;
	size_t i = 0;
	int r;

	for (;;) {
		struct lp_zent *e = i < z->n ? z->sorted[i] : NULL;

		if (e && (!strcmp(e->name, "checksums") ||
			  !strcmp(e->name, "signature"))) {
			i++;
			continue;
		}
		r = lp_sum_next(&p, end, &s);
		if (r < 0)
			return lp_fail(lp, LP_EFORMAT, "not a valid package: "
				       "its list of files is malformed");
		if (!r && !e)
			return LP_OK;
		if (!r || !e || strcmp(s.path, e->name))
			return lp_fail(lp, LP_ECHECKSUM,
				       "the package does not match its signed "
				       "list of files: %.200s",
				       r && (!e || strcmp(s.path, e->name) < 0) ?
				       s.path : e->name);
		if (s.mode != e->mode || s.size != e->usize)
			return lp_fail(lp, LP_ECHECKSUM,
				       "the package does not match its signed "
				       "list of files: %.200s", e->name);
		lp_unhex(e->sha, s.sha, LP_SHA_LEN);
		i++;
	}
}

struct hashed {
	struct lp_sha h;
	lp_sink sink;
	void *data;
};

static int hash_sink(void *data, const void *p, size_t n)
{
	struct hashed *s = data;

	if (lp_sha_add(&s->h, p, n))
		return LP_ENOMEM;
	return s->sink ? s->sink(s->data, p, n) : LP_OK;
}

int lp_pkgfile_unpack(lp_ctx *lp, struct lp_pkgfile *f,
		      const struct lp_zent *e, lp_sink sink, void *data)
{
	struct hashed s = { .sink = sink, .data = data };
	unsigned char sum[LP_SHA_LEN];
	int r;

	if (lp_sha_begin(&s.h))
		return lp_nomem(lp);
	r = lp_zip_unpack(lp, &f->zip, e, hash_sink, &s);
	if (r) {
		lp_sha_drop(&s.h);
		return r;
	}
	if (lp_sha_end(&s.h, sum))
		return lp_nomem(lp);
	if (memcmp(sum, e->sha, LP_SHA_LEN))
		return lp_fail(lp, LP_ECHECKSUM, "the package is damaged: "
			       "%.200s differs from the signed list", e->name);
	return LP_OK;
}

static int to_text(void *data, const void *p, size_t n)
{
	struct lp_buf *b = data;

	lp_buf_add(b, p, n);
	return b->failed ? LP_ENOMEM : LP_OK;
}

/* A checked entry as text. */
static int load_text(lp_ctx *lp, struct lp_pkgfile *f, const struct lp_zent *e,
		     struct lp_buf *b)
{
	int r;

	memset(b, 0, sizeof(*b));
	lp_buf_add(b, "", 0);
	r = lp_pkgfile_unpack(lp, f, e, to_text, b);
	if (r) {
		if (b->failed)
			r = lp_nomem(lp);
		lp_buf_free(b);
	}
	return r;
}

/* The text of a link in the archive, or NULL for anything else. */
static const char *link_text(const struct lp_pkgfile *f, const char *name)
{
	const struct lp_zent *e = lp_zip_find(&f->zip, name);

	return e && e->mode == 0120777 ? f->links[e - f->zip.e] : NULL;
}

/*
 * Follow a link through the tree of the package, links in it included, and
 * refuse it when any step leaves the tree.
 */
static int link_inside(const struct lp_pkgfile *f, const char *name)
{
	char cur[LP_ENTRY_MAX + 1], rest[LP_PATH_MAX];
	const char *text = link_text(f, name);
	size_t len = (size_t)(strrchr(name, '/') - name);
	int links = 0;
	char *p = rest;

	memcpy(cur, name, len);
	cur[len] = '\0';	/* "files", or a directory in it */
	strcpy(rest, text);
	if (rest[0] == '/')
		return 0;
	while (*p) {
		size_t n = strcspn(p, "/"), save = len;
		char *comp = p;

		p += n;
		p += strspn(p, "/");
		if (n == 1 && comp[0] == '.')
			continue;
		if (n == 2 && comp[0] == '.' && comp[1] == '.') {
			char *s = strrchr(cur, '/');

			if (!s)
				return 0;	/* above "files" */
			len = (size_t)(s - cur);
			cur[len] = '\0';
			continue;
		}
		if (n > 255 || len + 1 + n >= sizeof(cur))
			return 0;
		cur[len++] = '/';
		memcpy(cur + len, comp, n);
		len += n;
		cur[len] = '\0';
		text = link_text(f, cur);
		if (!text)
			continue;
		if (++links > 40 || text[0] == '/' ||
		    strlen(text) + 1 + strlen(p) >= sizeof(rest))
			return 0;
		memmove(rest + strlen(text) + 1, p, strlen(p) + 1);
		memcpy(rest, text, strlen(text));
		rest[strlen(text)] = '/';
		p = rest;
		len = save;
		cur[len] = '\0';
	}
	return 1;
}

static int check_links(lp_ctx *lp, struct lp_pkgfile *f)
{
	f->links = calloc(f->zip.n, sizeof(*f->links));
	if (!f->links)
		return lp_nomem(lp);
	for (size_t i = 0; i < f->zip.n; i++) {
		const struct lp_zent *e = &f->zip.e[i];
		struct lp_buf b;
		int r;

		if (e->mode != 0120777)
			continue;
		r = load_text(lp, f, e, &b);
		if (r)
			return r;
		f->links[i] = b.p;
		if (strlen(b.p) != b.len || !lp_utf8_ok(b.p, b.len))
			return lp_fail(lp, LP_EFORMAT, "not a valid package: "
				       "the link %.200s is malformed", e->name);
		for (size_t k = 0; k < b.len; k++)
			if ((unsigned char)b.p[k] < 0x20 || b.p[k] == 0x7f)
				return lp_fail(lp, LP_EFORMAT,
					       "not a valid package: the link "
					       "%.200s is malformed", e->name);
	}
	for (size_t i = 0; i < f->zip.n; i++)
		if (f->links[i] && !link_inside(f, f->zip.e[i].name))
			return lp_fail(lp, LP_EFORMAT, "not a valid package: "
				       "the link %.200s leads out of the "
				       "package", f->zip.e[i].name);
	return LP_OK;
}

/* Whether files/<path> is there: as a file, a link or a directory. */
static const struct lp_zent *source_entry(const struct lp_pkgfile *f,
					  const char *path, int *is_dir)
{
	char name[LP_ENTRY_MAX + 16];
	const struct lp_zent *e;
	size_t n;

	*is_dir = 0;
	snprintf(name, sizeof(name), "files/%s", path);
	e = lp_zip_find(&f->zip, name);
	if (e)
		return e;
	n = strlen(name);
	name[n++] = '/';
	name[n] = '\0';
	for (size_t i = 0; i < f->zip.n && !*is_dir; i++)
		*is_dir = !strncmp(f->zip.e[i].name, name, n);
	return NULL;
}

/* What the manifest says about the tree has to be so. */
static int check_tree(lp_ctx *lp, struct lp_pkgfile *f)
{
	const struct lp_pkg *k = f->pkg;
	uint64_t size = 0;
	int is_dir;

	for (size_t i = 0; i < f->zip.n; i++) {
		f->unpacked += f->zip.e[i].usize;
		if (!strncmp(f->zip.e[i].name, "files/", 6))
			size += f->zip.e[i].usize;
	}
	if (size != k->p.installed_size)
		return lp_fail(lp, LP_EFORMAT, "not a valid package: its "
			       "files have %llu bytes, not %llu",
			       (unsigned long long)size,
			       (unsigned long long)k->p.installed_size);
	if (k->p.entrypoint[0] &&
	    !source_entry(f, k->p.entrypoint, &is_dir))
		return lp_fail(lp, LP_EFORMAT, "not a valid package: its "
			       "program %.200s is missing", k->p.entrypoint);
	for (size_t i = 0; i < k->ninst; i++) {
		const struct lp_inst *in = &k->inst[i];
		const struct lp_zent *e = source_entry(f, in->source, &is_dir);

		if (in->kind == LP_INST_LINK ? !e && !is_dir :
					       !e || !S_ISREG(e->mode))
			return lp_fail(lp, LP_EFORMAT, "not a valid package: "
				       "%.200s is missing", in->source);
		if (in->kind == LP_INST_SHORTCUT && e->usize > 65536)
			return lp_fail(lp, LP_EFORMAT, "not a valid package: "
				       "%.200s is too large", in->source);
	}
	return LP_OK;
}

int lp_pkgfile_open(lp_ctx *lp, int fd, const char *what,
		    struct lp_pkgfile **out)
{
	struct lp_pkgfile *f = calloc(1, sizeof(*f));
	char *sums = NULL, *sig = NULL;
	struct lp_buf man = { 0 };
	int r;

	*out = NULL;
	if (!f) {
		close(fd);
		return lp_nomem(lp);
	}
	r = lp_zip_open(lp, fd, &f->zip);
	if (r) {
		close(fd);
		free(f);
		return r;
	}
	/* lp_zip_open() has made sure of these three and their places. */
	r = lp_zip_load(lp, &f->zip, &f->zip.e[1], f->zip.e[1].usize, &sums);
	if (!r)
		r = lp_zip_load(lp, &f->zip, &f->zip.e[2],
				f->zip.e[2].usize, &sig);
	if (!r)
		r = lp_verify_signature(lp, what, sig, f->zip.e[2].usize,
					LP_SIGN_PACKAGE, sums,
					f->zip.e[1].usize);
	if (!r)
		r = match_sums(lp, &f->zip, sums, f->zip.e[1].usize);
	if (!r)
		r = load_text(lp, f, &f->zip.e[0], &man);
	if (!r)
		r = lp_manifest_read(lp, man.p, man.len, what, &f->pkg);
	if (!r)
		r = check_links(lp, f);
	if (!r)
		r = check_tree(lp, f);
	free(sums);
	free(sig);
	lp_buf_free(&man);
	if (r) {
		lp_pkgfile_free(f);
		return r;
	}
	*out = f;
	return LP_OK;
}

void lp_pkgfile_free(struct lp_pkgfile *f)
{
	if (!f)
		return;
	for (size_t i = 0; f->links && i < f->zip.n; i++)
		free(f->links[i]);
	free(f->links);
	lp_zip_close(&f->zip);
	lp_pkg_free(f->pkg);
	free(f);
}

struct checking {
	lp_ctx *lp;
	struct lp_progress p;
	lp_progress_fn fn;
	void *data;
};

static int check_sink(void *data, const void *p, size_t n)
{
	struct checking *c = data;

	(void)p;
	c->p.done += n;
	if (c->fn && c->fn(c->data, &c->p))
		return lp_fail(c->lp, LP_ECANCELLED, "cancelled");
	return LP_OK;
}

int lp_pkgfile_check(lp_ctx *lp, struct lp_pkgfile *f, lp_progress_fn fn,
		     void *data)
{
	struct checking c = { .lp = lp, .fn = fn, .data = data };
	int r = LP_OK;

	c.p.phase = LP_PHASE_CHECK;
	c.p.id = f->pkg->p.id;
	c.p.name = f->pkg->p.name;
	c.p.total = f->unpacked;
	for (size_t i = 0; i < f->zip.n && !r; i++)
		if (i != 1 && i != 2)
			r = lp_pkgfile_unpack(lp, f, &f->zip.e[i], check_sink,
					      &c);
	return r;
}

int lp_cache_file(lp_ctx *lp)
{
	int dir = lpf_dir(lp->rootfd, LP_PKG_CACHE, NULL);
	static unsigned seq;
	char name[64];
	int fd = -1;

	if (dir < 0)
		return -1;
	for (int i = 0; i < 100 && fd < 0; i++) {
		snprintf(name, sizeof(name), ".new-%ld-%u", (long)getpid(),
			 seq++);
		fd = lps_create(dir, name, 0600);
		if (fd < 0 && errno != EEXIST)
			break;
	}
	/* Without a name nobody else can open it and no crash leaves it
	 * behind; one that dies right here is swept by lp_recover(). */
	if (fd >= 0 && lps_unlink(dir, name, 0) && errno != ENOENT) {
		int e = errno;

		close(fd);
		unlinkat(dir, name, 0);
		fd = -1;
		errno = e;
	}
	close(dir);
	return fd;
}
