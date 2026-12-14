// LikeOS Explorer: archives -- what is one, what it is called, what it
// becomes.
//
// Copyright (C) 2026 The LikeOS Project

#include "backend/ex-archive.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- names ---------------------------------------------------------------- */

typedef struct {
	const char *ext; /* lower case */
	ExArchiveType type;
} Ext;

/* Longest first where one ends another (".tar.gz" before ".gz"). */
static const Ext exts[] = {
	{ ".tar.gz", EX_ARCHIVE_TAR_GZ },
	{ ".tar.xz", EX_ARCHIVE_TAR_XZ },
	{ ".tar.zst", EX_ARCHIVE_TAR_ZST },
	{ ".tar.zstd", EX_ARCHIVE_TAR_ZST },
	{ ".tar.bz2", EX_ARCHIVE_TAR_BZ2 },
	{ ".tar.lzma", EX_ARCHIVE_TAR_LZMA },
	{ ".tar.lz", EX_ARCHIVE_TAR_LZ },
	{ ".tar.z", EX_ARCHIVE_TAR_Z },
	{ ".tgz", EX_ARCHIVE_TAR_GZ },
	{ ".txz", EX_ARCHIVE_TAR_XZ },
	{ ".tzst", EX_ARCHIVE_TAR_ZST },
	{ ".tbz2", EX_ARCHIVE_TAR_BZ2 },
	{ ".tbz", EX_ARCHIVE_TAR_BZ2 },
	{ ".tb2", EX_ARCHIVE_TAR_BZ2 },
	{ ".tlz", EX_ARCHIVE_TAR_LZMA },
	{ ".taz", EX_ARCHIVE_TAR_Z },
	{ ".tar", EX_ARCHIVE_TAR },
	{ ".gz", EX_ARCHIVE_GZ },
	{ ".xz", EX_ARCHIVE_XZ },
	{ ".zst", EX_ARCHIVE_ZST },
	{ ".zstd", EX_ARCHIVE_ZST },
	{ ".bz2", EX_ARCHIVE_BZ2 },
	{ ".lzma", EX_ARCHIVE_LZMA },
	{ ".lz", EX_ARCHIVE_LZ },
	{ ".z", EX_ARCHIVE_Z },
	{ ".zip", EX_ARCHIVE_ZIP },
	{ ".7z", EX_ARCHIVE_7Z },
	{ ".rar", EX_ARCHIVE_RAR },
	{ ".cpio", EX_ARCHIVE_CPIO },
	{ ".iso", EX_ARCHIVE_ISO },
	{ ".cab", EX_ARCHIVE_CAB },
	{ ".lzh", EX_ARCHIVE_LHA },
	{ ".lha", EX_ARCHIVE_LHA },
	{ ".arj", EX_ARCHIVE_ARJ },
};

static gboolean ends_with_ci(const char *s, gsize n, const char *suffix)
{
	gsize k = strlen(suffix);

	return n >= k && g_ascii_strcasecmp(s + n - k, suffix) == 0;
}

/* ".part1.rar", ".part02.rar": the first volume of a set names the set. */
static const char *rar_volume_ext(const char *name, gsize n)
{
	const char *p;

	if (!ends_with_ci(name, n, ".rar"))
		return NULL;
	p = name + n - 4;
	while (p > name && g_ascii_isdigit(p[-1]))
		p--;
	if (p == name + n - 4 || p - name < 6)
		return NULL;
	if (g_ascii_strncasecmp(p - 5, ".part", 5) != 0)
		return NULL;
	return p - 5 > name ? p - 5 : NULL;
}

static const Ext *find_ext(const char *name)
{
	gsize n = name ? strlen(name) : 0;

	for (gsize i = 0; i < G_N_ELEMENTS(exts); i++)
		if (ends_with_ci(name, n, exts[i].ext))
			return &exts[i];
	return NULL;
}

const char *ex_archive_extension(const char *name)
{
	gsize n = name ? strlen(name) : 0;
	const char *vol;
	const Ext *e;

	if (!n)
		return NULL;
	vol = rar_volume_ext(name, n);
	if (vol)
		return vol;
	e = find_ext(name);
	return e ? name + n - strlen(e->ext) : NULL;
}

ExArchiveType ex_archive_type_from_name(const char *name)
{
	const Ext *e = find_ext(name);

	return e ? e->type : EX_ARCHIVE_NONE;
}

