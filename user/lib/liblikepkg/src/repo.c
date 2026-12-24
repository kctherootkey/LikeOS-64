/*
 * repo.c - what the repositories offer, and fetching it
 *
 * A repository is a directory of flat files: the packages, index.json with
 * their manifests, sizes and digests, index.json.sig over it, and pictures.
 * An index older than the one accepted before is refused.
 *
 * The index in use is one file per repository: a head line, the signature
 * and the index itself, replaced with one rename.  Its signature is checked
 * whenever it is read, not only when it came.
 *
 * Without libcurl (LP_NO_CURL, a build for the build machine) only file:
 * repositories work.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef LP_NO_CURL
#include <curl/curl.h>
#endif

#include "lp_internal.h"

#define MAX_INDEX ((size_t)32 << 20)
#define MAX_PICTURE ((size_t)4 << 20)
#define HEAD "likepkg-index 1 "

/* --- fetching --------------------------------------------------------------- */

struct fetch {
	lp_ctx *lp;
	const char *url;
	uint64_t got, max;
	lp_sink sink;
	void *data;
	struct lp_progress p;
	uint64_t before;	/* of p.done, from earlier files */
	lp_progress_fn fn;
	void *fn_data;
	int status;
};

static int tell(struct fetch *f)
{
	f->p.done = f->before + f->got;
	if (f->fn && f->fn(f->fn_data, &f->p)) {
		f->status = lp_fail(f->lp, LP_ECANCELLED, "cancelled");
		return -1;
	}
	return 0;
}

static int take(struct fetch *f, const void *p, size_t n)
{
	if (n > f->max - f->got) {
		f->status = lp_fail(f->lp, LP_ECHECKSUM, "%s is larger than "
				    "it should be", f->url);
		return -1;
	}
	f->status = f->sink(f->data, p, n);
	if (f->status)
		return -1;
	f->got += n;
	return tell(f);
}

static int fetch_file(struct fetch *f)
{
	int fd = open(f->url + 7, O_RDONLY | O_CLOEXEC);
	char *buf;
	ssize_t n;

	if (fd < 0)
		return lp_fail(f->lp, LP_ENETWORK, "%s: %s", f->url,
			       strerror(errno));
	buf = malloc(LP_COPY_BUF);
	if (!buf) {
		close(fd);
		return lp_nomem(f->lp);
	}
	while ((n = read(fd, buf, LP_COPY_BUF)) != 0) {
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			f->status = lp_fail(f->lp, LP_ENETWORK, "%s: %s",
					    f->url, strerror(errno));
			break;
		}
		if (take(f, buf, (size_t)n))
			break;
	}
	free(buf);
	close(fd);
	return f->status;
}

#ifndef LP_NO_CURL
static size_t on_data(char *p, size_t size, size_t n, void *data)
{
	(void)size;		/* always 1 */
	return take(data, p, n) ? 0 : n;
}

static int on_progress(void *data, curl_off_t total, curl_off_t now,
		       curl_off_t up_total, curl_off_t up_now)
{
	(void)total;
	(void)now;
	(void)up_total;
	(void)up_now;
	return tell(data);
}

