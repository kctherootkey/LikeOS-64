/*
 * fuzz.c - damaged input for everything that reads what others wrote
 *
 *	fuzz TARGET ROOT SEED RUNS FILE...
 *
 * Changes the files at random and hands them to one reader.  Nothing is
 * expected but that the reader returns, says something when it refuses, and
 * keeps the sanitizers quiet.  An input that ends the process is left at
 * ROOT/last.  TARGET:
 *
 * zip	an archive: opened, and every entry unpacked
 * pkg	a signed package: none is accepted that has another name, mode or
 *	byte of contents in it than the one that was signed
 * json, manifest, sums, sign, proto, version	texts
 * request	a line somebody sends to the package service
 * journal	the record of a transaction, then the state files; recovery
 *	must not touch anything outside the engine's own places
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "likepkg/proto.h"
#include "likepkgd.h"
#include "lp_internal.h"

static uint64_t g_rand;
static int g_nseeds;	/* the first inputs are the good ones */

static unsigned rnd(unsigned n)
{
	g_rand ^= g_rand << 13;
	g_rand ^= g_rand >> 7;
	g_rand ^= g_rand << 17;
	return (unsigned)(g_rand % n);
}

static void fail(const char *text)
{
	printf("fuzz: %s\n", text);
	fflush(stdout);
	abort();
}

struct input {
	unsigned char *p;
	size_t n;
};

static struct input load(const char *path)
{
	struct input in = { NULL, 0 };
	int fd = open(path, O_RDONLY);
	struct stat st;

	if (fd < 0 || fstat(fd, &st))
		fail(path);
	in.p = malloc((size_t)st.st_size + 1);
	if (read(fd, in.p, (size_t)st.st_size) != st.st_size)
		fail(path);
	in.n = (size_t)st.st_size;
	close(fd);
	return in;
}

/* A changed copy, in a block of exactly its size so that a read behind the
 * end is seen. */
static struct input mutate(const struct input *in, const struct input *other)
{
	static const unsigned char odd[] = { 0, 1, 0x7f, 0x80, 0xff, ' ', '\n',
					     '"', '\\', '/', '.', '%', '=',
					     '-', '0', '9', '{', ']' };
	size_t cap = in->n + other->n + 4096, n = in->n;
	unsigned char *p = malloc(cap), *r;
	struct input out;

	memcpy(p, in->p, n);
	for (unsigned k = rnd(3) + 1; k--;) {
		size_t at = n ? rnd((unsigned)n) : 0, len;

		switch (rnd(9)) {
		case 0:
			if (n)
				p[at] ^= (unsigned char)(1u << rnd(8));
			break;
		case 1:
			if (n)
				p[at] = (unsigned char)rnd(256);
			break;
		case 2:
			if (n)
				p[at] = odd[rnd(sizeof(odd))];
			break;
		case 3:		/* cut something out */
			len = n - at < 32 ? n - at : rnd(32);
			memmove(p + at, p + at + len, n - at - len);
			n -= len;
			break;
		case 4:		/* something twice */
			len = rnd(64);
			if (len > n - at)
				len = n - at;
			if (n + len > cap)
				break;
			memmove(p + at + len, p + at, n - at);
			n += len;
			break;
		case 5:		/* a number's edge */
			if (n - at >= 4) {
				static const uint32_t v[] = {
					0, 1, 0xffff, 0x10000, 0x7fffffff,
					0x80000000u, 0xfffffffeu, 0xffffffffu
				};
				uint32_t x = v[rnd(8)];

				memcpy(p + at, &x, rnd(2) ? 4 : 2);
			}
			break;
		case 6:		/* a piece of another one */
			if (other->n) {
				size_t from = rnd((unsigned)other->n);

				len = rnd(200);
				if (len > other->n - from)
					len = other->n - from;
				if (len > n - at)
					len = n - at;
				memcpy(p + at, other->p + from, len);
			}
			break;
		case 7:		/* the end is missing */
			if (rnd(4) == 0)
				n = at;
			break;
		case 8: {	/* two bytes change places */
			size_t b = n ? rnd((unsigned)n) : 0;
			unsigned char c;

			if (!n)
				break;
			c = p[at];
			p[at] = p[b];
			p[b] = c;
			break;
		}
		}
	}
	r = malloc(n ? n : 1);
	memcpy(r, p, n);
	free(p);
	out.p = r;
	out.n = n;
	return out;
}