char *ex_archive_stem(const char *name)
{
	const char *ext = ex_archive_extension(name);
	char *stem = ext ? g_strndup(name, (gsize)(ext - name)) : g_strdup(name);

	if (!*stem) {
		g_free(stem);
		stem = g_strdup("archive");
	}
	return stem;
}

const char *ex_archive_type_label(ExArchiveType t)
{
	switch (t) {
	case EX_ARCHIVE_ZIP: return "ZIP archive";
	case EX_ARCHIVE_TAR: return "TAR archive";
	case EX_ARCHIVE_TAR_GZ: return "TAR.GZ archive";
	case EX_ARCHIVE_TAR_XZ: return "TAR.XZ archive";
	case EX_ARCHIVE_TAR_ZST: return "TAR.ZST archive";
	case EX_ARCHIVE_TAR_BZ2: return "TAR.BZ2 archive";
	case EX_ARCHIVE_TAR_LZMA: return "TAR.LZMA archive";
	case EX_ARCHIVE_TAR_LZ: return "TAR.LZ archive";
	case EX_ARCHIVE_TAR_Z: return "TAR.Z archive";
	case EX_ARCHIVE_GZ: return "GZ compressed file";
	case EX_ARCHIVE_XZ: return "XZ compressed file";
	case EX_ARCHIVE_ZST: return "ZST compressed file";
	case EX_ARCHIVE_BZ2: return "BZ2 compressed file";
	case EX_ARCHIVE_LZMA: return "LZMA compressed file";
	case EX_ARCHIVE_LZ: return "LZ compressed file";
	case EX_ARCHIVE_Z: return "Z compressed file";
	case EX_ARCHIVE_7Z: return "7Z archive";
	case EX_ARCHIVE_RAR: return "RAR archive";
	case EX_ARCHIVE_CPIO: return "CPIO archive";
	case EX_ARCHIVE_ISO: return "ISO disc image";
	case EX_ARCHIVE_CAB: return "CAB archive";
	case EX_ARCHIVE_LHA: return "LHA archive";
	case EX_ARCHIVE_ARJ: return "ARJ archive";
	case EX_ARCHIVE_NONE: break;
	}
	return "File";
}

gboolean ex_archive_type_is_single(ExArchiveType t)
{
	switch (t) {
	case EX_ARCHIVE_GZ:
	case EX_ARCHIVE_XZ:
	case EX_ARCHIVE_ZST:
	case EX_ARCHIVE_BZ2:
	case EX_ARCHIVE_LZMA:
	case EX_ARCHIVE_LZ:
	case EX_ARCHIVE_Z:
		return TRUE;
	default:
		return FALSE;
	}
}

/* ---- signatures ------------------------------------------------------------- */

static gboolean has(const guchar *b, gsize n, gsize at, const char *sig,
		    gsize len)
{
	return n >= at + len && memcmp(b + at, sig, len) == 0;
}

static gboolean is_gzip(const guchar *b, gsize n)
{
	return has(b, n, 0, "\x1f\x8b", 2);
}

static gboolean is_xz(const guchar *b, gsize n)
{
	return has(b, n, 0, "\xfd" "7zXZ\0", 6);
}

static gboolean is_zstd(const guchar *b, gsize n)
{
	/* A frame, or a skippable frame (0x184D2A50 .. 0x184D2A5F). */
	return has(b, n, 0, "\x28\xb5\x2f\xfd", 4) ||
	       (n >= 4 && (b[0] & 0xf0) == 0x50 && b[1] == 0x2a &&
		b[2] == 0x4d && b[3] == 0x18);
}

static gboolean is_bzip2(const guchar *b, gsize n)
{
	return has(b, n, 0, "BZh", 3) && n > 3 && b[3] >= '1' && b[3] <= '9';
}

/* The legacy .lzma header has no signature: a properties byte below 225
 * and a dictionary size that is a power of two or 2^n + 2^(n-1). */
static gboolean is_lzma(const guchar *b, gsize n)
{
	guint32 d;

	if (n < 13 || b[0] >= 225)
		return FALSE;
	d = (guint32)b[1] | (guint32)b[2] << 8 | (guint32)b[3] << 16 |
	    (guint32)b[4] << 24;
	if (d == 0xffffffffu)
		return TRUE;
	for (int i = 12; i < 31; i++)
		if (d == (1u << i) || d == ((1u << i) | (1u << (i - 1))))
			return TRUE;
	return FALSE;
}

static gboolean is_lzip(const guchar *b, gsize n)
{
	return has(b, n, 0, "LZIP", 4);
}