static int fetch_https(struct fetch *f)
{
	char why[CURL_ERROR_SIZE] = "";
	CURL *c = curl_easy_init();
	CURLcode r = CURLE_OK;

	if (!c)
		return lp_nomem(f->lp);
#define SET(opt, value) do { \
		if (r == CURLE_OK) \
			r = curl_easy_setopt(c, opt, value); \
	} while (0)
	SET(CURLOPT_ERRORBUFFER, why);
	SET(CURLOPT_URL, f->url);
	SET(CURLOPT_PROTOCOLS_STR, "https");
	SET(CURLOPT_REDIR_PROTOCOLS_STR, "https");
	SET(CURLOPT_FOLLOWLOCATION, 1L);
	SET(CURLOPT_MAXREDIRS, 5L);
	SET(CURLOPT_SSL_VERIFYPEER, 1L);
	SET(CURLOPT_SSL_VERIFYHOST, 2L);
	SET(CURLOPT_FAILONERROR, 1L);
	SET(CURLOPT_NOSIGNAL, 1L);
	SET(CURLOPT_CONNECTTIMEOUT, 30L);
	/* A connection that hangs is given up, a slow one is not. */
	SET(CURLOPT_LOW_SPEED_LIMIT, 10L);
	SET(CURLOPT_LOW_SPEED_TIME, 60L);
	SET(CURLOPT_USERAGENT, "likepkg/1");
	SET(CURLOPT_WRITEFUNCTION, on_data);
	SET(CURLOPT_WRITEDATA, f);
	SET(CURLOPT_XFERINFOFUNCTION, on_progress);
	SET(CURLOPT_XFERINFODATA, f);
	SET(CURLOPT_NOPROGRESS, 0L);
#ifdef LP_TEST_HOOKS
	/* The tests' server has a certificate of the tests' authority. */
	if (getenv("LIKEPKG_TEST_CA"))
		SET(CURLOPT_CAINFO, getenv("LIKEPKG_TEST_CA"));
#endif
#undef SET
	if (r == CURLE_OK)
		r = curl_easy_perform(c);
	curl_easy_cleanup(c);
	if (f->status)
		return f->status;
	if (r != CURLE_OK)
		return lp_fail(f->lp, LP_ENETWORK, "%s: %s", f->url,
			       why[0] ? why : curl_easy_strerror(r));
	return LP_OK;
}
#endif

/* f: lp, max, sink, data and the progress members are set. */
static int fetch(struct fetch *f, const char *repo, const char *name)
{
	char *url = lp_fmt("%s%s", repo, name);
	int r;

	if (!url)
		return lp_nomem(f->lp);
	f->url = url;
	f->got = 0;
	f->status = LP_OK;
	f->p.phase = LP_PHASE_DOWNLOAD;
	if (!f->p.id)
		f->p.id = f->p.name = "";
	if (!strncmp(url, "file:///", 8))
		r = fetch_file(f);
#ifndef LP_NO_CURL
	else if (!strncmp(url, "https://", 8))
		r = fetch_https(f);
#endif
	else
		r = lp_fail(f->lp, LP_ENETWORK,
			    "%s: only https is supported", url);
	f->url = NULL;
	free(url);
	return r;
}

static int to_buf(void *data, const void *p, size_t n)
{
	struct lp_buf *b = data;

	lp_buf_add(b, p, n);
	return b->failed ? LP_ENOMEM : LP_OK;
}

static int fetch_buf(lp_ctx *lp, const char *repo, const char *name,
		     size_t max, struct lp_buf *b, lp_progress_fn fn,
		     void *data)
{
	struct fetch f = { .lp = lp, .max = max, .sink = to_buf, .data = b,
			   .fn = fn, .fn_data = data };
	int r;

	memset(b, 0, sizeof(*b));
	lp_buf_add(b, "", 0);
	r = fetch(&f, repo, name);
	if (r) {
		if (b->failed)
			r = lp_nomem(lp);
		lp_buf_free(b);
	}
	return r;
}

struct to_file {
	lp_ctx *lp;
	int fd;
	struct lp_sha h;
};

static int file_sink(void *data, const void *p, size_t n)
{
	struct to_file *t = data;

	if (lp_sha_add(&t->h, p, n))
		return lp_nomem(t->lp);
	if (lps_write(t->fd, p, n))
		return lp_fail_sys(t->lp, "saving the download");
	return LP_OK;
}