/* --- the readers ---------------------------------------------------------------- */

static int drop(void *data, const void *p, size_t n)
{
	(void)p;
	*(uint64_t *)data += n;
	return LP_OK;
}

static int memory_file(const struct input *in)
{
	int fd = memfd_create("fuzz", MFD_CLOEXEC);

	if (fd < 0 || write(fd, in->p, in->n) != (ssize_t)in->n)
		fail("memfd");
	return fd;
}

static int do_zip(lp_ctx *lp, const struct input *in)
{
	int fd = memory_file(in), r;
	struct lp_zip z;

	r = lp_zip_open(lp, fd, &z);
	if (r) {
		close(fd);
		return r;
	}
	for (size_t i = 0; i < z.n; i++) {
		uint64_t got = 0;
		int e = lp_zip_unpack(lp, &z, &z.e[i], drop, &got);

		if (!e && got != z.e[i].usize)
			fail("an entry of another size");
		if (got > z.e[i].usize)
			fail("more than was announced");
		if (e)
			r = e;
	}
	lp_zip_close(&z);
	return r;
}

static int do_pkg(lp_ctx *lp, const struct input *in)
{
	struct lp_pkgfile *f = NULL;
	int r = lp_pkgfile_open(lp, memory_file(in), "x", &f);
	static unsigned char good[16][LP_SHA_LEN];
	static int ngood, calls;
	unsigned char sum[LP_SHA_LEN];
	struct lp_sha h;
	int known = 0;

	if (!r)
		r = lp_pkgfile_check(lp, f, NULL, NULL);
	if (!r) {
		lp_sha_begin(&h);
		for (size_t i = 0; i < f->zip.n; i++) {
			const struct lp_zent *e = &f->zip.e[i];

			lp_sha_add(&h, e->name, strlen(e->name) + 1);
			lp_sha_add(&h, &e->mode, sizeof(e->mode));
			lp_sha_add(&h, e->sha, sizeof(e->sha));
		}
		lp_sha_end(&h, sum);
		if (calls < g_nseeds && ngood < 16)
			memcpy(good[ngood++], sum, sizeof(sum));
		for (int i = 0; i < ngood; i++)
			known |= !memcmp(good[i], sum, sizeof(sum));
		if (!known)
			fail("a changed package was accepted");
	}
	calls++;
	lp_pkgfile_free(f);
	return r;
}

static int do_json(lp_ctx *lp, const struct input *in)
{
	struct lp_json_doc d;
	int r = lp_json_parse(lp, (const char *)in->p, in->n, &d);

	if (!r)
		lp_json_free(&d);
	return r;
}

static int do_manifest(lp_ctx *lp, const struct input *in)
{
	struct lp_pkg *k = NULL;
	int r = lp_manifest_read(lp, (const char *)in->p, in->n, "x", &k);

	for (size_t i = 0; !r && i < k->ninst; i++) {
		const char *p = k->inst[i].path;

		if (p[0] != '/' || strstr(p, "/../") || strstr(p, "//") ||
		    strchr(p, '\n') || k->inst[i].source[0] == '/' ||
		    !strncmp(k->inst[i].source, "../", 3) ||
		    strstr(k->inst[i].source, "/../"))
			fail(p);
	}
	if (!r) {
		char *d = lp_version_dir(&k->p, k->p.version);

		if (!d || !lp_is_version_dir(d))
			fail("a version directory of another shape");
		free(d);
	}
	lp_pkg_free(k);
	return r;
}

static int do_sums(lp_ctx *lp, const struct input *in)
{
	char *p = (char *)in->p;
	struct lp_sum s;
	int r;

	while ((r = lp_sum_next(&p, (char *)in->p + in->n, &s)) == 1)
		if (strlen(s.sha) != 64 || !s.path[0])
			fail("a line that is none");
	return r ? lp_fail(lp, LP_EFORMAT, "no list") : LP_OK;
}

static int do_sign(lp_ctx *lp, const struct input *in)
{
	return lp_verify_signature(lp, "x", (const char *)in->p, in->n,
				   LP_SIGN_PACKAGE, "x", 1);
}