static gboolean is_compress(const guchar *b, gsize n)
{
	return has(b, n, 0, "\x1f\x9d", 2);
}

static gboolean is_zip(const guchar *b, gsize n)
{
	return has(b, n, 0, "PK\3\4", 4) || has(b, n, 0, "PK\5\6", 4) ||
	       has(b, n, 0, "PK\7\x08", 4) || has(b, n, 0, "PK00", 4);
}

static gboolean is_7z(const guchar *b, gsize n)
{
	return has(b, n, 0, "7z\xbc\xaf\x27\x1c", 6);
}

static gboolean is_rar(const guchar *b, gsize n)
{
	return has(b, n, 0, "Rar!\x1a\x07\x00", 7) ||
	       has(b, n, 0, "Rar!\x1a\x07\x01\x00", 8);
}

/* A tar header: the POSIX magic, or (old tar) a checksum that adds up. */
static gboolean is_tar(const guchar *b, gsize n)
{
	unsigned long sum = 0, want = 0;
	int digits = 0;

	if (n < 512)
		return FALSE;
	if (has(b, n, 257, "ustar", 5))
		return TRUE;
	for (int i = 148; i < 156; i++) {
		if (b[i] >= '0' && b[i] <= '7') {
			want = want * 8 + (b[i] - '0');
			digits++;
		} else if (b[i] != ' ' && b[i] != 0) {
			return FALSE;
		}
	}
	if (!digits || !b[0])
		return FALSE;
	for (int i = 0; i < 512; i++)
		sum += (i >= 148 && i < 156) ? ' ' : b[i];
	return sum == want;
}

static gboolean is_cpio(const guchar *b, gsize n)
{
	return has(b, n, 0, "070707", 6) || has(b, n, 0, "070701", 6) ||
	       has(b, n, 0, "070702", 6) || has(b, n, 0, "\xc7\x71", 2) ||
	       has(b, n, 0, "\x71\xc7", 2);
}

static gboolean is_cab(const guchar *b, gsize n)
{
	return has(b, n, 0, "MSCF\0\0\0\0", 8);
}

static gboolean is_lha(const guchar *b, gsize n)
{
	return n >= 7 && b[2] == '-' && b[3] == 'l' &&
	       (b[4] == 'h' || b[4] == 'z') && b[6] == '-';
}

static gboolean is_arj(const guchar *b, gsize n)
{
	return has(b, n, 0, "\x60\xea", 2);
}

/* The ISO 9660 volume descriptor's identifier, in sector 16 of 2048. */
static gboolean is_iso(int fd)
{
	char id[6];

	return pread(fd, id, sizeof(id), 32768) == (ssize_t)sizeof(id) &&
	       memcmp(id + 1, "CD001", 5) == 0;
}

ExArchiveType ex_archive_probe(const char *path)
{
	const char *slash = path ? strrchr(path, '/') : NULL;
	ExArchiveType t = ex_archive_type_from_name(slash ? slash + 1 : path);
	guchar b[512];
	ssize_t got;
	gsize n;
	struct stat st;
	gboolean ok = FALSE;
	int fd;

	if (t == EX_ARCHIVE_NONE)
		return t;
	/* Not blocking on a pipe that happens to carry such a name. */
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
	if (fd < 0)
		return EX_ARCHIVE_NONE;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return EX_ARCHIVE_NONE;
	}
	do
		got = pread(fd, b, sizeof(b), 0);
	while (got < 0 && errno == EINTR);
	n = got > 0 ? (gsize)got : 0;
	switch (t) {
	case EX_ARCHIVE_TAR_GZ:
	case EX_ARCHIVE_GZ:
		ok = is_gzip(b, n);
		break;
	case EX_ARCHIVE_TAR_XZ:
	case EX_ARCHIVE_XZ:
		ok = is_xz(b, n);
		break;
	case EX_ARCHIVE_TAR_ZST:
	case EX_ARCHIVE_ZST:
		ok = is_zstd(b, n);
		break;
	case EX_ARCHIVE_TAR_BZ2:
	case EX_ARCHIVE_BZ2:
		ok = is_bzip2(b, n);
		break;
	case EX_ARCHIVE_TAR_LZMA:
	case EX_ARCHIVE_LZMA:
		ok = is_lzma(b, n);
		break;
	case EX_ARCHIVE_TAR_LZ:
	case EX_ARCHIVE_LZ:
		ok = is_lzip(b, n);
		break;
	case EX_ARCHIVE_TAR_Z:
	case EX_ARCHIVE_Z:
		ok = is_compress(b, n);
		break;
	case EX_ARCHIVE_TAR:
		ok = is_tar(b, n);
		break;
	case EX_ARCHIVE_ZIP:
		ok = is_zip(b, n);
		break;
	case EX_ARCHIVE_7Z:
		ok = is_7z(b, n);
		break;
	case EX_ARCHIVE_RAR:
		ok = is_rar(b, n);
		break;
	case EX_ARCHIVE_CPIO:
		ok = is_cpio(b, n);
		break;
	case EX_ARCHIVE_ISO:
		ok = is_iso(fd);
		break;
	case EX_ARCHIVE_CAB:
		ok = is_cab(b, n);
		break;
	case EX_ARCHIVE_LHA:
		ok = is_lha(b, n);
		break;
	case EX_ARCHIVE_ARJ:
		ok = is_arj(b, n);
		break;
	case EX_ARCHIVE_NONE:
		break;
	}
	close(fd);
	return ok ? t : EX_ARCHIVE_NONE;
}

