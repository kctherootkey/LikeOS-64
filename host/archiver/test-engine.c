// LikeOS Archiver: the engine's host test.
//
// Built by host/archiver/test-engine.sh against a host build of the same
// libarchive release as the port, and run with a host build of the same
// 7-Zip release (AR_7ZIP).  Every check runs in a sandbox folder of its
// own; nothing outside it is touched (the Trash is moved into it too).
//
//   test-engine SANDBOX SAMPLES
//
// SAMPLES holds the encrypted RAR samples (rar5_encrypted_filenames.rar,
// rar5_solid_encrypted.rar, rar4_encrypted.rar).
//
// Copyright (C) 2026 The LikeOS Project

#include "archiver/ar-engine.h"
#include "archiver/ar-private.h"
#include "backend/ex-archive.h"

#include <archive.h>
#include <archive_entry.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, fails;
static const char *sandbox, *samples;
static int case_no;

#define CHECK(c, ...)                                                        \
	do {                                                                 \
		checks++;                                                    \
		if (!(c)) {                                                  \
			fails++;                                             \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);                        \
			fputc('\n', stderr);                                 \
		}                                                            \
	} while (0)

/* ---- a drive that fails ------------------------------------------------------- */

/* From the drive_after-th write to a file on, every write and rename fails
 * with drive_error; folders under drive_unreadable cannot be opened. */
static int drive_error, drive_after, drive_writes;
static const char *drive_unreadable;

ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n);
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b);
DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path);

ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
	struct stat st;

	if (drive_error && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    ++drive_writes > drive_after) {
		errno = drive_error;
		return -1;
	}
	return __real_write(fd, buf, n);
}

int __wrap_rename(const char *a, const char *b)
{
	if (drive_error && drive_writes >= drive_after) {
		errno = drive_error;
		return -1;
	}
	return __real_rename(a, b);
}

DIR *__wrap_opendir(const char *path)
{
	if (drive_unreadable && g_str_has_prefix(path, drive_unreadable)) {
		errno = EIO;
		return NULL;
	}
	return __real_opendir(path);
}

/* ---- files ------------------------------------------------------------------ */

static char *path_join(const char *a, const char *b)
{
	return g_build_filename(a, b, NULL);
}

static void put(const char *dir, const char *name, const void *data, gssize len)
{
	char *p = path_join(dir, name);
	char *d = g_path_get_dirname(p);

	g_mkdir_with_parents(d, 0755);
	if (!g_file_set_contents(p, data, len < 0 ? (gssize)strlen(data) : len, NULL))
		fprintf(stderr, "cannot write %s\n", p);
	g_free(d);
	g_free(p);
}

static char *get(const char *dir, const char *name)
{
	char *p = path_join(dir, name);
	char *s = NULL;

	g_file_get_contents(p, &s, NULL, NULL);
	g_free(p);
	return s;
}

static gboolean exists(const char *dir, const char *name)
{
	char *p = path_join(dir, name);
	struct stat st;
	gboolean e = lstat(p, &st) == 0;

	g_free(p);
	return e;
}

/* A new empty folder for one case. */
static char *new_case(const char *what)
{
	char *name = g_strdup_printf("%03d-%s", ++case_no, what);
	char *p = path_join(sandbox, name);

	g_mkdir_with_parents(p, 0755);
	g_free(name);
	return p;
}

static void fill_random(char *buf, gsize n, guint32 seed)
{
	guint32 x = seed ? seed : 1;

	for (gsize i = 0; i < n; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		buf[i] = (char)(x >> 24);
	}
}

/* The tree every format is tried with. */
static void make_tree(const char *dir)
{
	char *root = path_join(dir, "proj");
	char *big = g_malloc(3 * 1024 * 1024);
	char *p;
	int fd;

	g_mkdir_with_parents(root, 0755);
	put(root, "hello.txt", "Hello", -1);
	put(root, "Ünïcødé ✓ name.txt", "unicode", -1);
	put(root, "with space/inner file.txt", "inner", -1);
	put(root, "new\nline.txt", "newline", -1);
	put(root, "empty.txt", "", 0);
	p = path_join(root, "empty dir");
	g_mkdir(p, 0755);
	g_free(p);
	p = path_join(root, "link-to-hello");
	if (symlink("hello.txt", p) != 0)
		perror("symlink");
	g_free(p);
	fill_random(big, 3 * 1024 * 1024, 7);
	put(root, "bin/random.bin", big, 3 * 1024 * 1024);
	put(root, "exec.sh", "#!/bin/sh\necho hi\n", -1);
	p = path_join(root, "exec.sh");
	chmod(p, 0755);
	g_free(p);
	/* Sparse: a hole of 32 MB and a few bytes at the end. */
	p = path_join(root, "sparse.img");
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		if (pwrite(fd, "END", 3, 32 * 1024 * 1024) != 3)
			perror("pwrite");
		close(fd);
	}
	g_free(p);
	g_free(big);
	g_free(root);
}

static gboolean same_file(const char *a, const char *b)
{
	char *x = NULL, *y = NULL;
	gsize nx = 0, ny = 0;
	gboolean same;

	g_file_get_contents(a, &x, &nx, NULL);
	g_file_get_contents(b, &y, &ny, NULL);
	same = x && y && nx == ny && memcmp(x, y, nx) == 0;
	g_free(x);
	g_free(y);
	return same;
}

/* Two trees hold the same names, kinds, contents, link targets and
 * permissions; `why' says where they differ. */
static gboolean same_tree(const char *a, const char *b, gboolean links,
			  GString *why)
{
	struct stat sa, sb;
	GDir *d;
	const char *n;
	gboolean same = TRUE;

	if (lstat(a, &sa) != 0 || lstat(b, &sb) != 0) {
		g_string_append_printf(why, "%s or %s missing; ", a, b);
		return FALSE;
	}
	if ((sa.st_mode & S_IFMT) != (sb.st_mode & S_IFMT)) {
		g_string_append_printf(why, "%s: kind differs; ", b);
		return FALSE;
	}
	if (S_ISLNK(sa.st_mode)) {
		char *ta = g_file_read_link(a, NULL), *tb = g_file_read_link(b, NULL);

		same = g_strcmp0(ta, tb) == 0;
		if (!same)
			g_string_append_printf(why, "%s: link differs; ", b);
		g_free(ta);
		g_free(tb);
		return same;
	}
	if (S_ISREG(sa.st_mode)) {
		if (!same_file(a, b)) {
			g_string_append_printf(why, "%s: content differs; ", b);
			return FALSE;
		}
		if ((sa.st_mode & 0777) != (sb.st_mode & 0777)) {
			g_string_append_printf(why, "%s: mode %o vs %o; ", b,
					       sa.st_mode & 0777, sb.st_mode & 0777);
			return FALSE;
		}
		return TRUE;
	}
	d = g_dir_open(a, 0, NULL);
	while (d && (n = g_dir_read_name(d))) {
		char *ca = path_join(a, n), *cb = path_join(b, n);
		struct stat st;

		if (!links && lstat(ca, &st) == 0 && S_ISLNK(st.st_mode)) {
			g_free(ca);
			g_free(cb);
			continue;
		}
		same = same_tree(ca, cb, links, why) && same;
		g_free(ca);
		g_free(cb);
	}
	if (d)
		g_dir_close(d);
	/* Nothing extra in b. */
	d = g_dir_open(b, 0, NULL);
	while (d && (n = g_dir_read_name(d))) {
		char *ca = path_join(a, n);
		struct stat st;

		if (lstat(ca, &st) != 0) {
			g_string_append_printf(why, "%s/%s: extra; ", b, n);
			same = FALSE;
		}
		g_free(ca);
	}
	if (d)
		g_dir_close(d);
	return same;
}

static int count_entries(const char *dir)
{
	GDir *d = g_dir_open(dir, 0, NULL);
	int n = 0;

	while (d && g_dir_read_name(d))
		n++;
	if (d)
		g_dir_close(d);
	return n;
}

/* No temporary file of ours anywhere under `dir'. */
static gboolean no_temps(const char *dir)
{
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *n;
	gboolean clean = TRUE;

	while (d && (n = g_dir_read_name(d))) {
		char *p = path_join(dir, n);
		struct stat st;

		if (g_str_has_prefix(n, AR_TEMP_PREFIX)) {
			fprintf(stderr, "  temp left: %s\n", p);
			clean = FALSE;
		} else if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
			clean = no_temps(p) && clean;
		}
		g_free(p);
	}
	if (d)
		g_dir_close(d);
	return clean;
}