static int do_proto(lp_ctx *lp, const struct input *in)
{
	char *line = malloc(in->n + 1), *tok[16], out[64];
	int n, r = LP_OK;

	memcpy(line, in->p, in->n);
	line[in->n] = '\0';
	n = lpp_split(line, tok, 16);
	for (int i = 0; i < n; i++) {
		const char *v = lpp_find(tok, n, i, "path", NULL);
		char back[256];
		uint64_t u;
		int64_t s;
		long k = lpp_decode(out, sizeof(out), v ? v : tok[i]);

		if (k >= 0 && ((size_t)k != strlen(out) || k >= 64))
			fail("a length that is wrong");
		if (k >= 0 && lpp_encode(back, sizeof(back), out, (size_t)k) >=
				      sizeof(back))
			fail("grew too much");
		if (k >= 0 && lpp_decode(back, sizeof(back), back) != k)
			fail("not the same way back");
		lpp_parse_u64(tok[i], UINT64_MAX, &u);
		lpp_parse_i64(tok[i], &s);
	}
	if (n < 0)
		r = lp_fail(lp, LP_EFORMAT, "no line");
	free(line);
	return r;
}

static int do_version(lp_ctx *lp, const struct input *in)
{
	char *a = malloc(in->n + 1), *b;

	memcpy(a, in->p, in->n);
	a[in->n] = '\0';
	b = strchr(a, '\n');
	if (b)
		*b++ = '\0';
	else
		b = a;
	if (lp_version_valid(a) && lp_version_valid(b)) {
		int x = lp_version_cmp(a, b), y = lp_version_cmp(b, a);

		if ((x < 0) != (y > 0) || (x > 0) != (y < 0) ||
		    lp_version_cmp(a, a))
			fail("no order");
	}
	if (lp_constraint_valid(b)) {
		char *min, *max;

		lp_constraint_match(b, "1.0");
		if (!lp_constraint_split(b, &min, &max)) {
			free(min);
			free(max);
		}
	}
	lp_id_valid(a);
	free(a);
	return lp ? LP_OK : LP_EINVAL;
}

/* What recovery may not lose, whatever a journal says */
static const char *const g_mine[] = { "/etc/passwd", "/usr/bin/other/x",
				      "/Applications/other/notes" };

static int do_journal(lp_ctx *lp, const struct input *in)
{
	static const char *const states[] = { "COMMITTING\n", "ROLLING_BACK\n",
					      "PREPARED\n", "COMMITTED\n" };
	const char *st = states[rnd(4)];
	unsigned char sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];
	struct lp_buf b = { 0 };
	size_t lines = 0;
	int r;

	/* With the right last line, or nothing behind it would be tried. */
	lp_buf_add(&b, in->p, in->n);
	if (!in->n || in->p[in->n - 1] != '\n')
		lp_buf_str(&b, "\n");
	for (size_t i = 0; i < b.len; i++)
		lines += b.p[i] == '\n';
	lp_sha_mem(b.p, b.len, sum);
	lp_hex(hex, sum, LP_SHA_LEN);
	lp_buf_fmt(&b, "end %zu %s\n", lines, hex);

	/* Each time the first one of its number */
	sqlite3_exec(lp->db, "DELETE FROM files; DELETE FROM previous;"
		     "DELETE FROM applications; DELETE FROM dependencies;"
		     "DELETE FROM provides; DELETE FROM leftovers;"
		     "DELETE FROM packages; DELETE FROM transactions;",
		     NULL, NULL, NULL);
	lpf_rmtree(lp, LP_TXN_DIR "/000007");
	if (lpf_mkdirs(lp, LP_TXN_DIR "/000007/staged", 0700) ||
	    lpf_mkdirs(lp, LP_TXN_DIR "/000007/backups", 0700) ||
	    lpf_replace(lp, LP_TXN_DIR "/000007/journal", b.p, b.len,
			0600) ||
	    lpf_replace(lp, LP_TXN_DIR "/000007/state", st, strlen(st), 0600))
		fail("the journal cannot be written");
	lp_buf_free(&b);
	r = lp_recover(lp, NULL);
	for (size_t i = 0; i < LP_COUNT(g_mine); i++)
		if (lpf_exists(lp, g_mine[i]) != 1)
			fail(g_mine[i]);
	return r;
}

/* A request is refused, or whole: everything it needs is there, and points
 * into the line. */
