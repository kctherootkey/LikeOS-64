/*
 * zip.c - a strict reader of ZIP archives
 *
 * Accepts exactly what the package builder writes and nothing that two
 * readers could understand differently: the records have to follow one
 * another without gaps, and the directory at the end has to repeat the
 * header before each file.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <zlib.h>

#include "lp_internal.h"

#define MAX_ENTRIES 65534u	/* 65535 stands for "see the ZIP64 record" */
#define MAX_ARCHIVE ((uint64_t)2 << 30)
#define LOCAL_SIZE 30u
#define CENTRAL_SIZE 46u
#define END_SIZE 22u

static unsigned get16(const unsigned char *p)
{
	return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static uint32_t get32(const unsigned char *p)
{
	return get16(p) | (uint32_t)get16(p + 2) << 16;
}

static int broken(lp_ctx *lp, const char *why)
{
	return lp_fail(lp, LP_EFORMAT, "not a valid package: %s", why);
}

static int read_at(lp_ctx *lp, int fd, void *buf, size_t n, uint64_t off)
{
	char *p = buf;

	while (n) {
		ssize_t r = pread(fd, p, n, (off_t)off);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return lp_fail_sys(lp, "reading the package");
		}
		if (!r)
			return broken(lp, "it ends too early");
		p += r;
		n -= (size_t)r;
		off += (uint64_t)r;
	}
	return LP_OK;
}

static int name_ok(const char *s, size_t n)
{
	size_t start = 0;

	if (!n || n > LP_ENTRY_MAX || !lp_utf8_ok(s, n))
		return 0;
	for (size_t i = 0; i <= n; i++) {
		unsigned char c = i < n ? (unsigned char)s[i] : '/';

		if (c < 0x20 || c == 0x7f || c == '\\')
			return 0;
		if (c != '/')
			continue;
		if (i == start || i - start > 255 ||
		    (s[start] == '.' &&
		     (i - start == 1 ||
		      (i - start == 2 && s[start + 1] == '.'))))
			return 0;
		start = i + 1;
	}
	return 1;
}

/* Where an entry may stand: the fixed ones first and in their order, then
 * the tree.  Returns a rank that must not fall, 0 for a foreign name. */
static int rank(const char *name)
{
	static const char *const fixed[] = {
		"manifest.json", "checksums", "signature",
		"metadata/icon.png", "metadata/icon-cde.png",
		"metadata/screenshot.png", "metadata/LICENSE",
	};

	for (size_t i = 0; i < LP_COUNT(fixed); i++)
		if (!strcmp(name, fixed[i]))
			return (int)i + 1;
	if (strncmp(name, "files/", 6) ||
	    (!strncmp(name + 6, LP_META, sizeof(LP_META) - 1) &&
	     (name[5 + sizeof(LP_META)] == '/' ||
	      !name[5 + sizeof(LP_META)])))
		return 0;
	return 100;
}

static uint32_t size_limit(int rank)
{
	static const uint32_t limit[] = {
		0, 1u << 20, 64u << 20, 4096,
		4u << 20, 4u << 20, 4u << 20, 4u << 20,
	};

	return rank == 100 ? UINT32_MAX - 1 : limit[rank];
}

static int cmp_entry(const void *a, const void *b)
{
	return strcmp((*(struct lp_zent *const *)a)->name,
		      (*(struct lp_zent *const *)b)->name);
}