static int sh(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static int sh(const char *fmt, ...)
{
	va_list ap;
	char *cmd;
	int st;

	va_start(ap, fmt);
	cmd = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	st = system(cmd);
	g_free(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- running jobs ------------------------------------------------------------- */

typedef struct {
	const char *pw[8]; /* the passwords given, in turn (NULL: cancel) */
	int npw;
	int pw_calls;
	gboolean pw_wrong[8];
	ArAnswer ans[8]; /* the answers to name conflicts, in turn */
	int nans;
	int conflict_calls;
	char asked[256]; /* the entries asked about, for messages */
	int cancel_at; /* percent; 0 = never */
	gboolean keep;
	int pause_at; /* percent: paused there for a moment */
	gboolean paused_still; /* the bar stood still while paused */
} Script;

static char *ask_password(ArJob *j, const char *archive, const char *entry,
			  gboolean wrong, gpointer data)
{
	Script *s = data;
	int i = s->pw_calls++;

	if (i < 8)
		s->pw_wrong[i] = wrong;
	if (i >= s->npw || !s->pw[i])
		return NULL;
	return g_strdup(s->pw[i]);
}

static ArAnswer ask_conflict(ArJob *j, const ArConflict *c, gpointer data)
{
	Script *s = data;
	int i = s->conflict_calls++;

	g_strlcat(s->asked, c->entry, sizeof(s->asked));
	g_strlcat(s->asked, "; ", sizeof(s->asked));
	return i < s->nans ? s->ans[i] : AR_ANSWER_NO;
}

static const ArHandler handler = { ask_password, ask_conflict, NULL };

static ArResult run(ArJob *j, Script *s, const char *what)
{
	ArProgress p = { 0 };
	guint64 last = 0;
	gboolean back = FALSE, over = FALSE, cancelled = FALSE, paused = FALSE;
	ArResult r;

	ar_job_start(j);
	while ((r = ar_job_result(j)) == AR_RESULT_RUNNING) {
		ar_job_get_progress(j, &p);
		if (p.done < last)
			back = TRUE;
		if (p.total && p.done > p.total)
			over = TRUE;
		last = p.done;
		if (s && p.total && p.phase == AR_PHASE_RUNNING) {
			guint64 pct = p.done * 100 / p.total;

			if (s->pause_at && !paused && pct >= (guint64)s->pause_at) {
				ArProgress q = { 0 };

				paused = TRUE;
				ar_job_set_paused(j, TRUE);
				g_usleep(100 * 1000);
				ar_job_get_progress(j, &p);
				g_usleep(300 * 1000);
				ar_job_get_progress(j, &q);
				s->paused_still = q.done == p.done && q.paused;
				ar_progress_clear(&q);
				ar_job_set_paused(j, FALSE);
			}
			if (s->cancel_at && !cancelled && pct >= (guint64)s->cancel_at) {
				cancelled = TRUE;
				ar_job_cancel(j, s->keep);
			}
		}
		ar_progress_clear(&p);
		g_usleep(500);
	}
	ar_job_wait(j);
	ar_job_get_progress(j, &p);
	CHECK(!back, "%s: the bar went back", what);
	CHECK(!over, "%s: the bar went past the end", what);
	if (r == AR_RESULT_OK || r == AR_RESULT_PARTIAL)
		CHECK(p.total > 0 && p.done == p.total,
		      "%s: the bar ended at %" G_GUINT64_FORMAT " of %" G_GUINT64_FORMAT,
		      what, p.done, p.total);
	ar_progress_clear(&p);
	if (r == AR_RESULT_FAILED && g_getenv("AR_TEST_VERBOSE"))
		fprintf(stderr, "  (%s: %s)\n", what, ar_job_error(j));
	return r;
}

static ArResult pack(char **inputs, const char *out, const char *format,
		     ArLevel level, const char *pw, ArEncryption enc,
		     gboolean names, ArUpdate update, ArBackend b, Script *s,
		     ArJob **keep)
{
	ArCreateOptions o = {
		.inputs = inputs,
		.output = (char *)out,
		.format = (char *)format,
		.level = level,
		.password = (char *)pw,
		.encryption = enc,
		.encrypt_names = names,
		.update = update,
		.backend = b,
	};
	ArJob *j = ar_job_new_create(&o, &handler, s);
	char *what = g_strdup_printf("pack %s", out);
	ArResult r = run(j, s, what);

	g_free(what);
	if (keep)
		*keep = j;
	else
		ar_job_unref(j);
	return r;
}

static ArResult unpack(const char *archive, const char *dest, gboolean sub,
		       ArPathMode paths, ArOverwrite ow, const char *pw,
		       ArBackend b, Script *s, ArJob **keep)
{
	ArExtractOptions o = {
		.archive = (char *)archive,
		.dest = (char *)dest,
		.subfolder = sub,
		.paths = paths,
		.overwrite = ow,
		.password = (char *)pw,
		.backend = b,
	};
	ArJob *j = ar_job_new_extract(&o, &handler, s);
	char *what = g_strdup_printf("unpack %s", archive);
	ArResult r = run(j, s, what);

	g_free(what);
	if (keep)
		*keep = j;
	else
		ar_job_unref(j);
	return r;
}

static const char *seven(void)
{
	return ar_7zip_program();
}

/* ---- detection and names ---------------------------------------------------------- */

static void test_detection(void)
{
	char *d = new_case("detect");
	static const struct {
		const char *name;
		const char *data;
		gsize len;
		ExArchiveType want;
	} cases[] = {
		{ "a.zip", "PK\3\4rest", 8, EX_ARCHIVE_ZIP },
		{ "empty.zip", "PK\5\6\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 22, EX_ARCHIVE_ZIP },
		{ "a.tar.gz", "\x1f\x8b\x08\0", 4, EX_ARCHIVE_TAR_GZ },
		{ "a.TGZ", "\x1f\x8b\x08\0", 4, EX_ARCHIVE_TAR_GZ },
		{ "a.gz", "\x1f\x8b\x08\0", 4, EX_ARCHIVE_GZ },
		{ "a.tar.xz", "\xfd" "7zXZ\0", 6, EX_ARCHIVE_TAR_XZ },
		{ "a.xz", "\xfd" "7zXZ\0", 6, EX_ARCHIVE_XZ },
		{ "a.tar.zst", "\x28\xb5\x2f\xfd", 4, EX_ARCHIVE_TAR_ZST },
		{ "a.zst", "\x28\xb5\x2f\xfd", 4, EX_ARCHIVE_ZST },
		{ "a.tar.bz2", "BZh9", 4, EX_ARCHIVE_TAR_BZ2 },
		{ "a.bz2", "BZh9", 4, EX_ARCHIVE_BZ2 },
		{ "a.7z", "7z\xbc\xaf\x27\x1c\0\4", 8, EX_ARCHIVE_7Z },
		{ "a.rar", "Rar!\x1a\x07\x01\0", 8, EX_ARCHIVE_RAR },
		{ "a.part1.rar", "Rar!\x1a\x07\0", 7, EX_ARCHIVE_RAR },
		{ "a.cpio", "070701", 6, EX_ARCHIVE_CPIO },
		{ "a.cab", "MSCF\0\0\0\0", 8, EX_ARCHIVE_CAB },
		/* name and content disagree: no archive */
		{ "photo.zip", "\x89PNG\r\n", 6, EX_ARCHIVE_NONE },
		{ "a.tar.gz", "BZh9", 4, EX_ARCHIVE_NONE },
		{ "report.docx", "PK\3\4rest", 8, EX_ARCHIVE_NONE },
		{ "notes.txt", "PK\3\4rest", 8, EX_ARCHIVE_NONE },
		{ "a.zip", "", 0, EX_ARCHIVE_NONE },
	};

	for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
		char *sub = g_strdup_printf("%zu", i);
		char *dir = path_join(d, sub);
		char *p = path_join(dir, cases[i].name);

		put(dir, cases[i].name, cases[i].data, (gssize)cases[i].len);
		CHECK(ex_archive_probe(p) == cases[i].want, "probe %s (case %zu)",
		      cases[i].name, i);
		g_free(p);
		g_free(dir);
		g_free(sub);
	}
	/* A tar archive by its header, an ISO image by its descriptor. */
	{
		char hdr[1024] = { 0 };
		char *iso = g_malloc0(40000);
		char *p;

		strcpy(hdr, "file.txt");
		memcpy(hdr + 257, "ustar", 5);
		put(d, "plain.tar", hdr, sizeof(hdr));
		p = path_join(d, "plain.tar");
		CHECK(ex_archive_probe(p) == EX_ARCHIVE_TAR, "probe plain.tar");
		g_free(p);
		memcpy(iso + 32769, "CD001", 5);
		put(d, "disc.iso", iso, 40000);
		p = path_join(d, "disc.iso");
		CHECK(ex_archive_probe(p) == EX_ARCHIVE_ISO, "probe disc.iso");
		g_free(p);
		g_free(iso);
	}
	/* A folder named like an archive is none. */
	{
		char *p = path_join(d, "folder.zip");

		g_mkdir(p, 0755);
		CHECK(ex_archive_probe(p) == EX_ARCHIVE_NONE, "probe a folder");
		g_free(p);
	}
	g_free(d);
}

static void test_names(void)
{
	char *d = new_case("names");
	static const char *const stems[][2] = {
		{ "photos.tar.gz", "photos" }, { "notes.txt.xz", "notes.txt" },
		{ "a.TGZ", "a" }, { "x.part1.rar", "x" }, { "x.part12.rar", "x" },
		{ "plain.zip", "plain" }, { ".zip", "archive" },
		{ "v1.2.3.tar.zst", "v1.2.3" }, { "noext", "noext" },
	};
	char *dir = NULL, *name = NULL;
	const char *fmt;

	for (gsize i = 0; i < G_N_ELEMENTS(stems); i++) {
		char *s = ex_archive_stem(stems[i][0]);

		CHECK(!strcmp(s, stems[i][1]), "stem of %s is %s", stems[i][0], s);
		g_free(s);
	}
	put(d, "photos.tar.gz", "x", -1);
	put(d, "photos (2).tar.gz", "x", -1);
	name = ex_archive_unique_name(d, "photos.tar.gz", ".tar.gz");
	CHECK(!strcmp(name, "photos (3).tar.gz"), "unique: %s", name);
	g_free(name);
	put(d, "doc", "x", -1);
	name = ex_archive_unique_name(d, "doc", "");
	CHECK(!strcmp(name, "doc (2)"), "unique folder: %s", name);
	g_free(name);

	/* What "Add to" makes. */
	put(d, "in/notes.txt", "n", -1);
	put(d, "in/folder/a", "a", -1);
	{
		char *f = g_build_filename(d, "in", "notes.txt", NULL);
		char *g = g_build_filename(d, "in", "folder", NULL);
		const char *one[] = { f };
		const char *dirs[] = { g };
		const char *both[] = { f, g };

		fmt = ex_archive_add_plan(one, 1, "xz", &dir, &name);
		CHECK(!strcmp(fmt, "xz") && !strcmp(name, "notes.txt.xz"),
		      "file + xz: %s %s", fmt, name);
		g_free(dir);
		g_free(name);
		fmt = ex_archive_add_plan(dirs, 1, "xz", &dir, &name);
		CHECK(!strcmp(fmt, "tar.xz") && !strcmp(name, "folder.tar.xz"),
		      "folder + xz: %s %s", fmt, name);
		g_free(dir);
		g_free(name);
		fmt = ex_archive_add_plan(both, 2, "zip", &dir, &name);
		CHECK(!strcmp(fmt, "zip") && !strcmp(name, "in.zip"),
		      "two items + zip: %s %s", fmt, name);
		g_free(dir);
		g_free(name);
		fmt = ex_archive_add_plan(one, 1, "tar.gz", &dir, &name);
		CHECK(!strcmp(name, "notes.txt.tar.gz"), "file + tar.gz: %s", name);
		g_free(dir);
		g_free(name);
		put(d, "in/notes.txt.zip", "z", -1);
		fmt = ex_archive_add_plan(one, 1, "zip", &dir, &name);
		CHECK(!strcmp(name, "notes.txt (2).zip"), "taken + zip: %s", name);
		g_free(dir);
		g_free(name);
		g_free(f);
		g_free(g);
	}
	/* Path safety. */
	{
		char *c;

		c = ar_clean_path("./a//b/./c");
		CHECK(c && !strcmp(c, "a/b/c"), "clean path");
		g_free(c);
		CHECK(!ar_clean_path("../x"), "dotdot refused");
		CHECK(!ar_clean_path("a/../../x"), "inner dotdot refused");
		CHECK(!ar_clean_path("/etc/passwd"), "absolute refused");
		CHECK(ar_link_is_safe("a/b", "c"), "sibling link");
		CHECK(ar_link_is_safe("a/b", "../c"), "link up inside");
		CHECK(!ar_link_is_safe("a/b", "../../c"), "link out");
		CHECK(!ar_link_is_safe("b", "/etc"), "absolute link");
		CHECK(!ar_link_is_safe("a/b", "x/../../../y"), "link out via x");
	}
	/* Levels. */
	CHECK(ar_level_offered("zip", AR_LEVEL_STORE), "zip store");
	CHECK(!ar_level_offered("tar.gz", AR_LEVEL_STORE), "gz has no store");
	CHECK(ar_level_offered("tar.xz", AR_LEVEL_ULTRA), "xz ultra");
	CHECK(!ar_level_offered("tar", AR_LEVEL_NORMAL), "tar has no levels");
	CHECK(ar_level_number("tar.zst", AR_LEVEL_ULTRA) == 19, "zstd ultra 19");
	g_free(d);
}

/* ---- round trips ------------------------------------------------------------------- */

typedef struct {
	const char *format;
	ArLevel level;
	const char *pw;
	ArEncryption enc;
	gboolean names;
	ArBackend pack_with, unpack_with;
	gboolean links; /* links come back as links */
	const char *check; /* a system tool's test of the archive, %s = it */
} Trip;

static void round_trip(const Trip *t)
{
	char *d = new_case(t->format);
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	char *ext = g_strdup_printf("%s%s%s", "proj.", t->format,
				    "");
	char *out = path_join(d, ext);
	char *dest = path_join(d, "dest");
	char *inputs[] = { in, NULL };
	Script s = { .pw = { t->pw }, .npw = t->pw ? 1 : 0 };
	ArResult r;
	char *what = g_strdup_printf("%s%s%s level %d (%s/%s)", t->format,
				     t->pw ? " encrypted" : "",
				     t->names ? " names" : "", t->level,
				     t->pack_with == AR_BACKEND_7ZIP ? "7zip" : "libarchive",
				     t->unpack_with == AR_BACKEND_7ZIP ? "7zip" :
									  "libarchive");

	make_tree(src);
	r = pack(inputs, out, t->format, t->level, t->pw, t->enc, t->names,
		 AR_UPDATE_OVERWRITE, t->pack_with, NULL, NULL);
	CHECK(r == AR_RESULT_OK, "%s: pack result %d", what, r);
	CHECK(ex_archive_probe(out) != EX_ARCHIVE_NONE, "%s: the archive is recognised",
	      what);
	if (t->check) {
		char *cmd = g_strdup_printf(t->check, out);

		CHECK(sh("%s >/dev/null 2>&1", cmd) == 0, "%s: '%s' accepts it", what,
		      cmd);
		g_free(cmd);
	}
	g_mkdir(dest, 0755);
	r = unpack(out, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
		   t->unpack_with, &s, NULL);
	CHECK(r == AR_RESULT_OK, "%s: unpack result %d", what, r);
	if (t->pw)
		CHECK(s.pw_calls >= 1 && !s.pw_wrong[0],
		      "%s: asked for the password once (%d)", what, s.pw_calls);
	{
		GString *why = g_string_new(NULL);
		char *back = path_join(dest, "proj");

		CHECK(same_tree(in, back, t->links, why), "%s: tree differs: %s", what,
		      why->str);
		g_string_free(why, TRUE);
		g_free(back);
	}
	CHECK(no_temps(d), "%s: temporary files left", what);
	g_free(what);
	g_free(ext);
	g_free(out);
	g_free(dest);
	g_free(in);
	g_free(src);
	g_free(d);
}

static void test_round_trips(void)
{
	char *aes_check = seven() ? g_strdup_printf("'%s' t -psecret %%s", seven()) : NULL;
	const Trip trips[] = {
		{ "zip", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "unzip -tq %s" },
		{ "zip", AR_LEVEL_STORE, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "unzip -tq %s" },
		{ "zip", AR_LEVEL_MAXIMUM, "secret", AR_ENCRYPT_AES256, FALSE,
		  AR_BACKEND_LIBARCHIVE, AR_BACKEND_LIBARCHIVE, TRUE, aes_check },
		{ "zip", AR_LEVEL_FAST, "secret", AR_ENCRYPT_ZIPCRYPTO, FALSE,
		  AR_BACKEND_LIBARCHIVE, AR_BACKEND_LIBARCHIVE, TRUE,
		  "unzip -tq -P secret %s" },
		{ "tar", AR_LEVEL_STORE, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar tf %s" },
		{ "tar.gz", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar tzf %s" },
		{ "tar.xz", AR_LEVEL_ULTRA, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar tJf %s" },
		{ "tar.xz", AR_LEVEL_FASTEST, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar tJf %s" },
		{ "tar.zst", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar --zstd -tf %s" },
		{ "tar.bz2", AR_LEVEL_FAST, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, TRUE, "tar tjf %s" },
		{ "7z", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_LIBARCHIVE, FALSE, NULL },
		/* Each backend reads the other's. */
		{ "tar", AR_LEVEL_STORE, NULL, 0, FALSE, AR_BACKEND_LIBARCHIVE,
		  AR_BACKEND_7ZIP, TRUE, NULL },
		{ "zip", AR_LEVEL_NORMAL, "secret", AR_ENCRYPT_AES256, FALSE,
		  AR_BACKEND_LIBARCHIVE, AR_BACKEND_7ZIP, TRUE, NULL },
		{ "7z", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_BACKEND_7ZIP,
		  AR_BACKEND_LIBARCHIVE, FALSE, NULL },
		{ "7z", AR_LEVEL_MAXIMUM, NULL, 0, FALSE, AR_BACKEND_7ZIP,
		  AR_BACKEND_7ZIP, TRUE, NULL },
		{ "7z", AR_LEVEL_STORE, "secret", 0, FALSE, AR_BACKEND_7ZIP,
		  AR_BACKEND_7ZIP, TRUE, NULL },
		{ "7z", AR_LEVEL_FAST, "secret", 0, TRUE, AR_BACKEND_7ZIP,
		  AR_BACKEND_7ZIP, TRUE, NULL },
	};

	for (gsize i = 0; i < G_N_ELEMENTS(trips); i++) {
		if ((trips[i].pack_with == AR_BACKEND_7ZIP ||
		     trips[i].unpack_with == AR_BACKEND_7ZIP) && !seven())
			continue;
		round_trip(&trips[i]);
	}
	g_free(aes_check);
}

/* One file compressed as itself, both ways. */
static void test_single_files(void)
{
	static const char *const fmts[] = { "gz", "xz", "zst", "bz2" };
	static const char *const tools[] = { "gzip -t %s", "xz -t %s",
					     "zstd -qt %s", "bzip2 -t %s" };

	for (gsize i = 0; i < G_N_ELEMENTS(fmts); i++) {
		char *d = new_case(fmts[i]);
		char *data = g_malloc(1500000);
		char *f, *out, *dest, *name;
		char *inputs[2] = { NULL, NULL };
		const ExArchiveFormat *xf = ex_archive_format(fmts[i]);
		ArResult r;

		fill_random(data, 1000000, 3);
		memset(data + 1000000, 'a', 500000);
		put(d, "src/data.bin", data, 1500000);
		f = g_build_filename(d, "src", "data.bin", NULL);
		inputs[0] = f;
		name = g_strconcat("data.bin", xf->ext, NULL);
		out = path_join(d, name);
		r = pack(inputs, out, fmts[i], AR_LEVEL_NORMAL, NULL, 0, FALSE,
			 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "%s: pack %d", fmts[i], r);
		CHECK(ex_archive_probe(out) != EX_ARCHIVE_NONE, "%s: recognised", fmts[i]);
		{
			char *cmd = g_strdup_printf(tools[i], out);

			CHECK(sh("%s >/dev/null 2>&1", cmd) == 0, "%s: '%s'", fmts[i], cmd);
			g_free(cmd);
		}
		/* "Unpack into folder" of a single file gives the file. */
		dest = path_join(d, "dest");
		g_mkdir(dest, 0755);
		r = unpack(out, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "%s: unpack %d", fmts[i], r);
		{
			char *back = path_join(dest, "data.bin");

			CHECK(same_file(f, back), "%s: content", fmts[i]);
			CHECK(count_entries(dest) == 1, "%s: one file, no folder", fmts[i]);
			g_free(back);
		}
		/* A folder cannot be one compressed file. */
		{
			char *dir = path_join(d, "src");
			char *in2[] = { dir, NULL };
			char *o2 = path_join(d, "dir.xz");

			r = pack(in2, o2, fmts[i], AR_LEVEL_NORMAL, NULL, 0, FALSE,
				 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
			CHECK(r == AR_RESULT_FAILED, "%s of a folder refused", fmts[i]);
			CHECK(!exists(d, "dir.xz"), "%s: nothing left", fmts[i]);
			g_free(dir);
			g_free(o2);
		}
		g_free(data);
		g_free(f);
		g_free(out);
		g_free(dest);
		g_free(name);
		g_free(d);
	}
}

/* Archives made by the system's own tools. */
static void test_foreign(void)
{
	char *d = new_case("foreign");
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	static const struct {
		const char *name;
		const char *cmd; /* in src */
		gboolean links;
	} made[] = {
		{ "gnu.tar.gz", "tar czf ../gnu.tar.gz proj", TRUE },
		{ "sparse.tar", "tar cSf ../sparse.tar proj", TRUE },
		{ "pax.tar.xz", "tar --format=pax -cJf ../pax.tar.xz proj", TRUE },
		{ "info.zip", "zip -qry ../info.zip proj", TRUE },
		{ "seven.7z", "%s a -bso0 -bsp0 -snl ../seven.7z proj", TRUE },
	};

	make_tree(src);
	for (gsize i = 0; i < G_N_ELEMENTS(made); i++) {
		char *dest = g_strdup_printf("%s/dest-%zu", d, i);
		char *arch = path_join(d, made[i].name);
		char *cmd = g_strdup_printf(made[i].cmd, seven() ? seven() : "false");
		GString *why = g_string_new(NULL);
		char *back;
		ArResult r;

		if (sh("cd '%s' && %s >/dev/null 2>&1", src, cmd) != 0) {
			fprintf(stderr, "  (skipped %s: tool missing)\n", made[i].name);
			goto next;
		}
		g_mkdir(dest, 0755);
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "%s: unpack %d", made[i].name, r);
		back = path_join(dest, "proj");
		CHECK(same_tree(in, back, made[i].links, why), "%s: %s", made[i].name,
		      why->str);
		g_free(back);
	next:
		g_string_free(why, TRUE);
		g_free(cmd);
		g_free(arch);
		g_free(dest);
	}
	/* The sparse file came back sparse (holes, not 32 MB of zeros). */
	{
		char *p = g_strdup_printf("%s/dest-1/proj/sparse.img", d);
		struct stat st;

		if (stat(p, &st) == 0)
			CHECK((guint64)st.st_blocks * 512 < 4 * 1024 * 1024,
			      "sparse file written with holes (%lld blocks)",
			      (long long)st.st_blocks);
		g_free(p);
	}
	g_free(in);
	g_free(src);
	g_free(d);
}

/* ---- empty, damaged, cut short ------------------------------------------------------------ */

static void test_empty_and_damaged(void)
{
	char *d = new_case("damaged");
	char *dest = path_join(d, "dest");
	char *p;
	ArResult r;
	ArJob *j;

	g_mkdir(dest, 0755);
	/* An empty zip and an empty tar unpack into nothing, fine. */
	put(d, "empty.zip", "PK\5\6\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 22);
	p = path_join(d, "empty.zip");
	r = unpack(p, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
		   AR_BACKEND_LIBARCHIVE, NULL, NULL);
	CHECK(r == AR_RESULT_OK, "empty zip: %d", r);
	CHECK(count_entries(dest) == 0, "empty zip: nothing made");
	g_free(p);
	{
		char z[10240] = { 0 };

		put(d, "empty.tar", z, sizeof(z));
		p = path_join(d, "empty.tar");
		r = unpack(p, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_LIBARCHIVE, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "empty tar: %d", r);
		g_free(p);
	}
	/* An empty folder packs into an archive holding one folder. */
	{
		char *e = path_join(d, "nothing");
		char *in[] = { e, NULL };
		char *o = path_join(d, "nothing.zip");

		g_mkdir(e, 0755);
		r = pack(in, o, "zip", AR_LEVEL_NORMAL, NULL, 0, FALSE,
			 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "empty folder zip: %d", r);
		g_free(e);
		g_free(o);
	}
	/* Cut short: a failure, not a crash, and no half file left. */
	{
		char *src = path_join(d, "src");
		char *in = path_join(src, "proj");
		char *inputs[] = { in, NULL };
		char *o = path_join(d, "cut.tar.gz");
		char *data = NULL;
		gsize n = 0;
		char *dest2 = path_join(d, "dest2");

		make_tree(src);
		pack(inputs, o, "tar.gz", AR_LEVEL_FASTEST, NULL, 0, FALSE,
		     AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		g_file_get_contents(o, &data, &n, NULL);
		g_file_set_contents(o, data, (gssize)(n / 2), NULL);
		g_mkdir(dest2, 0755);
		r = unpack(o, dest2, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_LIBARCHIVE, NULL, &j);
		CHECK(r == AR_RESULT_FAILED, "cut tar.gz: %d", r);
		CHECK(ar_job_error(j) != NULL, "cut tar.gz: a reason");
		CHECK(no_temps(dest2), "cut tar.gz: no half file");
		ar_job_unref(j);
		/* Damaged in the middle of a zip. */
		g_free(o);
		o = path_join(d, "bad.zip");
		pack(inputs, o, "zip", AR_LEVEL_STORE, NULL, 0, FALSE,
		     AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		g_free(data);
		g_file_get_contents(o, &data, &n, NULL);
		for (gsize i = n / 3; i < n / 3 + 4000 && i < n; i++)
			data[i] ^= 0x5a;
		g_file_set_contents(o, data, (gssize)n, NULL);
		r = unpack(o, dest2, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_LIBARCHIVE, NULL, &j);
		CHECK(r == AR_RESULT_PARTIAL || r == AR_RESULT_FAILED,
		      "damaged zip: %d", r);
		CHECK(ar_job_failures(j)->len > 0 || ar_job_error(j),
		      "damaged zip: reported");
		CHECK(no_temps(dest2), "damaged zip: no half file");
		ar_job_unref(j);
		g_free(data);
		g_free(o);
		g_free(in);
		g_free(src);
		g_free(dest2);
	}
	/* Not an archive at all. */
	put(d, "junk.tar.gz", "this is not compressed", -1);
	p = path_join(d, "junk.tar.gz");
	r = unpack(p, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
		   AR_BACKEND_AUTO, NULL, NULL);
	CHECK(r == AR_RESULT_FAILED, "junk: %d", r);
	CHECK(!exists(dest, "junk"), "junk: no folder left");
	g_free(p);
	g_free(dest);
	g_free(d);
}

/* ---- passwords ------------------------------------------------------------------------- */

static void test_passwords(void)
{
	char *d = new_case("passwords");
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	char *inputs[] = { in, NULL };
	static const struct {
		const char *format;
		ArEncryption enc;
		gboolean names;
		ArBackend b;
	} kinds[] = {
		{ "zip", AR_ENCRYPT_AES256, FALSE, AR_BACKEND_LIBARCHIVE },
		{ "zip", AR_ENCRYPT_ZIPCRYPTO, FALSE, AR_BACKEND_LIBARCHIVE },
		{ "7z", 0, FALSE, AR_BACKEND_7ZIP },
		{ "7z", 0, TRUE, AR_BACKEND_7ZIP },
	};

	make_tree(src);
	for (gsize k = 0; k < G_N_ELEMENTS(kinds); k++) {
		char *name = g_strdup_printf("p%zu.%s", k, kinds[k].format);
		char *o = path_join(d, name);
		const char *what = name;
		ArResult r;

		if (kinds[k].b == AR_BACKEND_7ZIP && !seven()) {
			g_free(name);
			g_free(o);
			continue;
		}
		r = pack(inputs, o, kinds[k].format, AR_LEVEL_FAST, "right horse",
			 kinds[k].enc, kinds[k].names, AR_UPDATE_OVERWRITE,
			 AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "%s: pack %d", what, r);
		/* Wrong, then right: asked twice, the second time "wrong". */
		{
			char *dest = g_strdup_printf("%s/d%zu-a", d, k);
			Script s = { .pw = { "wrong", "right horse" }, .npw = 2 };

			g_mkdir(dest, 0755);
			r = unpack(o, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
				   AR_BACKEND_AUTO, &s, NULL);
			CHECK(r == AR_RESULT_OK, "%s: wrong then right: %d", what, r);
			CHECK(s.pw_calls == 2 && !s.pw_wrong[0] && s.pw_wrong[1],
			      "%s: asked %d times (%d %d)", what, s.pw_calls,
			      s.pw_wrong[0], s.pw_wrong[1]);
			{
				char *back = path_join(dest, "proj");
				GString *why = g_string_new(NULL);

				CHECK(same_tree(in, back, TRUE, why), "%s: %s", what, why->str);
				g_string_free(why, TRUE);
				g_free(back);
			}
			CHECK(no_temps(dest), "%s: temps", what);
			g_free(dest);
		}
		/* Given up front: not asked. */
		{
			char *dest = g_strdup_printf("%s/d%zu-b", d, k);
			Script s = { 0 };

			g_mkdir(dest, 0755);
			r = unpack(o, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK,
				   "right horse", AR_BACKEND_AUTO, &s, NULL);
			CHECK(r == AR_RESULT_OK && s.pw_calls == 0, "%s: up front: %d %d",
			      what, r, s.pw_calls);
			g_free(dest);
		}
		/* Cancelled at the prompt: stopped, nothing left. */
		{
			char *dest = g_strdup_printf("%s/d%zu-c", d, k);
			Script s = { .pw = { NULL }, .npw = 1 };

			g_mkdir(dest, 0755);
			r = unpack(o, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
				   AR_BACKEND_AUTO, &s, NULL);
			CHECK(r == AR_RESULT_CANCELLED, "%s: cancel at the prompt: %d",
			      what, r);
			CHECK(count_entries(dest) == 0, "%s: nothing left after cancel",
			      what);
			g_free(dest);
		}
		g_free(name);
		g_free(o);
	}
	g_free(in);
	g_free(src);
	g_free(d);
}

static void test_rar(void)
{
	char *d = new_case("rar");
	static const struct {
		const char *file;
		const char *pw[3];
		int npw;
		ArResult want;
		int files; /* unpacked */
	} cases[] = {
		/* names encrypted: the listing needs the password */
		{ "rar5_encrypted_filenames.rar", { "nope", "password" }, 2,
		  AR_RESULT_OK, 4 },
		{ "rar5_solid_encrypted.rar", { "password" }, 1, AR_RESULT_OK, 4 },
		/* d.txt has another password: the rest unpacks, d.txt is
		 * reported */
		{ "rar4_encrypted.rar", { "password" }, 1, AR_RESULT_PARTIAL, 3 },
		{ "rar5_solid_encrypted.rar", { NULL }, 1, AR_RESULT_CANCELLED, 0 },
	};

	if (!seven()) {
		fprintf(stderr, "  (no 7-Zip: RAR skipped)\n");
		g_free(d);
		return;
	}
	for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
		char *arch = path_join(samples, cases[i].file);
		char *dest = g_strdup_printf("%s/%zu", d, i);
		Script s = { .npw = cases[i].npw };
		ArJob *j;
		ArResult r;

		memcpy(s.pw, cases[i].pw, sizeof(cases[i].pw));
		g_mkdir(dest, 0755);
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, &s, &j);
		CHECK(r == cases[i].want, "%s: result %d", cases[i].file, r);
		CHECK(ar_job_backend(j) == AR_BACKEND_7ZIP, "%s: through 7-Zip",
		      cases[i].file);
		CHECK(count_entries(dest) == cases[i].files, "%s: %d files",
		      cases[i].file, count_entries(dest));
		if (cases[i].files) {
			char *b = get(dest, "b.txt");

			CHECK(b && !strcmp(b, "This is from b.txt"), "%s: b.txt",
			      cases[i].file);
			g_free(b);
		}
		if (cases[i].npw == 2)
			CHECK(s.pw_calls == 2 && s.pw_wrong[1], "%s: asked again",
			      cases[i].file);
		CHECK(no_temps(dest) && count_entries(d) == (int)i + 1,
		      "%s: no stage left", cases[i].file);
		ar_job_unref(j);
		g_free(dest);
		g_free(arch);
	}
	g_free(d);
}

/* ---- attacks ------------------------------------------------------------------------------- */

static void add(struct archive *w, const char *name, int type, int perm,
		const char *link, const char *hardlink, const char *data)
{
	struct archive_entry *e = archive_entry_new();

	archive_entry_set_pathname(e, name);
	archive_entry_set_filetype(e, (unsigned)type);
	archive_entry_set_perm(e, (mode_t)perm);
	archive_entry_set_mtime(e, 1700000000, 0);
	if (link)
		archive_entry_set_symlink(e, link);
	if (hardlink)
		archive_entry_set_hardlink(e, hardlink);
	if (type == AE_IFCHR)
		archive_entry_set_rdev(e, makedev(1, 3));
	archive_entry_set_size(e, data ? (la_int64_t)strlen(data) : 0);
	archive_write_header(w, e);
	if (data)
		archive_write_data(w, data, strlen(data));
	archive_entry_free(e);
}

static void make_attack(const char *path, const char *outside, gboolean zip)
{
	struct archive *w = archive_write_new();
	char *abs = g_strdup_printf("%s/abs.txt", outside);

	if (zip)
		archive_write_set_format_zip(w);
	else
		archive_write_set_format_pax_restricted(w);
	archive_write_open_filename(w, path);
	add(w, "ok.txt", AE_IFREG, 0644, NULL, NULL, "fine");
	add(w, "../evil1.txt", AE_IFREG, 0644, NULL, NULL, "evil");
	add(w, abs, AE_IFREG, 0644, NULL, NULL, "evil");
	add(w, "a/../../evil2.txt", AE_IFREG, 0644, NULL, NULL, "evil");
	add(w, "lnk", AE_IFLNK, 0777, outside, NULL, NULL);
	add(w, "lnk/through.txt", AE_IFREG, 0644, NULL, NULL, "evil");
	add(w, "rel", AE_IFLNK, 0777, "../outside", NULL, NULL);
	add(w, "rel/through2.txt", AE_IFREG, 0644, NULL, NULL, "evil");
	add(w, "good-link", AE_IFLNK, 0777, "ok.txt", NULL, NULL);
	if (!zip) {
		add(w, "hl", AE_IFREG, 0644, NULL, "/etc/passwd", NULL);
		add(w, "hl2", AE_IFREG, 0644, NULL, "../outside/x", NULL);
		add(w, "fifo", AE_IFIFO, 0644, NULL, NULL, NULL);
		add(w, "dev", AE_IFCHR, 0644, NULL, NULL, NULL);
	}
	add(w, "suid.sh", AE_IFREG, 06755, NULL, NULL, "#!/bin/sh\n");
	archive_write_close(w);
	archive_write_free(w);
	g_free(abs);
}

static void test_attacks(void)
{
	static const struct {
		const char *name;
		gboolean zip;
		ArBackend b;
	} kinds[] = {
		{ "attack.tar", FALSE, AR_BACKEND_LIBARCHIVE },
		{ "attack.zip", TRUE, AR_BACKEND_LIBARCHIVE },
		{ "attack.tar", FALSE, AR_BACKEND_7ZIP },
		{ "attack.zip", TRUE, AR_BACKEND_7ZIP },
	};

	for (gsize k = 0; k < G_N_ELEMENTS(kinds); k++) {
		char *d = new_case("attack");
		char *outside = path_join(d, "outside");
		char *dest = path_join(d, "dest");
		char *arch = path_join(d, kinds[k].name);
		char *what = g_strdup_printf("%s (%s)", kinds[k].name,
					     kinds[k].b == AR_BACKEND_7ZIP ? "7zip" :
									    "libarchive");
		ArJob *j;
		ArResult r;
		struct stat st;

		if (kinds[k].b == AR_BACKEND_7ZIP && !seven()) {
			g_free(d);
			g_free(outside);
			g_free(dest);
			g_free(arch);
			g_free(what);
			continue;
		}
		g_mkdir(outside, 0755);
		g_mkdir(dest, 0755);
		make_attack(arch, outside, kinds[k].zip);
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ALWAYS, NULL,
			   kinds[k].b, NULL, &j);
		CHECK(r == AR_RESULT_PARTIAL, "%s: partial (%d)", what, r);
		CHECK(count_entries(outside) == 0, "%s: something written outside",
		      what);
		CHECK(count_entries(d) == 3, "%s: something beside dest (%d)", what,
		      count_entries(d));
		CHECK(exists(dest, "ok.txt"), "%s: the good file", what);
		{
			char *l1 = path_join(dest, "lnk"), *l2 = path_join(dest, "rel");

			/* (A folder of that name may be made for the files
			 * the archive puts "inside" it.) */
			CHECK(lstat(l1, &st) != 0 || !S_ISLNK(st.st_mode),
			      "%s: the escaping link was made", what);
			CHECK(lstat(l2, &st) != 0 || !S_ISLNK(st.st_mode),
			      "%s: the relative escaping link", what);
			g_free(l1);
			g_free(l2);
		}
		CHECK(!exists(dest, "fifo") && !exists(dest, "dev"),
		      "%s: special files made", what);
		{
			char *p = path_join(dest, "suid.sh");

			CHECK(stat(p, &st) == 0 && !(st.st_mode & (S_ISUID | S_ISGID)),
			      "%s: set-id bits kept", what);
			g_free(p);
		}
		CHECK(ar_job_failures(j)->len >= 5, "%s: %u reported", what,
		      ar_job_failures(j)->len);
		if (g_getenv("AR_TEST_VERBOSE"))
			for (guint i = 0; i < ar_job_failures(j)->len; i++)
				fprintf(stderr, "    %s\n",
					(char *)ar_job_failures(j)->pdata[i]);
		CHECK(no_temps(d), "%s: temps", what);
		ar_job_unref(j);
		g_free(what);
		g_free(arch);
		g_free(dest);
		g_free(outside);
		g_free(d);
	}
}

/* ---- names taken ----------------------------------------------------------------------------- */

static void test_overwrite(ArBackend b, const char *format)
{
	struct {
		const char *what;
		ArOverwrite mode;
		ArAnswer ans[4];
		int nans;
		ArResult want;
		const char *hello; /* proj/hello.txt afterwards */
		const char *hello2; /* proj/hello (2).txt, or NULL: absent */
		int questions;
	} cases[] = {
		{ "always", AR_OVERWRITE_ALWAYS, { 0 }, 0, AR_RESULT_OK, "Hello", NULL, 0 },
		{ "skip", AR_OVERWRITE_SKIP, { 0 }, 0, AR_RESULT_OK, "OLD", NULL, 0 },
		{ "rename new", AR_OVERWRITE_RENAME_NEW, { 0 }, 0, AR_RESULT_OK, "OLD",
		  "Hello", 0 },
		{ "rename old", AR_OVERWRITE_RENAME_EXISTING, { 0 }, 0, AR_RESULT_OK,
		  "Hello", "OLD", 0 },
		{ "ask yes", AR_OVERWRITE_ASK, { AR_ANSWER_NO, AR_ANSWER_YES }, 2,
		  AR_RESULT_OK, "Hello", NULL, 2 },
		{ "ask no", AR_OVERWRITE_ASK, { AR_ANSWER_NO, AR_ANSWER_NO }, 2,
		  AR_RESULT_OK, "OLD", NULL, 2 },
		{ "ask yes all", AR_OVERWRITE_ASK, { AR_ANSWER_YES_ALL }, 1,
		  AR_RESULT_OK, "Hello", NULL, 1 },
		{ "ask no all", AR_OVERWRITE_ASK, { AR_ANSWER_NO_ALL }, 1, AR_RESULT_OK,
		  "OLD", NULL, 1 },
		{ "ask rename", AR_OVERWRITE_ASK, { AR_ANSWER_RENAME, AR_ANSWER_RENAME },
		  2, AR_RESULT_OK, "OLD", "Hello", 2 },
		{ "ask cancel", AR_OVERWRITE_ASK, { AR_ANSWER_CANCEL }, 1,
		  AR_RESULT_CANCELLED, "OLD", NULL, 1 },
	};
	char *d = new_case("overwrite");
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	char *inputs[] = { in, NULL };
	char *name = g_strdup_printf("proj.%s", format);
	char *arch = path_join(d, name);

	make_tree(src);
	pack(inputs, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE, AR_UPDATE_OVERWRITE,
	     AR_BACKEND_AUTO, NULL, NULL);
	for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
		char *dest = g_strdup_printf("%s/%zu", d, i);
		char *pd = path_join(dest, "proj");
		Script s = { .nans = cases[i].nans };
		char *h, *h2;
		ArResult r;
		char *what = g_strdup_printf("%s %s (%s)", format, cases[i].what,
					     b == AR_BACKEND_7ZIP ? "7zip" : "libarchive");

		memcpy(s.ans, cases[i].ans, sizeof(s.ans));
		put(pd, "hello.txt", "OLD", -1);
		put(pd, "empty.txt", "OLD", -1);
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, cases[i].mode, NULL, b,
			   &s, NULL);
		CHECK(r == cases[i].want, "%s: result %d", what, r);
		h = get(pd, "hello.txt");
		h2 = get(pd, "hello (2).txt");
		CHECK(h && !strcmp(h, cases[i].hello), "%s: hello.txt is %s (asked: %s)",
		      what, h, s.asked);
		CHECK(g_strcmp0(h2, cases[i].hello2) == 0, "%s: hello (2).txt is %s",
		      what, h2);
		CHECK(s.conflict_calls == cases[i].questions, "%s: %d questions", what,
		      s.conflict_calls);
		if (cases[i].want == AR_RESULT_CANCELLED)
			CHECK(count_entries(pd) == 2,
			      "%s: what the cancelled job made stays (%d)", what,
			      count_entries(pd));
		CHECK(no_temps(dest), "%s: temps", what);
		g_free(h);
		g_free(h2);
		g_free(what);
		g_free(pd);
		g_free(dest);
	}
	/* Never over the archive itself. */
	{
		char *d2 = path_join(d, "self");
		char *self = path_join(d2, "self.tar");
		struct archive *w = archive_write_new();
		char *before = NULL, *after = NULL;
		ArResult r;

		g_mkdir(d2, 0755);
		archive_write_set_format_pax_restricted(w);
		archive_write_open_filename(w, self);
		add(w, "self.tar", AE_IFREG, 0644, NULL, NULL, "not the archive");
		archive_write_close(w);
		archive_write_free(w);
		g_file_get_contents(self, &before, NULL, NULL);
		r = unpack(self, d2, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ALWAYS, NULL, b,
			   NULL, NULL);
		g_file_get_contents(self, &after, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "self: %d", r);
		CHECK(before && after && !strcmp(before, after), "self: archive changed");
		{
			char *n = get(d2, "self (2).tar");

			CHECK(n && !strcmp(n, "not the archive"), "self: renamed entry");
			g_free(n);
		}
		g_free(before);
		g_free(after);
		g_free(self);
		g_free(d2);
	}
	g_free(name);
	g_free(arch);
	g_free(in);
	g_free(src);
	g_free(d);
}

/* ---- the smart folder, no paths ----------------------------------------------------------------- */

static void test_folders(ArBackend b, const char *format)
{
	char *d = new_case("folders");
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	char *arch, *dest, *name;
	ArResult r;
	ArJob *j;

	make_tree(src);
	put(src, "other/x.txt", "x", -1);
	put(src, "loose.txt", "loose", -1);
	dest = path_join(d, "dest");
	g_mkdir(dest, 0755);

	/* One folder named like the archive: not nested twice. */
	{
		char *inputs[] = { in, NULL };

		name = g_strdup_printf("proj.%s", format);
		arch = path_join(d, name);
		pack(inputs, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE,
		     AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL, b,
			   NULL, &j);
		CHECK(r == AR_RESULT_OK, "smart %s: %d", format, r);
		CHECK(exists(dest, "proj/hello.txt") && !exists(dest, "proj/proj"),
		      "smart %s: proj/ not nested", format);
		CHECK(ar_job_output(j) && g_str_has_suffix(ar_job_output(j), "/proj"),
		      "smart %s: output %s", format, ar_job_output(j));
		ar_job_unref(j);
		/* Again: "proj (2)". */
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL, b,
			   NULL, NULL);
		CHECK(r == AR_RESULT_OK && exists(dest, "proj (2)/hello.txt") &&
			      !exists(dest, "proj (2)/proj"),
		      "smart %s: second time into proj (2)", format);
		g_free(arch);
		g_free(name);
	}
	/* One folder of another name: inside the archive's folder. */
	{
		char *o = path_join(src, "other");
		char *inputs[] = { o, NULL };

		name = g_strdup_printf("pack.%s", format);
		arch = path_join(d, name);
		pack(inputs, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE,
		     AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL, b,
			   NULL, NULL);
		CHECK(r == AR_RESULT_OK && exists(dest, "pack/other/x.txt"),
		      "smart %s: other/ kept inside pack/", format);
		g_free(arch);
		g_free(name);
		g_free(o);
	}
	/* Several items at the top: in the archive's folder. */
	{
		char *l = path_join(src, "loose.txt");
		char *o = path_join(src, "other");
		char *inputs[] = { l, o, NULL };

		name = g_strdup_printf("many.%s", format);
		arch = path_join(d, name);
		pack(inputs, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE,
		     AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL, b,
			   NULL, NULL);
		CHECK(r == AR_RESULT_OK && exists(dest, "many/loose.txt") &&
			      exists(dest, "many/other/x.txt"),
		      "smart %s: several items in many/", format);
		/* No paths: every file straight in. */
		{
			char *flat = path_join(d, "flat");

			g_mkdir(flat, 0755);
			r = unpack(arch, flat, FALSE, AR_PATHS_NONE, AR_OVERWRITE_ASK,
				   NULL, b, NULL, NULL);
			CHECK(r == AR_RESULT_OK && exists(flat, "x.txt") &&
				      exists(flat, "loose.txt") && !exists(flat, "other"),
			      "no paths %s", format);
			g_free(flat);
		}
		g_free(arch);
		g_free(name);
		g_free(l);
		g_free(o);
	}
	CHECK(no_temps(d), "folders %s: temps", format);
	g_free(dest);
	g_free(in);
	g_free(src);
	g_free(d);
}

/* ---- updating an archive ------------------------------------------------------------------------- */

static void test_update(const char *format)
{
	char *d = new_case("update");
	char *name = g_strdup_printf("u.%s", format);
	char *arch = path_join(d, name);
	char *a = g_build_filename(d, "src", "a.txt", NULL);
	char *b = g_build_filename(d, "src", "b.txt", NULL);
	char *c = g_build_filename(d, "src", "c.txt", NULL);
	char *first[] = { a, b, NULL };
	char *second[] = { a, c, NULL };
	static const struct {
		ArUpdate mode;
		gboolean newer; /* a.txt on disk newer than in the archive */
		const char *a;
		gboolean c;
	} cases[] = {
		{ AR_UPDATE_ADD_REPLACE, FALSE, "a2", TRUE },
		{ AR_UPDATE_UPDATE_ADD, FALSE, "a1", TRUE },
		{ AR_UPDATE_UPDATE_ADD, TRUE, "a2", TRUE },
		{ AR_UPDATE_FRESHEN, TRUE, "a2", FALSE },
		{ AR_UPDATE_OVERWRITE, FALSE, "a2", TRUE },
	};

	for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
		struct utimbuf;
		struct timespec ts[2];
		char *dest = g_strdup_printf("%s/dest%zu", d, i);
		char *got;
		ArResult r;

		unlink(arch);
		put(d, "src/a.txt", "a1", -1);
		put(d, "src/b.txt", "b1", -1);
		put(d, "src/c.txt", "c1", -1);
		r = pack(first, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE,
			 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "update %s: first pack %d", format, r);
		put(d, "src/a.txt", "a2", -1);
		/* a.txt on disk older, or newer, than the one packed. */
		ts[0].tv_sec = ts[1].tv_sec = cases[i].newer ? time(NULL) + 100 : 1000000;
		ts[0].tv_nsec = ts[1].tv_nsec = 0;
		utimensat(AT_FDCWD, a, ts, 0);
		r = pack(second, arch, format, AR_LEVEL_FAST, NULL, 0, FALSE,
			 cases[i].mode, AR_BACKEND_AUTO, NULL, NULL);
		CHECK(r == AR_RESULT_OK, "update %s mode %d: %d", format, cases[i].mode, r);
		g_mkdir(dest, 0755);
		unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ALWAYS, NULL,
		       AR_BACKEND_AUTO, NULL, NULL);
		got = get(dest, "a.txt");
		CHECK(got && !strcmp(got, cases[i].a), "update %s mode %d: a.txt %s",
		      format, cases[i].mode, got);
		g_free(got);
		CHECK(exists(dest, "b.txt") == (cases[i].mode != AR_UPDATE_OVERWRITE),
		      "update %s mode %d: b.txt kept", format, cases[i].mode);
		CHECK(exists(dest, "c.txt") == cases[i].c, "update %s mode %d: c.txt",
		      format, cases[i].mode);
		g_free(dest);
	}
	CHECK(no_temps(d), "update %s: temps", format);
	g_free(a);
	g_free(b);
	g_free(c);
	g_free(arch);
	g_free(name);
	g_free(d);
}

/* Items added into a folder of the archive (the viewer's Add, and files
 * dropped on its list): stored under that folder, replacing what has the
 * same name there and nothing else; encrypted like the rest when the
 * archive has a password; a link among them kept a link. */
static void test_into(const char *format, const char *pw)
{
	char *d = new_case("into");
	char *name = g_strdup_printf("i.%s", format);
	char *arch = path_join(d, name);
	char *docs = g_build_filename(d, "src", "docs", NULL);
	char *top = g_build_filename(d, "src", "top.txt", NULL);
	char *x = g_build_filename(d, "more", "x.txt", NULL);
	char *dir = g_build_filename(d, "more", "newdir", NULL);
	char *link = g_build_filename(dir, "link", NULL);
	char *first[] = { docs, top, NULL };
	char *second[] = { x, dir, NULL };
	char *dest = path_join(d, "dest");
	char *bare = path_join(d, "bare");
	ArCreateOptions o = {
		.inputs = second,
		.output = arch,
		.format = (char *)format,
		.level = AR_LEVEL_FAST,
		.password = (char *)pw,
		.update = AR_UPDATE_ADD_REPLACE,
		.into = (char *)"docs",
	};
	Script none = { 0 };
	ArJob *j;
	ArResult r;
	char *got;
	struct stat st;

	put(d, "src/docs/x.txt", "x1", -1);
	put(d, "src/docs/keep.txt", "keep", -1);
	put(d, "src/top.txt", "top", -1);
	put(d, "more/x.txt", "x2", -1);
	put(d, "more/newdir/inner.txt", "inner", -1);
	CHECK(symlink("inner.txt", link) == 0, "into %s: link made", format);
	r = pack(first, arch, format, AR_LEVEL_FAST, pw, 0, FALSE,
		 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
	CHECK(r == AR_RESULT_OK, "into %s: first pack %d", format, r);

	j = ar_job_new_create(&o, &handler, NULL);
	r = run(j, NULL, "into");
	if (r != AR_RESULT_OK && g_getenv("AR_TEST_VERBOSE"))
		fprintf(stderr, "  (into %s: %s)\n", format, ar_job_error(j));
	ar_job_unref(j);
	CHECK(r == AR_RESULT_OK, "into %s%s: add %d", format, pw ? " (password)" : "", r);

	g_mkdir(dest, 0755);
	r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ALWAYS, pw,
		   AR_BACKEND_AUTO, NULL, NULL);
	CHECK(r == AR_RESULT_OK, "into %s: unpack %d", format, r);
	got = get(dest, "docs/x.txt");
	CHECK(got && !strcmp(got, "x2"), "into %s: docs/x.txt replaced (%s)", format, got);
	g_free(got);
	got = get(dest, "docs/newdir/inner.txt");
	CHECK(got && !strcmp(got, "inner"), "into %s: docs/newdir/inner.txt (%s)",
	      format, got);
	g_free(got);
	CHECK(exists(dest, "docs/keep.txt"), "into %s: docs/keep.txt kept", format);
	CHECK(exists(dest, "top.txt"), "into %s: top.txt kept", format);
	CHECK(!exists(dest, "x.txt") && !exists(dest, "newdir"),
	      "into %s: nothing added at the top", format);
	{
		char *l = g_build_filename(dest, "docs", "newdir", "link", NULL);

		CHECK(lstat(l, &st) == 0 && S_ISLNK(st.st_mode),
		      "into %s: the link stays a link", format);
		g_free(l);
	}
	if (pw) {
		/* Without the password the new items do not come out. */
		g_mkdir(bare, 0755);
		r = unpack(arch, bare, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ALWAYS,
			   NULL, AR_BACKEND_AUTO, &none, NULL);
		CHECK(!exists(bare, "docs/newdir/inner.txt") ||
			      !(got = get(bare, "docs/newdir/inner.txt")) ||
			      strcmp(got, "inner") != 0,
		      "into %s: added items are encrypted (%d)", format, r);
	}
	CHECK(no_temps(d), "into %s: temps", format);
	{
		/* The stage of 7-Zip is gone again; the items themselves stay. */
		CHECK(g_file_test(x, G_FILE_TEST_EXISTS) &&
			      g_file_test(dir, G_FILE_TEST_IS_DIR),
		      "into %s: the inputs stay", format);
	}
	g_free(bare);
	g_free(dest);
	g_free(link);
	g_free(dir);
	g_free(x);
	g_free(top);
	g_free(docs);
	g_free(arch);
	g_free(name);
	g_free(d);
}

/* ---- stopping ------------------------------------------------------------------------------------- */

static void test_cancel(void)
{
	char *d = new_case("cancel");
	char *data = g_malloc(24 * 1024 * 1024);
	char *src = path_join(d, "src");
	char *in = path_join(src, "big");
	char *inputs[] = { in, NULL };
	char *arch = path_join(d, "big.tar.bz2");
	ArResult r;

	fill_random(data, 24 * 1024 * 1024, 11);
	for (int i = 0; i < 4; i++) {
		char *n = g_strdup_printf("part%d.bin", i);

		put(in, n, data + i * 6 * 1024 * 1024, 6 * 1024 * 1024);
		g_free(n);
	}
	/* Packing, cancelled: no archive, no temporary file. */
	{
		Script s = { .cancel_at = 30 };
		char *o = path_join(d, "cancelled.tar.bz2");

		r = pack(inputs, o, "tar.bz2", AR_LEVEL_FASTEST, NULL, 0, FALSE,
			 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, &s, NULL);
		CHECK(r == AR_RESULT_CANCELLED, "cancel packing: %d", r);
		CHECK(!exists(d, "cancelled.tar.bz2") && no_temps(d),
		      "cancel packing: leftovers");
		g_free(o);
	}
	/* Paused: the bar stands still. */
	{
		Script s = { .pause_at = 20 };

		r = pack(inputs, arch, "tar.bz2", AR_LEVEL_FASTEST, NULL, 0, FALSE,
			 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, &s, NULL);
		CHECK(r == AR_RESULT_OK, "pack big: %d", r);
		CHECK(s.paused_still, "paused packing moved on");
	}
	/* Unpacking, cancelled: the new folder goes. */
	{
		char *dest = path_join(d, "dest");
		Script s = { .cancel_at = 40 };

		g_mkdir(dest, 0755);
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, &s, NULL);
		CHECK(r == AR_RESULT_CANCELLED, "cancel unpacking: %d", r);
		CHECK(count_entries(dest) == 0, "cancel unpacking: folder left");
		/* Into an existing folder: only what the job made goes. */
		put(dest, "mine.txt", "mine", -1);
		s.cancel_at = 60;
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, &s, NULL);
		CHECK(r == AR_RESULT_CANCELLED, "cancel unpacking here: %d", r);
		CHECK(count_entries(dest) == 1 && exists(dest, "mine.txt"),
		      "cancel unpacking here: left %d", count_entries(dest));
		/* Cancelled, keeping what was unpacked. */
		s.cancel_at = 60;
		s.keep = TRUE;
		r = unpack(arch, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_AUTO, &s, NULL);
		CHECK(r == AR_RESULT_CANCELLED && exists(dest, "big/part0.bin"),
		      "cancel keeping: %d", r);
		CHECK(no_temps(dest), "cancel keeping: no half file");
		/* Paused while unpacking. */
		{
			Script p = { .pause_at = 30 };
			char *d3 = path_join(d, "dest3");

			g_mkdir(d3, 0755);
			r = unpack(arch, d3, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
				   AR_BACKEND_AUTO, &p, NULL);
			CHECK(r == AR_RESULT_OK && p.paused_still, "pause unpacking: %d %d",
			      r, p.paused_still);
			g_free(d3);
		}
		g_free(dest);
	}
	/* 7-Zip: stopped and resumed, then cancelled; its folder goes. */
	if (seven()) {
		char *z = path_join(d, "big.7z");
		char *dest = path_join(d, "dest7");
		Script s = { .pause_at = 10, .cancel_at = 50 };

		sh("cd '%s' && '%s' a -bso0 -bsp0 -m0=BZip2 -mx=1 '%s' big", src,
		   seven(), z);
		g_mkdir(dest, 0755);
		r = unpack(z, dest, FALSE, AR_PATHS_FULL, AR_OVERWRITE_ASK, NULL,
			   AR_BACKEND_7ZIP, &s, NULL);
		CHECK(r == AR_RESULT_CANCELLED, "7-Zip cancel: %d", r);
		CHECK(s.paused_still, "7-Zip pause: moved on");
		CHECK(count_entries(dest) == 0 && no_temps(d), "7-Zip cancel: leftovers");
		/* Packing with 7-Zip, cancelled. */
		{
			Script c = { .cancel_at = 20 };
			char *o = path_join(d, "c7.7z");

			r = pack(inputs, o, "7z", AR_LEVEL_ULTRA, NULL, 0, FALSE,
				 AR_UPDATE_OVERWRITE, AR_BACKEND_7ZIP, &c, NULL);
			CHECK(r == AR_RESULT_CANCELLED, "7-Zip pack cancel: %d", r);
			CHECK(!exists(d, "c7.7z") && no_temps(d), "7-Zip pack cancel: leftovers");
			g_free(o);
		}
		g_free(z);
		g_free(dest);
	}
	g_free(data);
	g_free(arch);
	g_free(in);
	g_free(src);
	g_free(d);
}

/* ---- a drive that stops taking data ---------------------------------------------------- */

/* The job ends there, says why, and does not go through every entry left as
 * if the unpacking were still getting somewhere. */
static void test_drive_errors(void)
{
	static const struct {
		int err, after;
		const char *says;
	} cases[] = {
		{ ENOSPC, 7, "The drive is full" },
		{ EROFS, 7, "read-only" },
		{ EIO, 7, "reports an error" },
		{ EUCLEAN, 7, "reports an error" },
		/* before the first byte, and between a file's data and its
		 * move into place */
		{ EROFS, 0, "read-only" },
	};
	char *d = new_case("drive");
	char *src = path_join(d, "src"), *in = path_join(src, "photos");
	char *arch = path_join(d, "photos.zip");
	char *inputs[] = { in, NULL };
	char *data = g_malloc(300 * 1024);
	ArResult r;

	fill_random(data, 300 * 1024, 5);
	for (int i = 0; i < 40; i++) {
		char *n = g_strdup_printf("IMG_%04d.JPG", i);

		put(in, n, data, 300 * 1024 - i);
		g_free(n);
	}
	r = pack(inputs, arch, "zip", AR_LEVEL_FASTEST, NULL, 0, FALSE,
		 AR_UPDATE_OVERWRITE, AR_BACKEND_AUTO, NULL, NULL);
	CHECK(r == AR_RESULT_OK, "pack photos: %d", r);
	for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
		char *n = g_strdup_printf("dest%u", i), *dest = path_join(d, n);
		ArJob *j = NULL;
		const char *e;

		g_mkdir(dest, 0755);
		drive_writes = 0;
		drive_after = cases[i].after;
		drive_error = cases[i].err;
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK,
			   NULL, AR_BACKEND_LIBARCHIVE, NULL, &j);
		drive_error = 0;
		e = ar_job_error(j);
		CHECK(r == AR_RESULT_FAILED, "drive %s: %d",
		      g_strerror(cases[i].err), r);
		CHECK(e && strstr(e, cases[i].says), "drive %s: says %s",
		      g_strerror(cases[i].err), e ? e : "nothing");
		CHECK(ar_job_failures(j)->len <= 1, "drive %s: went on for %u",
		      g_strerror(cases[i].err), ar_job_failures(j)->len);
		CHECK(no_temps(dest), "drive %s: half a file left",
		      g_strerror(cases[i].err));
		ar_job_unref(j);
		g_free(dest);
		g_free(n);
	}
	/* Everything written, and then the folder cannot be read. */
	{
		char *dest = path_join(d, "unreadable");
		ArJob *j = NULL;

		g_mkdir(dest, 0755);
		drive_unreadable = dest;
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK,
			   NULL, AR_BACKEND_LIBARCHIVE, NULL, &j);
		drive_unreadable = NULL;
		CHECK(r == AR_RESULT_FAILED && ar_job_error(j) &&
			      strstr(ar_job_error(j), "cannot be read"),
		      "unreadable folder: %d, %s", r,
		      ar_job_error(j) ? ar_job_error(j) : "nothing");
		ar_job_unref(j);
		g_free(dest);
	}
	/* And without any trouble: whole, not nested. */
	{
		char *dest = path_join(d, "good");

		g_mkdir(dest, 0755);
		r = unpack(arch, dest, TRUE, AR_PATHS_FULL, AR_OVERWRITE_ASK,
			   NULL, AR_BACKEND_LIBARCHIVE, NULL, NULL);
		CHECK(r == AR_RESULT_OK && exists(dest, "photos/IMG_0039.JPG"),
		      "good drive: %d", r);
		g_free(dest);
	}
	CHECK(!strcmp(ar_drive_trouble_in("ERROR: x : No space left on device"),
		      "The drive is full") &&
		      !ar_drive_trouble_in("ERROR: CRC Failed : x"),
	      "7-Zip messages");
	g_free(data);
	g_free(arch);
	g_free(in);
	g_free(src);
	g_free(d);
}