int lp_download(lp_ctx *lp, const struct lp_pkg *k, uint64_t done,
		uint64_t total, lp_progress_fn fn, void *data, int *fd)
{
	struct to_file t = { .lp = lp };
	struct fetch f = { .lp = lp, .max = k->file_size, .sink = file_sink,
			   .data = &t, .before = done, .fn = fn,
			   .fn_data = data };
	unsigned char sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];
	int r;

	*fd = -1;
	f.p.id = k->p.id;
	f.p.name = k->p.name;
	f.p.total = total;
	t.fd = lp_cache_file(lp);
	if (t.fd < 0)
		return lp_fail_sys(lp, "%s", LP_PKG_CACHE);
	if (lp_sha_begin(&t.h)) {
		close(t.fd);
		return lp_nomem(lp);
	}
	r = fetch(&f, k->repo, k->file);
	if (r) {
		lp_sha_drop(&t.h);
		close(t.fd);
		return r;
	}
	if (lp_sha_end(&t.h, sum)) {
		close(t.fd);
		return lp_nomem(lp);
	}
	lp_hex(hex, sum, LP_SHA_LEN);
	if (f.got != k->file_size || strcmp(hex, k->file_sha)) {
		close(t.fd);
		return lp_fail(lp, LP_ECHECKSUM, "%s: the downloaded file is "
			       "not the one the package list names",
			       k->p.name);
	}
	*fd = t.fd;
	return LP_OK;
}

/* --- the index --------------------------------------------------------------- */

static int read_conf(lp_ctx *lp, struct lp_strings *urls)
{
	char *text, *line, *next;
	size_t n;
	int r;

	memset(urls, 0, sizeof(*urls));
	r = lpf_read(lp, LP_REPO_CONF, 65536, &text, &n);
	if (r)
		return r == LP_ENOTFOUND ? LP_OK : r;
	for (line = text; line && !r; line = next) {
		size_t len;
		char *v;

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		line += strspn(line, " \t\r");
		if (!*line || *line == '#')
			continue;
		v = strchr(line, '=');
		if (strncmp(line, "url", 3) || !v ||
		    line + 3 + strspn(line + 3, " \t") != v) {
			lp_warn(lp, LP_REPO_CONF ": \"%.100s\" is not "
				"understood", line);
			continue;
		}
		v += 1 + strspn(v + 1, " \t");
		len = strlen(v);
		while (len && strchr(" \t\r", v[len - 1]))
			v[--len] = '\0';
		if (strncmp(v, "https://", 8) && strncmp(v, "file:///", 8)) {
			lp_warn(lp, LP_REPO_CONF ": %.200s is ignored: only "
				"https addresses are allowed", v);
			continue;
		}
		v = lp_fmt("%s%s", v, v[len - 1] == '/' ? "" : "/");
		if (!v || (!lp_strings_has(urls, v) &&
			   lp_strings_add(urls, v)))
			r = lp_nomem(lp);
		free(v);
	}
	free(text);
	if (r)
		lp_strings_free(urls);
	return r;
}

