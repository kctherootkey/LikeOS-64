// LikeOS Explorer: archives -- what is one, what it is called, what it
// becomes.
//
// Shared by Explorer's Archive menu and by the archiver (likeos-archiver),
// so the menu offers exactly what the archiver then does:
//
//   detection   a file is a known archive when its name ends in one of the
//               archive extensions AND its first bytes carry that kind's
//               signature -- never by the name alone (a renamed picture is
//               no archive) nor by the content alone (an office document
//               is a zip inside, but not an archive to unpack);
//   names       "photos.tar.gz" unpacks into "photos/"; a name already
//               taken becomes "photos (2)", an archive "photos (2).tar.gz";
//   packing     the archive "Add to ..." makes: a folder or several items
//               with a single-file compressor (gz, xz, zst, bz2) become a
//               tar archive compressed with it ("Documents.tar.xz"), one
//               file becomes that file compressed ("notes.txt.xz").
//
// No GTK and no libarchive: GLib alone.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef EX_ARCHIVE_H
#define EX_ARCHIVE_H

#include <glib.h>

G_BEGIN_DECLS

typedef enum {
	EX_ARCHIVE_NONE = 0,
	EX_ARCHIVE_ZIP,
	EX_ARCHIVE_TAR,
	EX_ARCHIVE_TAR_GZ,
	EX_ARCHIVE_TAR_XZ,
	EX_ARCHIVE_TAR_ZST,
	EX_ARCHIVE_TAR_BZ2,
	EX_ARCHIVE_TAR_LZMA,
	EX_ARCHIVE_TAR_LZ,
	EX_ARCHIVE_TAR_Z,
	EX_ARCHIVE_GZ, /* one compressed file */
	EX_ARCHIVE_XZ,
	EX_ARCHIVE_ZST,
	EX_ARCHIVE_BZ2,
	EX_ARCHIVE_LZMA,
	EX_ARCHIVE_LZ,
	EX_ARCHIVE_Z,
	EX_ARCHIVE_7Z,
	EX_ARCHIVE_RAR,
	EX_ARCHIVE_CPIO,
	EX_ARCHIVE_ISO,
	EX_ARCHIVE_CAB,
	EX_ARCHIVE_LHA,
	EX_ARCHIVE_ARJ,
} ExArchiveType;

/* The kind of archive `path' is, by its name and its signature together;
 * EX_ARCHIVE_NONE for anything else (a folder, a plain file, a file whose
 * name and content disagree, one that cannot be read). */
ExArchiveType ex_archive_probe(const char *path);
/* The kind its name alone suggests (the menu's cheap first look). */
ExArchiveType ex_archive_type_from_name(const char *name);
/* "ZIP archive", "TAR.GZ archive", "GZ compressed file". */
const char *ex_archive_type_label(ExArchiveType t);
/* A single compressed file rather than a collection (gz, xz, ...): it
 * unpacks into one file, so "Unpack into folder" is not offered. */
gboolean ex_archive_type_is_single(ExArchiveType t);

/* The archive extension of `name' (".tar.gz", ".zip", ".part1.rar"), or
 * NULL: the longest one known that ends it, case ignored. */
const char *ex_archive_extension(const char *name);
/* `name' without its archive extension: "photos.tar.gz" -> "photos",
 * "notes.txt.xz" -> "notes.txt".  Never empty ("archive" for ".zip"). */
char *ex_archive_stem(const char *name);

/* The formats the archiver writes, by the id the command line and the
 * menus use. */
typedef struct {
	const char *id; /* "zip", "tar.gz", "xz", ... */
	const char *label; /* "ZIP", "TAR.GZ", ... for the format list */
	const char *ext; /* ".zip", ".tar.gz", ".xz" */
	gboolean single; /* compresses one file (raw), no container */
	const char *tar_id; /* single: the tar format used for a folder or
			     * several items ("tar.xz"), else NULL */
	gboolean password; /* can be encrypted */
	gboolean encrypt_names; /* the names can be hidden too (7z) */
	gboolean levels; /* has compression levels (tar alone does not) */
} ExArchiveFormat;

const ExArchiveFormat *ex_archive_format(const char *id);
/* Every format, in the order the Add dialog lists them; `n' set. */
const ExArchiveFormat *ex_archive_formats(guint *n);

/* What packing `paths' (n >= 1, absolute, all in one folder or not) as
 * format `id' produces: the format really used ("xz" for one regular
 * file, "tar.xz" for a folder or several items) and the archive's name in
 * `dir' (the items' folder), unique there.  Returns the format id; `name'
 * set to a new string. */
const char *ex_archive_add_plan(const char *const *paths, guint n,
				const char *id, char **dir, char **name);

/* A name in `dir' that is not taken yet: `name' itself, else with " (2)",
 * " (3)" ... inserted before `ext' (the part of `name' to keep at its end,
 * "" for none). */
char *ex_archive_unique_name(const char *dir, const char *name,
			     const char *ext);

/* The Archive menu for `paths' (absolute, n >= 1), the same in Explorer
 * and on the desktop: Unpack file..., Unpack here and Unpack into
 * "<name>/" when every item is an archive (name and signature agreeing;
 * no folder for a single compressed file), then Add to archive... and
 * Add to <the name it gets>.tar.gz / .xz / .zip.  Each item is what to run:
 * likeos-archiver <args> -- <paths>. */
typedef struct {
	char *args; /* "--extract-here", "--add tar.gz" */
	const char *icon; /* or NULL */
	char *label; /* with its mnemonic; underscores in names doubled */
	gboolean section; /* a separator before it */
} ExArchiveMenuItem;
GPtrArray *ex_archive_menu(const char *const *paths, guint n);

G_END_DECLS

#endif