static int do_request(lp_ctx *lp, const struct input *in)
{
	char *line = malloc(in->n + 1);
	const char *why, *texts[3];
	struct request rq;

	memcpy(line, in->p, in->n);
	line[in->n] = '\0';
	why = request_parse(line, &rq);
	if (why) {
		snprintf(lp->err, sizeof(lp->err), "%s", why);
		free(line);
		return LP_EFORMAT;
	}
	texts[0] = rq.text;
	texts[1] = rq.id;
	texts[2] = rq.password;
	for (size_t i = 0; i < 3 + rq.nids; i++) {
		const char *s = i < 3 ? texts[i] : rq.ids[i - 3];

		if (s && (s < line || s + strlen(s) > line + in->n))
			fail("a value from elsewhere");
	}
	if (rq.fd != -1 || rq.uid || rq.busy || rq.authorized)
		fail("set by the client");
	if ((rq.verb == V_SEARCH) != !!rq.text ||
	    (rq.verb == V_AUTH) != !!rq.password ||
	    (rq.verb == V_LIST || rq.verb == V_SEARCH) != !!rq.what ||
	    ((rq.verb == V_INFO || rq.verb == V_FILES) &&
	     (!rq.id || rq.nids != 1)) ||
	    (rq.nids && rq.verb != V_PLAN && rq.verb != V_INFO &&
	     rq.verb != V_FILES))
		fail("half a request");
	if (rq.verb == V_PLAN && rq.op == P_ROLLBACK && rq.nids != 1)
		fail("a rollback of nothing");
	free(line);
	return LP_OK;
}

static const struct {
	const char *name;
	int (*fn)(lp_ctx *lp, const struct input *in);
} g_targets[] = {
	{ "zip", do_zip }, { "pkg", do_pkg }, { "json", do_json },
	{ "manifest", do_manifest }, { "sums", do_sums },
	{ "sign", do_sign }, { "proto", do_proto },
	{ "version", do_version }, { "journal", do_journal },
	{ "request", do_request },
};

int main(int argc, char **argv)
{
	struct lp_options opt = { 0 };
	int (*fn)(lp_ctx *, const struct input *) = NULL;
	struct input *seeds;
	long runs, accepted = 0;
	int nseeds = argc - 5, last;
	char path[4200];
	lp_ctx *lp;

	if (argc < 6)
		return 2;
	g_nseeds = nseeds;
	for (size_t i = 0; i < LP_COUNT(g_targets); i++)
		if (!strcmp(argv[1], g_targets[i].name))
			fn = g_targets[i].fn;
	if (!fn)
		return 2;
	opt.root = argv[2];
	g_rand = strtoull(argv[3], NULL, 10) * 2654435761u + 88172645463325252u;
	runs = atol(argv[4]);
	seeds = calloc((size_t)nseeds, sizeof(*seeds));
	for (int i = 0; i < nseeds; i++)
		seeds[i] = load(argv[5 + i]);
	if (lp_open(&opt, &lp))
		fail(lp_errmsg(lp));
	if (fn == do_journal)
		for (size_t i = 0; i < LP_COUNT(g_mine); i++) {
			char *d = strdup(g_mine[i]);

			*strrchr(d, '/') = '\0';
			if (lpf_mkdirs(lp, d, 0755) ||
			    lpf_replace(lp, g_mine[i], "x", 1, 0644))
				fail("setting up");
			free(d);
		}
	snprintf(path, sizeof(path), "%s/last", argv[2]);
	last = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	for (long i = 0; i < runs; i++) {
		const struct input *a = &seeds[rnd((unsigned)nseeds)];
		struct input in = i < nseeds ? mutate(&seeds[i], a) :
					       mutate(a, &seeds[rnd(
						       (unsigned)nseeds)]);
		int r;

		if (i < nseeds) {	/* and once as they are */
			free(in.p);
			in.n = seeds[i].n;
			in.p = malloc(in.n + 1);
			memcpy(in.p, seeds[i].p, in.n);
		}
		if (pwrite(last, in.p, in.n, 0) != (ssize_t)in.n ||
		    ftruncate(last, (off_t)in.n))
			fail("writing down the input");
		lp->err[0] = '\0';
		r = fn(lp, &in);
		if (r && !lp->err[0])
			fail("refused without a word");
		if (i < nseeds && r && fn != do_sign && fn != do_journal) {
			printf("%s: %s\n", argv[5 + i], lp->err);
			fail("a good one was refused");
		}
		accepted += !r;
		free(in.p);
	}
	close(last);
	unlink(path);
	lp_close(lp);
	for (int i = 0; i < nseeds; i++)
		free(seeds[i].p);
	free(seeds);
	printf("fuzz %s: %ld inputs, %ld accepted\n", argv[1], runs, accepted);
	return 0;
}