static int hex_ok(const char *s)
{
	return strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

static int get_hex(const struct lp_json *o, const char *key, int required,
		   char out[LP_SHA_HEX])
{
	const struct lp_json *j = lp_json_get(o, key);

	if (!j)
		return required ? -1 : 0;
	if (j->type != LP_JSON_STRING || !hex_ok(j->str))
		return -1;
	memcpy(out, j->str, LP_SHA_HEX);
	return 0;
}

static int read_package(lp_ctx *lp, const struct lp_json *j, const char *url,
			struct lp_pkg **out)
{
	static const char *const names[] = {
		"file", "size", "sha256", "icon_sha256", "icon_cde_sha256",
		"screenshot_sha256", "manifest",
	};
	const struct lp_json *file = lp_json_get(j, "file");
	const struct lp_json *size = lp_json_get(j, "size");
	const struct lp_json *man = lp_json_get(j, "manifest");
	struct lp_pkg *k;
	int ok = file && file->type == LP_JSON_STRING && size &&
		 size->type == LP_JSON_INT && size->num > 0 && man, r;

	*out = NULL;
	for (const struct lp_json *c = ok ? j->child : NULL; c; c = c->next) {
		size_t i;

		for (i = 0; i < LP_COUNT(names); i++)
			if (!strcmp(c->key, names[i]))
				break;
		ok &= i < LP_COUNT(names);
	}
	/* A flat name: letters, digits, '.', '-', nothing hidden. */
	if (ok)
		ok = file->str[0] != '.' && strlen(file->str) < 200 &&
		     !file->str[strspn(file->str, "abcdefghijklmnopqrstuvwxyz"
						  "0123456789.-")];
	if (!ok)
		return lp_fail(lp, LP_EFORMAT, "the package list of %s is not "
			       "valid", url);
	r = lp_manifest_parse(lp, man, file->str, 1, &k);
	if (r)
		return r;
	if (!strcmp(k->p.id, LP_SYSTEM_ID)) {
		lp_pkg_free(k);
		return lp_fail(lp, LP_EFORMAT, "the package list of %s offers "
			       "LikeOS itself", url);
	}
	k->file = strdup(file->str);
	k->repo = strdup(url);
	k->file_size = (uint64_t)size->num;
	if (!k->file || !k->repo) {
		lp_pkg_free(k);
		return lp_nomem(lp);
	}
	if (get_hex(j, "sha256", 1, k->file_sha) ||
	    get_hex(j, "icon_sha256", 0, k->icon_sha) ||
	    get_hex(j, "icon_cde_sha256", 0, k->cde_sha) ||
	    get_hex(j, "screenshot_sha256", 0, k->shot_sha)) {
		lp_pkg_free(k);
		return lp_fail(lp, LP_EFORMAT, "the package list of %s is not "
			       "valid", url);
	}
	*out = k;
	return LP_OK;
}

/* Read a list whose signature was checked. */
static int parse_index(lp_ctx *lp, const char *text, size_t n, const char *url,
		       struct lp_pkgs *pkgs, int64_t *serial)
{
	const struct lp_json *format, *num, *list;
	struct lp_json_doc doc;
	int r = lp_json_parse(lp, text, n, &doc);

	memset(pkgs, 0, sizeof(*pkgs));
	if (r)
		return r == LP_EFORMAT ?
			       lp_fail(lp, r, "the package list of %s: %s",
				       url, lp->err) : r;
	format = lp_json_get(doc.root, "format");
	num = lp_json_get(doc.root, "serial");
	list = lp_json_get(doc.root, "packages");
	if (!format || format->type != LP_JSON_INT || format->num != 1 ||
	    !num || num->type != LP_JSON_INT || num->num < 0 || !list ||
	    list->type != LP_JSON_ARRAY || doc.root->count != 3)
		r = lp_fail(lp, LP_EFORMAT, "the package list of %s is not "
			    "valid", url);
	else
		*serial = num->num;
	for (const struct lp_json *j = r ? NULL : list->child; j && !r;
	     j = j->next) {
		struct lp_pkg *k;

		r = read_package(lp, j, url, &k);
		if (!r && lp_pkgs_add(pkgs, k)) {
			lp_pkg_free(k);
			r = lp_nomem(lp);
		}
	}
	lp_json_free(&doc);
	lp_pkgs_sort(pkgs);
	for (size_t i = 1; i < pkgs->n && !r; i++)
		if (!strcmp(pkgs->v[i - 1]->p.id, pkgs->v[i]->p.id))
			r = lp_fail(lp, LP_EFORMAT, "the package list of %s "
				    "names %s twice", url, pkgs->v[i]->p.id);
	if (r)
		lp_pkgs_free(pkgs);
	return r;
}

static char *index_path(const char *url)
{
	unsigned char sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];

	if (lp_sha_mem(url, strlen(url), sum))
		return NULL;
	lp_hex(hex, sum, 8);
	return lp_fmt(LP_INDEX_CACHE "/%s.index", hex);
}