/* ---- formats written ------------------------------------------------------------ */

static const ExArchiveFormat formats[] = {
	{ "zip", "ZIP", ".zip", FALSE, NULL, TRUE, FALSE, TRUE },
	{ "7z", "7Z", ".7z", FALSE, NULL, TRUE, TRUE, TRUE },
	{ "tar.gz", "TAR.GZ", ".tar.gz", FALSE, NULL, FALSE, FALSE, TRUE },
	{ "tar.xz", "TAR.XZ", ".tar.xz", FALSE, NULL, FALSE, FALSE, TRUE },
	{ "tar.zst", "TAR.ZST", ".tar.zst", FALSE, NULL, FALSE, FALSE, TRUE },
	{ "tar.bz2", "TAR.BZ2", ".tar.bz2", FALSE, NULL, FALSE, FALSE, TRUE },
	{ "tar", "TAR", ".tar", FALSE, NULL, FALSE, FALSE, FALSE },
	{ "gz", "GZ", ".gz", TRUE, "tar.gz", FALSE, FALSE, TRUE },
	{ "xz", "XZ", ".xz", TRUE, "tar.xz", FALSE, FALSE, TRUE },
	{ "zst", "ZST", ".zst", TRUE, "tar.zst", FALSE, FALSE, TRUE },
	{ "bz2", "BZ2", ".bz2", TRUE, "tar.bz2", FALSE, FALSE, TRUE },
};

const ExArchiveFormat *ex_archive_format(const char *id)
{
	for (gsize i = 0; id && i < G_N_ELEMENTS(formats); i++)
		if (g_ascii_strcasecmp(formats[i].id, id) == 0)
			return &formats[i];
	/* The usual other spellings. */
	if (id && (!g_ascii_strcasecmp(id, "tgz") || !g_ascii_strcasecmp(id, "tar.gzip")))
		return ex_archive_format("tar.gz");
	if (id && !g_ascii_strcasecmp(id, "txz"))
		return ex_archive_format("tar.xz");
	if (id && (!g_ascii_strcasecmp(id, "tzst") || !g_ascii_strcasecmp(id, "tar.zstd")))
		return ex_archive_format("tar.zst");
	if (id && (!g_ascii_strcasecmp(id, "tbz2") || !g_ascii_strcasecmp(id, "tar.bzip2")))
		return ex_archive_format("tar.bz2");
	if (id && !g_ascii_strcasecmp(id, "zstd"))
		return ex_archive_format("zst");
	return NULL;
}

const ExArchiveFormat *ex_archive_formats(guint *n)
{
	*n = G_N_ELEMENTS(formats);
	return formats;
}

/* ---- the names of new items -------------------------------------------------------- */

static gboolean taken(const char *dir, const char *name)
{
	char *p = g_build_filename(dir, name, NULL);
	struct stat st;
	gboolean t = lstat(p, &st) == 0;

	g_free(p);
	return t;
}

char *ex_archive_unique_name(const char *dir, const char *name,
			     const char *ext)
{
	gsize n = strlen(name), k = ext ? strlen(ext) : 0;
	char *base;

	if (!taken(dir, name))
		return g_strdup(name);
	if (k > n || (k && strcmp(name + n - k, ext) != 0))
		k = 0;
	base = g_strndup(name, n - k);
	for (guint i = 2;; i++) {
		char *c = g_strdup_printf("%s (%u)%s", base, i, k ? name + n - k : "");

		if (!taken(dir, c) || i > 100000) {
			g_free(base);
			return c;
		}
		g_free(c);
	}
}