static const struct lp_zent *find_n(const struct lp_zip *z, const char *name,
				    size_t n)
{
	size_t lo = 0, hi = z->n;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const char *m = z->sorted[mid]->name;
		int d = strncmp(name, m, n);

		if (!d && m[n])
			d = -1;
		if (!d)
			return z->sorted[mid];
		if (d < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}

const struct lp_zent *lp_zip_find(const struct lp_zip *z, const char *name)
{
	return find_n(z, name, strlen(name));
}

static int check_names(lp_ctx *lp, struct lp_zip *z)
{
	z->sorted = malloc(z->n * sizeof(*z->sorted));
	if (!z->sorted)
		return lp_nomem(lp);
	for (size_t i = 0; i < z->n; i++)
		z->sorted[i] = &z->e[i];
	qsort(z->sorted, z->n, sizeof(*z->sorted), cmp_entry);
	for (size_t i = 1; i < z->n; i++)
		if (!strcmp(z->sorted[i - 1]->name, z->sorted[i]->name))
			return broken(lp, "a name appears twice");
	for (size_t i = 0; i < z->n; i++) {
		const char *name = z->e[i].name;

		for (const char *s = strchr(name, '/'); s;
		     s = strchr(s + 1, '/'))
			if (find_n(z, name, (size_t)(s - name)))
				return broken(lp, "a file is also a directory");
	}
	return LP_OK;
}

int lp_zip_open(lp_ctx *lp, int fd, struct lp_zip *z)
{
	unsigned char end[END_SIZE], loc[LOCAL_SIZE], *dir = NULL;
	char lname[LP_ENTRY_MAX];
	uint64_t pos = 0, dirpos, dirsize, p = 0, namelen = 0;
	int r, last = 0;
	struct stat st;

	memset(z, 0, sizeof(*z));
	z->fd = fd;
	if (fstat(fd, &st))
		return lp_fail_sys(lp, "reading the package");
	if (!S_ISREG(st.st_mode))
		return broken(lp, "not a file");
	z->size = (uint64_t)st.st_size;
	if (z->size < END_SIZE)
		return broken(lp, "it is too short");
	if (z->size > MAX_ARCHIVE)
		return broken(lp, "it is too large");
	r = read_at(lp, fd, end, sizeof(end), z->size - END_SIZE);
	if (r)
		return r;
	z->n = get16(end + 10);
	dirsize = get32(end + 12);
	dirpos = get32(end + 16);
	/* The comment's length is the last field: a comment would have put
	 * something else at this place. */
	if (get32(end) != 0x06054b50 || get16(end + 4) || get16(end + 6) ||
	    get16(end + 8) != z->n || get16(end + 20))
		return broken(lp, "no archive, or something follows its end");
	if (dirpos + dirsize != z->size - END_SIZE)
		return broken(lp, "its directory is not at the end");
	if (!z->n || dirsize < z->n * (uint64_t)CENTRAL_SIZE ||
	    dirsize > z->n * (uint64_t)(CENTRAL_SIZE + LP_ENTRY_MAX) ||
	    z->n > MAX_ENTRIES)
		return broken(lp, "wrong directory");
	dir = malloc(dirsize);
	if (!dir)
		return lp_nomem(lp);
	r = read_at(lp, fd, dir, dirsize, dirpos);
	if (r)
		goto out;
	/* Count first, to have the memory in one piece. */
	for (size_t i = 0; i < z->n; i++) {
		if (dirsize - p < CENTRAL_SIZE || get32(dir + p) != 0x02014b50 ||
		    dirsize - p - CENTRAL_SIZE < get16(dir + p + 28)) {
			r = broken(lp, "wrong directory");
			goto out;
		}
		namelen += get16(dir + p + 28) + 1u;
		p += CENTRAL_SIZE + get16(dir + p + 28);
	}
	if (p != dirsize) {
		r = broken(lp, "wrong number of files");
		goto out;
	}
	z->e = calloc(z->n, sizeof(*z->e));
	z->names = malloc(namelen);
	if (!z->e || !z->names) {
		r = lp_nomem(lp);
		goto out;
	}
	p = namelen = 0;
	for (size_t i = 0; i < z->n; i++) {
		const unsigned char *c = dir + p;
		struct lp_zent *e = &z->e[i];
		unsigned nl = get16(c + 28);
		char *name = z->names + namelen;
		int k;

		memcpy(name, c + CENTRAL_SIZE, nl);
		name[nl] = '\0';
		if (!name_ok(name, nl)) {
			r = broken(lp, "a wrong file name");
			goto out;
		}
		e->name = name;
		e->method = (uint16_t)get16(c + 10);
		e->crc = get32(c + 16);
		e->csize = get32(c + 20);
		e->usize = get32(c + 24);
		e->mode = get32(c + 38) >> 16;
		k = rank(name);
		if (!k || k < last || (i < 3 && k != (int)i + 1)) {
			r = lp_fail(lp, LP_EFORMAT, "not a valid package: "
				    "\"%.200s\" does not belong here", name);
			goto out;
		}
		last = k;
		if (get16(c + 4) != (3 << 8 | 20) || get16(c + 6) > 20 ||
		    (get16(c + 8) & ~0x0800u) || get16(c + 30) ||
		    get16(c + 32) || get16(c + 34) || get16(c + 36) ||
		    (get32(c + 38) & 0xffff) ||
		    (e->method != 0 && e->method != 8)) {
			r = lp_fail(lp, LP_EFORMAT, "not a valid package: "
				    "\"%.200s\" uses a feature that is not "
				    "allowed", name);
			goto out;
		}
		if ((e->mode != 0100644 && e->mode != 0100755 &&
		     e->mode != 0120777) ||
		    (k != 100 && e->mode != 0100644)) {
			r = lp_fail(lp, LP_EFORMAT, "not a valid package: "
				    "\"%.200s\" has the mode %o", name,
				    (unsigned)e->mode);
			goto out;
		}
		if (e->usize > size_limit(k) ||
		    (e->mode == 0120777 &&
		     (!e->usize || e->usize > LP_ENTRY_MAX)) ||
		    (!e->method && e->csize != e->usize)) {
			r = lp_fail(lp, LP_EFORMAT, "not a valid package: "
				    "\"%.200s\" has a wrong size", name);
			goto out;
		}
		if (get32(c + 42) != pos ||
		    pos + LOCAL_SIZE + nl + e->csize > dirpos) {
			r = broken(lp, "its files do not follow one another");
			goto out;
		}
		r = read_at(lp, fd, loc, sizeof(loc), pos);
		if (!r)
			r = read_at(lp, fd, lname, nl, pos + LOCAL_SIZE);
		if (r)
			goto out;
		/* version needed .. name length are the same fields in both */
		if (get32(loc) != 0x04034b50 || memcmp(loc + 4, c + 6, 24) ||
		    get16(loc + 28) || memcmp(lname, name, nl)) {
			r = lp_fail(lp, LP_EFORMAT, "not a valid package: "
				    "\"%.200s\" is described in two ways",
				    name);
			goto out;
		}
		e->data = pos + LOCAL_SIZE + nl;
		pos = e->data + e->csize;
		p += CENTRAL_SIZE + nl;
		namelen += nl + 1u;
	}
	if (pos != dirpos) {
		r = broken(lp, "something lies between its files");
		goto out;
	}
	if (z->n < 3) {
		r = broken(lp, "it is not complete");
		goto out;
	}
	r = check_names(lp, z);
out:
	free(dir);
	if (r) {
		z->fd = -1;	/* stays the caller's */
		lp_zip_close(z);
	}
	return r;
}

void lp_zip_close(struct lp_zip *z)
{
	if (z->fd >= 0)
		close(z->fd);
	free(z->e);
	free(z->sorted);
	free(z->names);
	memset(z, 0, sizeof(*z));
	z->fd = -1;
}

static int damaged(lp_ctx *lp, const struct lp_zent *e)
{
	return lp_fail(lp, LP_ECHECKSUM, "the package is damaged: %.200s",
		       e->name);
}

int lp_zip_unpack(lp_ctx *lp, const struct lp_zip *z, const struct lp_zent *e,
		  lp_sink sink, void *data)
{
	unsigned char *in = malloc(2 * LP_COPY_BUF);
	unsigned char *out = in + LP_COPY_BUF;
	uint64_t pos = e->data, left = e->csize, total = 0;
	uLong crc = crc32(0, NULL, 0);
	z_stream s;
	int r = LP_OK, z_end = 0;

	if (!in)
		return lp_nomem(lp);
	if (!e->method) {
		while (left && !r) {
			size_t n = left < LP_COPY_BUF ? (size_t)left :
							LP_COPY_BUF;

			r = read_at(lp, z->fd, in, n, pos);
			if (!r) {
				crc = crc32(crc, in, (uInt)n);
				r = sink(data, in, n);
			}
			pos += n;
			left -= n;
		}
		if (!r && crc != e->crc)
			r = damaged(lp, e);
		free(in);
		return r;
	}
	memset(&s, 0, sizeof(s));
	if (inflateInit2(&s, -15) != Z_OK) {
		free(in);
		return lp_nomem(lp);
	}
	while (!z_end) {
		size_t n;
		int zr;

		if (!s.avail_in && left) {
			n = left < LP_COPY_BUF ? (size_t)left : LP_COPY_BUF;
			r = read_at(lp, z->fd, in, n, pos);
			if (r)
				break;
			s.next_in = in;
			s.avail_in = (uInt)n;
			pos += n;
			left -= n;
		}
		s.next_out = out;
		s.avail_out = LP_COPY_BUF;
		zr = inflate(&s, Z_NO_FLUSH);
		n = LP_COPY_BUF - s.avail_out;
		if (zr == Z_MEM_ERROR) {
			r = lp_nomem(lp);
			break;
		}
		/* No progress means that the data ended before the stream. */
		if ((zr != Z_OK && zr != Z_STREAM_END) ||
		    n > e->usize - total) {
			r = damaged(lp, e);
			break;
		}
		z_end = zr == Z_STREAM_END;
		total += n;
		if (n) {
			crc = crc32(crc, out, (uInt)n);
			r = sink(data, out, n);
			if (r)
				break;
		}
	}
	if (!r && (total != e->usize || left || s.avail_in || crc != e->crc))
		r = damaged(lp, e);
	inflateEnd(&s);
	free(in);
	return r;
}

struct mem {
	char *p;
	size_t n, cap;
};

static int to_mem(void *data, const void *p, size_t n)
{
	struct mem *m = data;

	if (n > m->cap - m->n)
		return LP_EFORMAT;
	memcpy(m->p + m->n, p, n);
	m->n += n;
	return LP_OK;
}

int lp_zip_load(lp_ctx *lp, const struct lp_zip *z, const struct lp_zent *e,
		size_t max, char **out)
{
	struct mem m = { .cap = e->usize };
	int r;

	*out = NULL;
	if (e->usize > max)
		return lp_fail(lp, LP_EFORMAT, "%.200s is too large", e->name);
	m.p = malloc((size_t)e->usize + 1);
	if (!m.p)
		return lp_nomem(lp);
	r = lp_zip_unpack(lp, z, e, to_mem, &m);
	if (r) {
		free(m.p);
		return r;
	}
	m.p[m.n] = '\0';
	*out = m.p;
	return LP_OK;
}