/* LP_ENOTFOUND: this repository was never read. */
static int read_cached(lp_ctx *lp, const char *url, struct lp_pkgs *pkgs,
		       int64_t *serial, int64_t *when)
{
	char *path = index_path(url), *text, *end, *p;
	size_t n, head = sizeof(HEAD) - 1;
	long long t = 0, siglen = 0;
	int r;

	memset(pkgs, 0, sizeof(*pkgs));
	if (!path)
		return lp_nomem(lp);
	r = lpf_read(lp, path, MAX_INDEX + 8192, &text, &n);
	free(path);
	if (r)
		return r;
	/* likepkg-index 1 <time> <length of the signature>\n */
	if (n > head && !memcmp(text, HEAD, head)) {
		t = strtoll(text + head, &end, 10);
		if (*end == ' ')
			siglen = strtoll(end + 1, &end, 10);
	}
	if (siglen <= 0 || *end != '\n' ||
	    (size_t)siglen > n - (size_t)(end + 1 - text)) {
		free(text);
		return lp_fail(lp, LP_EFORMAT, "the saved package list of %s "
			       "is damaged", url);
	}
	p = end + 1;
	n -= (size_t)(p - text) + (size_t)siglen;
	r = lp_verify_signature(lp, "the saved package list", p,
				(size_t)siglen, LP_SIGN_INDEX, p + siglen, n);
	if (!r)
		r = parse_index(lp, p + siglen, n, url, pkgs, serial);
	free(text);
	*when = t;
	return r;
}

void lp_index_free(struct lp_index *ix)
{
	if (!ix)
		return;
	lp_pkgs_free(&ix->pkgs);
	free(ix->stamp);
	free(ix);
}

/* Put the packages of one repository to the others: the newest version of
 * each stays, of equal ones the first repository's. */
static int merge(lp_ctx *lp, struct lp_pkgs *all, struct lp_pkgs *more)
{
	size_t old = all->n;

	for (size_t i = 0; i < more->n; i++) {
		struct lp_pkg *k = more->v[i], *have;
		struct lp_pkgs sorted = { .v = all->v, .n = old };

		if (strcmp(k->p.architecture, "x86_64") &&
		    strcmp(k->p.architecture, "noarch"))
			continue;
		have = lp_pkgs_find(&sorted, k->p.id);
		if (have) {
			if (lp_version_cmp(k->p.version, have->p.version) <= 0)
				continue;
			for (size_t m = 0; m < old; m++)
				if (all->v[m] == have)
					all->v[m] = lp_pkg_ref(k);
			lp_pkg_free(have);
			continue;
		}
		if (lp_pkgs_add(all, k))
			return lp_nomem(lp);
		lp_pkg_ref(k);
	}
	lp_pkgs_sort(all);
	return LP_OK;
}

/* What tells whether the index has to be read again: another process may
 * have fetched a new one. */
static char *index_stamp(lp_ctx *lp, const struct lp_strings *urls)
{
	struct lp_buf b = { 0 };

	lp_buf_add(&b, "", 0);
	for (size_t i = 0; i < urls->n; i++) {
		char *path = index_path(urls->v[i]);
		struct stat st;

		if (!path) {
			b.failed = 1;
			break;
		}
		if (lpf_lstat(lp, path, &st))
			memset(&st, 0, sizeof(st));
		lp_buf_fmt(&b, "%s %llu %lld %lld.%ld\n", urls->v[i],
			   (unsigned long long)st.st_ino,
			   (long long)st.st_size, (long long)st.st_mtime,
			   (long)st.st_mtim.tv_nsec);
		free(path);
	}
	if (b.failed)
		lp_buf_free(&b);
	return b.p;
}