/* ---- deleting after ---------------------------------------------------------------------------------- */

static void test_delete_after(void)
{
	char *d = new_case("delete");
	char *f = g_build_filename(d, "src", "doc.txt", NULL);
	char *inputs[] = { f, NULL };
	char *arch = path_join(d, "doc.zip");
	ArCreateOptions o = { .inputs = inputs, .output = arch, .format = "zip",
			      .level = AR_LEVEL_NORMAL, .delete_inputs = TRUE };
	ArJob *j;
	ArResult r;

	put(d, "src/doc.txt", "keep me safe", -1);
	j = ar_job_new_create(&o, &handler, NULL);
	r = run(j, NULL, "pack + delete");
	ar_job_unref(j);
	CHECK(r == AR_RESULT_OK, "pack + delete: %d", r);
	CHECK(!exists(d, "src/doc.txt") && exists(d, "doc.zip"),
	      "pack + delete: input still there");
	{
		char *dest = path_join(d, "dest");
		ArExtractOptions x = { .archive = arch, .dest = dest,
				       .overwrite = AR_OVERWRITE_ASK,
				       .delete_archive = TRUE };

		j = ar_job_new_extract(&x, &handler, NULL);
		r = run(j, NULL, "unpack + delete");
		ar_job_unref(j);
		CHECK(r == AR_RESULT_OK, "unpack + delete: %d", r);
		CHECK(!exists(d, "doc.zip"), "unpack + delete: archive still there");
		{
			char *s = get(dest, "doc.txt");

			CHECK(s && !strcmp(s, "keep me safe"), "unpack + delete: content");
			g_free(s);
		}
		g_free(dest);
	}
	g_free(f);
	g_free(arch);
	g_free(d);
}