const char *ex_archive_add_plan(const char *const *paths, guint n,
				const char *id, char **dir, char **name)
{
	const ExArchiveFormat *f = ex_archive_format(id);
	char *base;
	struct stat st;

	if (!f || !n)
		return NULL;
	*dir = g_path_get_dirname(paths[0]);
	if (n == 1) {
		base = g_path_get_basename(paths[0]);
	} else {
		base = g_path_get_basename(*dir);
		if (!*base || strcmp(base, "/") == 0 || strcmp(base, ".") == 0) {
			g_free(base);
			base = g_strdup("Archive");
		}
	}
	/* A single-file compressor packs one regular file as itself; a
	 * folder or several items go into a tar archive first. */
	if (f->single && !(n == 1 && stat(paths[0], &st) == 0 &&
			   S_ISREG(st.st_mode)))
		f = ex_archive_format(f->tar_id);
	{
		char *full = g_strconcat(base, f->ext, NULL);

		*name = ex_archive_unique_name(*dir, full, f->ext);
		g_free(full);
	}
	g_free(base);
	return f->id;
}

/* ---- the Archive menu ------------------------------------------------------------------- */

/* More items than this are not each read for an archive signature when the
 * menu opens: the Unpack commands are then offered by name alone (the
 * archiver checks each archive again when it opens it). */
#define MENU_PROBE_MAX 64

/* A file name in a menu label: its underscores kept as written. */
static char *label_name(const char *name)
{
	GString *s = g_string_new(NULL);

	for (const char *p = name; *p; p++) {
		if (*p == '_')
			g_string_append_c(s, '_');
		g_string_append_c(s, *p);
	}
	return g_string_free(s, FALSE);
}

static void menu_add(GPtrArray *m, const char *args, const char *icon,
		     char *label, gboolean section)
{
	ExArchiveMenuItem *it = g_new0(ExArchiveMenuItem, 1);

	it->args = g_strdup(args);
	it->icon = icon;
	it->label = label;
	it->section = section;
	g_ptr_array_add(m, it);
}

static void menu_add_to(GPtrArray *m, const char *const *paths, guint n,
			const char *format)
{
	char *dir = NULL, *name = NULL, *shown, *args;

	ex_archive_add_plan(paths, n, format, &dir, &name);
	shown = label_name(name);
	args = g_strconcat("--add ", format, NULL);
	menu_add(m, args, NULL, g_strdup_printf("Add to %s", shown), FALSE);
	g_free(args);
	g_free(shown);
	g_free(dir);
	g_free(name);
}

static void menu_item_free(gpointer p)
{
	ExArchiveMenuItem *it = p;

	g_free(it->args);
	g_free(it->label);
	g_free(it);
}

GPtrArray *ex_archive_menu(const char *const *paths, guint n)
{
	GPtrArray *m;
	gboolean archives = n > 0, collections = TRUE;

	if (!n)
		return NULL;
	for (guint i = 0; i < n; i++) {
		ExArchiveType t = n <= MENU_PROBE_MAX ? ex_archive_probe(paths[i]) :
							 ex_archive_type_from_name(paths[i]);

		if (t == EX_ARCHIVE_NONE)
			archives = FALSE;
		else if (ex_archive_type_is_single(t))
			collections = FALSE;
	}
	m = g_ptr_array_new_with_free_func(menu_item_free);
	if (archives) {
		menu_add(m, "--extract-dialog", "likeos-extract",
			 g_strdup("_Unpack file…"), TRUE);
		menu_add(m, "--extract-here", NULL, g_strdup("Unpack _here"), FALSE);
		/* A single compressed file unpacks into one file: no folder. */
		if (collections && n == 1) {
			char *base = g_path_get_basename(paths[0]);
			char *stem = ex_archive_stem(base);
			char *shown = label_name(stem);

			menu_add(m, "--extract-to-folder", NULL,
				 g_strdup_printf("Unpack _into “%s/”", shown), FALSE);
			g_free(shown);
			g_free(stem);
			g_free(base);
		} else if (collections) {
			menu_add(m, "--extract-to-folder", NULL,
				 g_strdup("Unpack _into a folder each"), FALSE);
		}
	}
	menu_add(m, "--add-dialog", "likeos-compress", g_strdup("_Add to archive…"),
		 TRUE);
	menu_add_to(m, paths, n, "tar.gz");
	menu_add_to(m, paths, n, "xz");
	menu_add_to(m, paths, n, "zip");
	return m;
}