int lp_index(lp_ctx *lp, const struct lp_index **out)
{
	struct lp_strings urls;
	struct lp_index *ix;
	char *stamp;
	int r = read_conf(lp, &urls);

	*out = NULL;
	if (r)
		return r;
	stamp = index_stamp(lp, &urls);
	if (stamp && lp->index && !strcmp(stamp, lp->index->stamp)) {
		free(stamp);
		lp_strings_free(&urls);
		*out = lp->index;
		return LP_OK;
	}
	ix = calloc(1, sizeof(*ix));
	if (!ix || !stamp) {
		free(ix);
		free(stamp);
		lp_strings_free(&urls);
		return lp_nomem(lp);
	}
	ix->stamp = stamp;
	for (size_t i = 0; i < urls.n && !r; i++) {
		int64_t serial, when = 0;
		struct lp_pkgs pkgs;

		r = read_cached(lp, urls.v[i], &pkgs, &serial, &when);
		if (r == LP_ENOTFOUND) {
			r = LP_OK;
			continue;
		}
		if (r && r != LP_ENOMEM) {
			/* As if it had never been fetched. */
			lp_warn(lp, "%s", lp->err);
			r = LP_OK;
			continue;
		}
		if (!r)
			r = merge(lp, &ix->pkgs, &pkgs);
		if (when > ix->time)
			ix->time = when;
		lp_pkgs_free(&pkgs);
	}
	lp_strings_free(&urls);
	if (r) {
		lp_index_free(ix);
		return r;
	}
	lp_index_free(lp->index);
	*out = lp->index = ix;
	return LP_OK;
}

int64_t lp_index_time(lp_ctx *lp)
{
	const struct lp_index *ix;

	return lp_index(lp, &ix) ? 0 : ix->time;
}

/* --- refreshing --------------------------------------------------------------- */

static int refresh_one(lp_ctx *lp, const char *url, lp_progress_fn fn,
		       void *data)
{
	struct lp_buf sig, text, file = { 0 };
	int64_t serial = 0, old = 0, when;
	struct lp_pkgs pkgs;
	char *path;
	int r;

	r = fetch_buf(lp, url, "index.json.sig", 4096, &sig, fn, data);
	if (r)
		return r;
	r = fetch_buf(lp, url, "index.json", MAX_INDEX, &text, fn, data);
	if (r) {
		lp_buf_free(&sig);
		return r;
	}
	r = lp_verify_signature(lp, "the package list", sig.p, sig.len,
				LP_SIGN_INDEX, text.p, text.len);
	if (!r)
		r = parse_index(lp, text.p, text.len, url, &pkgs, &serial);
	if (!r) {
		lp_pkgs_free(&pkgs);
		if (read_cached(lp, url, &pkgs, &old, &when) == LP_OK) {
			lp_pkgs_free(&pkgs);
			if (serial < old)
				r = lp_fail(lp, LP_ESIGNATURE,
					    "%s offers an older package list "
					    "than the one already in use",
					    url);
		}
	}
	if (!r) {
		lp_buf_fmt(&file, HEAD "%lld %zu\n", (long long)lp_now(lp),
			   sig.len);
		lp_buf_add(&file, sig.p, sig.len);
		lp_buf_add(&file, text.p, text.len);
		path = index_path(url);
		if (file.failed || !path)
			r = lp_nomem(lp);
		else if (lpf_replace(lp, path, file.p, file.len, 0644))
			r = lp_fail_sys(lp, "%s", path);
		free(path);
	}
	lp_buf_free(&file);
	lp_buf_free(&sig);
	lp_buf_free(&text);
	return r;
}

char *lp_picture_path(const char *id, const char *kind)
{
	return lp_fmt(LP_ICON_CACHE "/%s.%s.png", id, kind);
}