/* ---- the viewer's jobs: listing, testing, unpacking a selection ------------------------------ */

static ArJob *reader(const char *arch, const char *pw, ArBackend b, Script *s,
		     gboolean test, ArResult *r)
{
	ArExtractOptions o = { .archive = (char *)arch, .password = (char *)pw,
			       .backend = b };
	ArJob *j = test ? ar_job_new_test(&o, &handler, s) :
			  ar_job_new_list(&o, &handler, s);

	*r = run(j, s, test ? "test" : "list");
	return j;
}

static const ArEntry *find_entry(ArJob *j, const char *path)
{
	GPtrArray *e = ar_job_entries(j);

	for (guint i = 0; e && i < e->len; i++)
		if (!strcmp(((ArEntry *)e->pdata[i])->path, path))
			return e->pdata[i];
	return NULL;
}

static void test_viewer_jobs(void)
{
	char *d = new_case("viewer");
	char *src = path_join(d, "src");
	char *in = path_join(src, "proj");
	char *inputs[] = { in, NULL };
	static const struct {
		const char *name, *format, *pw;
		gboolean names;
		ArBackend b;
	} kinds[] = {
		{ "v.zip", "zip", NULL, FALSE, AR_BACKEND_LIBARCHIVE },
		{ "v.tar.gz", "tar.gz", NULL, FALSE, AR_BACKEND_LIBARCHIVE },
		{ "v.7z", "7z", "pw", TRUE, AR_BACKEND_7ZIP },
		{ "e.zip", "zip", "pw", FALSE, AR_BACKEND_LIBARCHIVE },
	};

	make_tree(src);
	for (gsize k = 0; k < G_N_ELEMENTS(kinds); k++) {
		char *arch = path_join(d, kinds[k].name);
		Script s = { .pw = { "nope", "pw" }, .npw = 2 };
		const ArEntry *e;
		ArResult r;
		ArJob *j;

		if (kinds[k].b == AR_BACKEND_7ZIP && !seven()) {
			g_free(arch);
			continue;
		}
		pack(inputs, arch, kinds[k].format, AR_LEVEL_FAST, kinds[k].pw,
		     AR_ENCRYPT_AES256, kinds[k].names, AR_UPDATE_OVERWRITE,
		     AR_BACKEND_AUTO, NULL, NULL);
		j = reader(arch, NULL, AR_BACKEND_AUTO, &s, FALSE, &r);
		CHECK(r == AR_RESULT_OK, "list %s: %d", kinds[k].name, r);
		e = find_entry(j, "proj/bin/random.bin");
		CHECK(e && !e->dir && e->size == 3 * 1024 * 1024, "list %s: random.bin",
		      kinds[k].name);
		e = find_entry(j, "proj/empty dir");
		CHECK(e && e->dir, "list %s: empty dir", kinds[k].name);
		CHECK(ar_job_info(j)->files == 9, "list %s: %u files", kinds[k].name,
		      ar_job_info(j)->files);
		CHECK(ar_job_info(j)->format != NULL, "list %s: format", kinds[k].name);
		if (kinds[k].names)
			CHECK(ar_job_info(j)->encrypted_names && s.pw_calls == 2 &&
				      !g_strcmp0(ar_job_password(j), "pw"),
			      "list %s: names needed the password (%d)", kinds[k].name,
			      s.pw_calls);
		else
			CHECK(s.pw_calls == 0, "list %s: no password asked", kinds[k].name);
		if (kinds[k].pw)
			CHECK(ar_job_info(j)->encrypted, "list %s: encrypted", kinds[k].name);
		ar_job_unref(j);

		/* Testing, with the password asked for (wrong first). */
		{
			Script t = { .pw = { "nope", "pw" }, .npw = 2 };

			j = reader(arch, NULL, AR_BACKEND_AUTO, &t, TRUE, &r);
			CHECK(r == AR_RESULT_OK, "test %s: %d (%s)", kinds[k].name, r,
			      ar_job_error(j) ? ar_job_error(j) : "");
			if (kinds[k].pw)
				CHECK(t.pw_calls == 2 && t.pw_wrong[1], "test %s: asked %d",
				      kinds[k].name, t.pw_calls);
			ar_job_unref(j);
		}
		/* A selection from a folder of the archive. */
		{
			char *dest = g_strdup_printf("%s/sel%zu", d, k);
			char *only[] = { "proj/with space", "proj/hello.txt", NULL };
			ArExtractOptions o = { .archive = arch, .dest = dest,
					       .overwrite = AR_OVERWRITE_ASK,
					       .password = (char *)kinds[k].pw,
					       .only = only, .base = "proj" };

			j = ar_job_new_extract(&o, &handler, NULL);
			r = run(j, NULL, "selection");
			ar_job_unref(j);
			CHECK(r == AR_RESULT_OK, "selection %s: %d", kinds[k].name, r);
			CHECK(exists(dest, "with space/inner file.txt") &&
				      exists(dest, "hello.txt") && count_entries(dest) == 2,
			      "selection %s: %d items", kinds[k].name, count_entries(dest));
			g_free(dest);
		}
		g_free(arch);
	}
	/* One compressed file lists as that file. */
	{
		char *f = path_join(d, "notes.txt");
		char *one[] = { f, NULL };
		char *gz = path_join(d, "notes.txt.gz");
		ArResult r;
		ArJob *j;

		put(d, "notes.txt", "some notes, some notes, some notes", -1);
		pack(one, gz, "gz", AR_LEVEL_NORMAL, NULL, 0, FALSE, AR_UPDATE_OVERWRITE,
		     AR_BACKEND_AUTO, NULL, NULL);
		j = reader(gz, NULL, AR_BACKEND_AUTO, NULL, FALSE, &r);
		CHECK(r == AR_RESULT_OK && ar_job_entries(j)->len == 1 &&
			      !strcmp(((ArEntry *)ar_job_entries(j)->pdata[0])->path,
				      "notes.txt") &&
			      ((ArEntry *)ar_job_entries(j)->pdata[0])->size == 34,
		      "list gz: one entry notes.txt");
		ar_job_unref(j);
		g_free(f);
		g_free(gz);
	}
	/* A damaged archive: a clear failure. */
	{
		char *bad = path_join(d, "bad.7z");
		ArResult r;
		ArJob *j;

		put(d, "bad.7z", "7z\xbc\xaf\x27\x1c garbage garbage", -1);
		j = reader(bad, NULL, AR_BACKEND_AUTO, NULL, FALSE, &r);
		CHECK(r == AR_RESULT_FAILED && ar_job_error(j), "list damaged: %d", r);
		ar_job_unref(j);
		g_free(bad);
	}
	/* RAR with encrypted names, through 7-Zip. */
	if (seven()) {
		char *rar = path_join(samples, "rar5_encrypted_filenames.rar");
		Script s = { .pw = { "password" }, .npw = 1 };
		ArResult r;
		ArJob *j = reader(rar, NULL, AR_BACKEND_AUTO, &s, FALSE, &r);

		CHECK(r == AR_RESULT_OK && find_entry(j, "b.txt") &&
			      ar_job_info(j)->encrypted_names,
		      "list rar: %d", r);
		ar_job_unref(j);
		g_free(rar);
	}
	g_free(in);
	g_free(src);
	g_free(d);
}

