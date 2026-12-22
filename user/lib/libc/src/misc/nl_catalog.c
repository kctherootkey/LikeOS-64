/*
 * Message catalogs: catopen(), catgets(), catclose().
 *
 * A catalog is mapped read-only and searched in place.  All numbers are
 * 32-bit big-endian:
 *
 *   offset 0   magic 0xff88ff89
 *          4   number of sets
 *          8   size of the file after this 20-byte header
 *         12   offset of the message table (from the end of the header)
 *         16   offset of the string pool (likewise)
 *         20   set table: { set id, message count, first message index },
 *              sorted by set id
 *              message table: { message id, length, string offset },
 *              sorted by message id within each set
 *              string pool: NUL-terminated strings
 *
 * Every offset and count is checked against the file before the catalog is
 * accepted, so a damaged file is refused at catopen() instead of read out
 * of bounds later.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <nl_types.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define CAT_MAGIC 0xff88ff89u
#define CAT_HDR 20u
#define CAT_ENT 12u
#define CAT_DEFAULT_PATH                              \
	"/usr/share/locale/%L/LC_MESSAGES/%N.cat:"    \
	"/usr/share/locale/%l/LC_MESSAGES/%N.cat"

static uint32_t be32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* Whether the mapped file is a well-formed catalog. */
static int cat_valid(const unsigned char *m, size_t size)
{
	uint32_t nsets, msgs_off, str_off, nmsgs_total;

	if (size < CAT_HDR || be32(m) != CAT_MAGIC ||
	    (uint64_t)be32(m + 8) + CAT_HDR != size)
		return 0;
	nsets = be32(m + 4);
	msgs_off = be32(m + 12);
	str_off = be32(m + 16);
	if ((uint64_t)nsets * CAT_ENT > msgs_off || msgs_off > str_off ||
	    (uint64_t)str_off + CAT_HDR > size)
		return 0;
	if ((str_off - msgs_off) % CAT_ENT)
		return 0;
	nmsgs_total = (str_off - msgs_off) / CAT_ENT;
	/* The string pool must end in a NUL, so no string runs off it. */
	if (str_off + CAT_HDR < size && m[size - 1] != '\0')
		return 0;
	for (uint32_t i = 0; i < nsets; i++) {
		const unsigned char *s = m + CAT_HDR + i * CAT_ENT;
		uint64_t first = be32(s + 8), n = be32(s + 4);
		if (first + n > nmsgs_total)
			return 0;
		for (uint64_t j = first; j < first + n; j++) {
			const unsigned char *e =
				m + CAT_HDR + msgs_off + j * CAT_ENT;
			if ((uint64_t)be32(e + 8) + str_off + CAT_HDR >= size)
				return 0;
		}
	}
	return 1;
}

static nl_catd cat_map(const char *path)
{
	struct stat st;
	void *m;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return (nl_catd)-1;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size < (off_t)CAT_HDR || st.st_size > (off_t)UINT32_MAX) {
		close(fd);
		return (nl_catd)-1;
	}
	m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED)
		return (nl_catd)-1;
	if (!cat_valid(m, (size_t)st.st_size)) {
		munmap(m, (size_t)st.st_size);
		return (nl_catd)-1;
	}
	return (nl_catd)m;
}

/* Append [s, s+n) to out; 0 if it does not fit. */
static int put(char *out, size_t *o, const char *s, size_t n)
{
	if (*o + n >= PATH_MAX)
		return 0;
	memcpy(out + *o, s, n);
	*o += n;
	return 1;
}

nl_catd catopen(const char *name, int oflag)
{
	const char *path, *locale, *p;
	char buf[PATH_MAX];

	if (!name || !*name) {
		errno = ENOENT;
		return (nl_catd)-1;
	}
	if (strchr(name, '/')) {
		nl_catd c = cat_map(name);
		if (c == (nl_catd)-1)
			errno = ENOENT;
		return c;
	}

	locale = (oflag & NL_CAT_LOCALE) ? setlocale(LC_MESSAGES, NULL) :
					   getenv("LANG");
	if (!locale || !*locale)
		locale = "C";
	path = (getuid() == geteuid() && getgid() == getegid()) ?
		       getenv("NLSPATH") :
		       NULL;
	if (!path || !*path)
		path = CAT_DEFAULT_PATH;

	/* Language, territory and codeset: language_territory.codeset@mod */
	size_t llen = strcspn(locale, "_.@");
	const char *terr = locale[llen] == '_' ? locale + llen + 1 : "";
	size_t tlen = locale[llen] == '_' ? strcspn(terr, ".@") : 0;
	const char *cs = strchr(locale, '.');
	size_t clen = cs ? strcspn(++cs, "@") : 0;

	for (p = path;;) {
		const char *end = strchr(p, ':');
		size_t o = 0;
		int ok = 1;

		if (!end)
			end = p + strlen(p);
		if (end == p) {
			ok = put(buf, &o, name, strlen(name));
		} else {
			for (const char *c = p; c < end && ok; c++) {
				if (*c != '%' || c + 1 >= end) {
					ok = put(buf, &o, c, 1);
					continue;
				}
				switch (*++c) {
				case 'N':
					ok = put(buf, &o, name, strlen(name));
					break;
				case 'L':
					ok = put(buf, &o, locale, strlen(locale));
					break;
				case 'l':
					ok = put(buf, &o, locale, llen);
					break;
				case 't':
					ok = put(buf, &o, terr, tlen);
					break;
				case 'c':
					ok = put(buf, &o, cs ? cs : "", clen);
					break;
				case '%':
					ok = put(buf, &o, "%", 1);
					break;
				default:
					ok = put(buf, &o, c - 1, 2);
					break;
				}
			}
		}
		if (ok) {
			nl_catd c;
			buf[o] = '\0';
			c = cat_map(buf);
			if (c != (nl_catd)-1)
				return c;
		}
		if (!*end)
			break;
		p = end + 1;
	}
	errno = ENOENT;
	return (nl_catd)-1;
}

static const unsigned char *find(const unsigned char *base, uint32_t n,
				 uint32_t id)
{
	uint32_t lo = 0, hi = n;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		uint32_t v = be32(base + (size_t)mid * CAT_ENT);
		if (v == id)
			return base + (size_t)mid * CAT_ENT;
		if (v < id)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

char *catgets(nl_catd catd, int set_id, int msg_id, const char *dflt)
{
	const unsigned char *m = catd;
	const unsigned char *set, *msg;

	if (catd == (nl_catd)-1 || !catd) {
		errno = EBADF;
		return (char *)dflt;
	}
	set = find(m + CAT_HDR, be32(m + 4), (uint32_t)set_id);
	if (!set) {
		errno = ENOMSG;
		return (char *)dflt;
	}
	msg = find(m + CAT_HDR + be32(m + 12) + (size_t)be32(set + 8) * CAT_ENT,
		   be32(set + 4), (uint32_t)msg_id);
	if (!msg) {
		errno = ENOMSG;
		return (char *)dflt;
	}
	return (char *)(m + CAT_HDR + be32(m + 16) + be32(msg + 8));
}

int catclose(nl_catd catd)
{
	const unsigned char *m = catd;

	if (catd == (nl_catd)-1 || !catd) {
		errno = EBADF;
		return -1;
	}
	munmap((void *)m, (size_t)be32(m + 8) + CAT_HDR);
	return 0;
}