static int refresh_picture(lp_ctx *lp, const struct lp_pkg *k,
			   const char *kind, const char *sha,
			   struct lp_strings *keep, lp_progress_fn fn,
			   void *data)
{
	char *path, *name, hex[LP_SHA_HEX];
	unsigned char sum[LP_SHA_LEN];
	struct lp_buf b;
	int r;

	if (!sha[0])
		return LP_OK;
	path = lp_picture_path(k->p.id, kind);
	name = !strcmp(kind, "shot") ? lp_fmt("screenshots/%s.png", k->p.id) :
	       lp_fmt("icons/%s%s.png", k->p.id,
		      !strcmp(kind, "cde") ? "-cde" : "");
	if (!path || !name || lp_strings_add(keep, strrchr(path, '/') + 1)) {
		r = lp_nomem(lp);
		goto out;
	}
	r = LP_OK;
	if (!lpf_sha(lp, path, hex) && !strcmp(hex, sha))
		goto out;
	r = fetch_buf(lp, k->repo, name, MAX_PICTURE, &b, fn, data);
	if (r)
		goto out;
	if (lp_sha_mem(b.p, b.len, sum))
		r = lp_nomem(lp);
	lp_hex(hex, sum, LP_SHA_LEN);
	if (!r && strcmp(hex, sha))
		r = lp_fail(lp, LP_ECHECKSUM, "%s%s is not the picture the "
			    "package list names", k->repo, name);
	else if (!r && lpf_replace(lp, path, b.p, b.len, 0644))
		r = lp_fail_sys(lp, "%s", path);
	lp_buf_free(&b);
out:
	free(path);
	free(name);
	return r;
}

/* Remove what no longer belongs into a directory of the cache. */
static void sweep(lp_ctx *lp, const char *dir, const struct lp_strings *keep)
{
	struct lp_strings names;

	if (lpf_list(lp, dir, &names))
		return;
	for (size_t i = 0; i < names.n; i++) {
		char *path;

		if (lp_strings_has(keep, names.v[i]))
			continue;
		path = lp_fmt("%s/%s", dir, names.v[i]);
		if (path)
			lpf_unlink(lp, path);
		free(path);
	}
	lp_strings_free(&names);
}

int lp_refresh(lp_ctx *lp, lp_progress_fn fn, void *data)
{
	struct lp_strings urls, keep = { 0 };
	const struct lp_index *ix;
	int r, first = LP_OK, lock, missing = 0;
	char err[sizeof(lp->err)] = "";

	if (lp->read_only)
		return lp_fail(lp, LP_EPERM, "%s", lp_strerror(LP_EPERM));
	r = read_conf(lp, &urls);
	if (r)
		return r;
	if (!urls.n)
		return lp_fail(lp, LP_ENOTFOUND, "no package repository is "
			       "set up in " LP_REPO_CONF);
	lock = lp_lock_file(lp, "refresh");
	if (lock < 0) {
		lp_strings_free(&urls);
		return lock;
	}
	for (size_t i = 0; i < urls.n && first != LP_ECANCELLED; i++) {
		char *path = index_path(urls.v[i]);

		if (!path || lp_strings_add(&keep, strrchr(path, '/') + 1)) {
			free(path);
			first = lp_nomem(lp);
			break;
		}
		free(path);
		r = refresh_one(lp, urls.v[i], fn, data);
		if (r && !first) {
			first = r;
			memcpy(err, lp->err, sizeof(err));
		}
	}
	if (!first)
		sweep(lp, LP_INDEX_CACHE, &keep);
	lp_strings_free(&keep);
	lp_strings_free(&urls);
	r = first ? first : lp_index(lp, &ix);
	for (size_t i = 0; !r && i < ix->pkgs.n; i++) {
		const struct lp_pkg *k = ix->pkgs.v[i];
		const struct {
			const char *kind, *sha;
		} pic[] = {
			{ "icon", k->icon_sha },
			{ "cde", k->cde_sha },
			{ "shot", k->shot_sha },
		};

		for (size_t m = 0; m < LP_COUNT(pic) && !r; m++) {
			r = refresh_picture(lp, k, pic[m].kind, pic[m].sha,
					    &keep, fn, data);
			/* Without a picture a package is still a package. */
			if (r && r != LP_ECANCELLED && r != LP_ENOMEM) {
				if (!missing++)
					lp_warn(lp, "%s", lp->err);
				r = LP_OK;
			}
		}
	}
	if (!r)
		sweep(lp, LP_ICON_CACHE, &keep);
	lp_strings_free(&keep);
	close(lock);
	if (first)
		memcpy(lp->err, err, sizeof(err));
	return r;
}