int main(int argc, char **argv)
{
	char *trash;

	if (argc < 3) {
		fprintf(stderr, "usage: %s SANDBOX SAMPLES\n", argv[0]);
		return 2;
	}
	sandbox = argv[1];
	samples = argv[2];
	/* The Trash inside the sandbox. */
	trash = g_build_filename(sandbox, "xdg-data", NULL);
	g_mkdir_with_parents(trash, 0700);
	setenv("XDG_DATA_HOME", trash, 1);
	g_free(trash);
	umask(022);
	ar_engine_init();

	test_detection();
	test_names();
	test_round_trips();
	test_single_files();
	test_foreign();
	test_empty_and_damaged();
	test_passwords();
	test_rar();
	test_attacks();
	test_overwrite(AR_BACKEND_LIBARCHIVE, "tar.gz");
	test_overwrite(AR_BACKEND_LIBARCHIVE, "zip");
	if (seven())
		test_overwrite(AR_BACKEND_7ZIP, "7z");
	test_folders(AR_BACKEND_LIBARCHIVE, "tar.xz");
	test_folders(AR_BACKEND_LIBARCHIVE, "zip");
	if (seven())
		test_folders(AR_BACKEND_7ZIP, "7z");
	test_update("zip");
	test_update("tar.gz");
	if (seven())
		test_update("7z");
	test_into("zip", NULL);
	test_into("tar.gz", NULL);
	test_into("zip", "secret");
	if (seven()) {
		test_into("7z", NULL);
		test_into("7z", "secret");
	}
	test_cancel();
	test_drive_errors();
	test_delete_after();
	test_viewer_jobs();

	printf("%d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
