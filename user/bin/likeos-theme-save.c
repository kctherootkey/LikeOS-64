/*
 * likeos-theme-save - save the desktop theme of the machine
 *
 * Usage: likeos-theme-save classic
 *        likeos-theme-save cde PALETTE BACKDROP
 *        likeos-theme-save sync
 *
 * Writes /etc/likeos/theme.conf, the one desktop theme of the system:
 * LikeOS Classic, or LikeOS CDE in one of its palettes with one of its
 * backdrops.  Every desktop session follows the file (likeos-themed watches
 * it), and so do the login and lock screens.  Installed setuid root so that
 * Settings > Themes can save the setting for any user, like Display
 * settings' likeos-display-save.
 *
 * It takes no path and no free text.  A palette has to be a line of
 * /usr/share/likeos/themes/cde/palettes.list with its palettes/<id>.conf, a
 * backdrop a line of backdrops.list with its picture for that palette, and
 * the file it writes is made of nothing else.  Saving Classic keeps the CDE
 * palette and backdrop of the file as it was, so going back to CDE later
 * finds them again.
 *
 * The login and lock screens are web pages the greeter shows, and a page
 * may read only the greeter's own configuration,
 * /etc/lightdm/lightdm-webkit2-greeter.conf -- so the theme is copied into
 * its [likeos] section as well: the theme and, for CDE, the palette's
 * colours and the backdrop's picture.  Every save brings that section in
 * step, and so does "sync", which the login screen's setup runs as root
 * before each login screen (likeos-display-setup): a theme.conf the
 * installer wrote, or anything else that changed it, reaches the login
 * screen that way.  Nothing else of the greeter's file changes, and the
 * file is replaced, never rewritten in place.  A system without the
 * greeter's file has no login screen to follow, and nothing is done there.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "theme-conf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

/* Compile-time defaults; a host test build points them elsewhere. */
#ifndef CONF_DIR
#define CONF_DIR "/etc/likeos"
#endif
#define CONF_PATH CONF_DIR "/theme.conf"
#define CONF_TMP CONF_DIR "/theme.conf.tmp"
#ifndef GREETER_CONF
#define GREETER_CONF "/etc/lightdm/lightdm-webkit2-greeter.conf"
#endif
#define GREETER_TMP GREETER_CONF ".likeos-tmp"

/* The greeter's file is a few kilobytes; anything near this is not it. */
#define GREETER_MAX (256 * 1024)

static const char *prog = "likeos-theme-save";

/* Is `id' a line of THEME_CDE_DIR/<list>.list? */
static int listed(const char *list, const char *id)
{
	static char ids[256][THEME_ID_MAX];
	int n = theme_list_read(list, ids, 256);

	if (n == 0)
		fprintf(stderr, "%s: no %s in " THEME_CDE_DIR "/%s.list\n",
			prog, list, list);
	for (int i = 0; i < n; i++)
		if (strcmp(ids[i], id) == 0)
			return 1;
	return 0;
}

static int readable(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int palette_ok(const char *id)
{
	char path[512];

	if (!theme_id_ok(id) || !listed("palettes", id))
		return 0;
	snprintf(path, sizeof(path), THEME_CDE_DIR "/palettes/%s.conf", id);
	return readable(path);
}

static int backdrop_ok(const char *id, const char *palette)
{
	char path[512];

	if (!theme_id_ok(id) || !listed("backdrops", id))
		return 0;
	snprintf(path, sizeof(path), THEME_CDE_DIR "/backdrops/%s-%s.png", id,
		 palette);
	if (readable(path))
		return 1;
	snprintf(path, sizeof(path), THEME_CDE_DIR "/backdrops/%s.png", id);
	return readable(path);
}

/* The CDE palette and backdrop of the file as it is now, when they are
 * still valid; "" otherwise. */
static void current_cde(char *palette, char *backdrop)
{
	struct theme_conf tc;

	theme_conf_read(CONF_PATH, &tc);
	palette[0] = backdrop[0] = '\0';
	if (!tc.palette[0] || !palette_ok(tc.palette) || !tc.backdrop[0] ||
	    !backdrop_ok(tc.backdrop, tc.palette))
		return;
	memcpy(palette, tc.palette, THEME_ID_MAX);
	memcpy(backdrop, tc.backdrop, THEME_ID_MAX);
}

/* Write `len' bytes of `text' to `tmp' (mode `mode', owned by `uid' and
 * `gid'), then rename it over `path': a reader sees the old file or the new
 * one, never half of one, and a watch on the directory sees the rename.
 * The owner is set because a new file would otherwise belong to the group
 * of whoever ran this program. */
static int replace_file(const char *path, const char *tmp, const char *text,
			size_t len, mode_t mode, uid_t uid, gid_t gid)
{
	int fd;

	unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
	if (fd < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, tmp, strerror(errno));
		return -1;
	}
	if (((uid != (uid_t)geteuid() || gid != (gid_t)getegid()) &&
	     fchown(fd, uid, gid) != 0) ||
	    fchmod(fd, mode) != 0 || write(fd, text, len) != (ssize_t)len ||
	    fsync(fd) != 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, tmp, strerror(errno));
		close(fd);
		unlink(tmp);
		return -1;
	}
	close(fd);
	if (rename(tmp, path) != 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int write_conf(const char *theme, const char *palette,
		      const char *backdrop)
{
	char text[512];
	int len;

	if (mkdir(CONF_DIR, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "%s: %s: %s\n", prog, CONF_DIR,
			strerror(errno));
		return -1;
	}
	if (palette[0])
		len = snprintf(text, sizeof(text),
			       "# The desktop theme, saved by "
			       "likeos-theme-save (Settings > Themes).\n"
			       "theme=%s\n"
			       "palette=%s\n"
			       "backdrop=%s\n",
			       theme, palette, backdrop);
	else
		len = snprintf(text, sizeof(text),
			       "# The desktop theme, saved by "
			       "likeos-theme-save (Settings > Themes).\n"
			       "theme=%s\n",
			       theme);
	if (len < 0 || (size_t)len >= sizeof(text))
		return -1;
	/* root's, as the directory is (the caller's own in a test build). */
	return replace_file(CONF_PATH, CONF_TMP, text, (size_t)len, 0644,
			    geteuid(), geteuid() == 0 ? 0 : getegid());
}

/* --- the login screen's copy -------------------------------------------- */

/* The [likeos] section of the greeter's file for the theme theme.conf
 * names (Classic when it names nothing that exists).  Its length, or -1. */
static int greeter_section(char *buf, size_t cap)
{
	static const char *const part[4] = { "bg", "fg", "ts", "bs" };
	struct theme_conf tc;
	struct theme_palette pal;
	char pic[512];
	size_t n;
	int k;

	theme_conf_read(CONF_PATH, &tc);
	if (theme_conf_resolve(&tc) == THEME_CDE &&
	    (theme_palette_load(tc.palette, &pal) != 0 ||
	     theme_backdrop_path(tc.backdrop, tc.palette, pic,
				 sizeof(pic)) != 0))
		tc.kind = THEME_CLASSIC;
	k = snprintf(buf, cap,
		     "[likeos]\n"
		     "# The desktop theme, for the login and lock screens: a "
		     "copy of\n"
		     "# /etc/likeos/theme.conf that likeos-theme-save keeps in "
		     "step.\n"
		     "# Change the theme in Settings > Themes, not here.\n"
		     "theme = %s\n",
		     tc.kind == THEME_CDE ? "cde" : "classic");
	if (k < 0 || (size_t)k >= cap)
		return -1;
	if (tc.kind != THEME_CDE)
		return k;
	n = (size_t)k;
	k = snprintf(buf + n, cap - n,
		     "palette = %s\n"
		     "backdrop = %s\n"
		     "backdrop_image = %s\n"
		     "backdrop_tile = %s\n",
		     tc.palette, tc.backdrop, pic,
		     theme_backdrop_is_tile(pic) ? "true" : "false");
	if (k < 0 || (size_t)k >= cap - n)
		return -1;
	n += (size_t)k;
	for (int s = 0; s < TS_COUNT; s++) {
		const unsigned int v[4] = { pal.slot[s].bg, pal.slot[s].fg,
					    pal.slot[s].ts, pal.slot[s].bs };

		for (int i = 0; i < 4; i++) {
			k = snprintf(buf + n, cap - n, "%s_%s = #%06x\n",
				     theme_slot_name((enum theme_slot)s),
				     part[i], v[i] & 0xffffffu);
			if (k < 0 || (size_t)k >= cap - n)
				return -1;
			n += (size_t)k;
		}
	}
	return (int)n;
}

/* Where the [likeos] section starts (the offset of its header line) and
 * where it ends (the start of the next section's header, or the end).
 * 0 when there is one. */
static int find_section(const char *text, size_t len, size_t *start,
			size_t *end)
{
	size_t at = 0;
	int in = 0;

	while (at < len) {
		const char *line = text + at;
		const char *nl = memchr(line, '\n', len - at);
		size_t ll = nl ? (size_t)(nl - line) : len - at;
		size_t i = 0, e = ll;

		while (i < ll && (line[i] == ' ' || line[i] == '\t'))
			i++;
		while (e > i && (line[e - 1] == ' ' || line[e - 1] == '\t' ||
				 line[e - 1] == '\r'))
			e--;
		if (i < e && line[i] == '[') {
			if (in) {
				*end = at;
				return 0;
			}
			if (e - i == 8 && memcmp(line + i, "[likeos]", 8) == 0) {
				in = 1;
				*start = at;
			}
		}
		at += ll + (nl ? 1 : 0);
	}
	if (!in)
		return -1;
	*end = len;
	return 0;
}

/* Bring the greeter's [likeos] section in step with theme.conf. */
static int sync_greeter(void)
{
	static char old[GREETER_MAX], out[GREETER_MAX + 8192];
	char section[4096];
	struct stat st;
	size_t len = 0, start, end, n = 0;
	int fd, k;
	ssize_t r;

	fd = open(GREETER_CONF, O_RDONLY | O_NOFOLLOW);
	if (fd < 0) {
		if (errno == ENOENT)
			return 0;
		fprintf(stderr, "%s: %s: %s\n", prog, GREETER_CONF,
			strerror(errno));
		return -1;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size >= GREETER_MAX) {
		fprintf(stderr, "%s: %s: not the greeter's settings\n", prog,
			GREETER_CONF);
		close(fd);
		return -1;
	}
	while ((r = read(fd, old + len, sizeof(old) - len)) > 0)
		len += (size_t)r;
	close(fd);
	if (r < 0 || len >= sizeof(old)) {
		fprintf(stderr, "%s: %s: cannot read it\n", prog, GREETER_CONF);
		return -1;
	}

	k = greeter_section(section, sizeof(section));
	if (k < 0)
		return -1;
	if (find_section(old, len, &start, &end) == 0) {
		/* In place of the old one; a section after it stays apart by
		 * a blank line, as it was. */
		memcpy(out, old, start);
		n = start;
		memcpy(out + n, section, (size_t)k);
		n += (size_t)k;
		if (end < len)
			out[n++] = '\n';
		memcpy(out + n, old + end, len - end);
		n += len - end;
	} else {
		/* At the end, after a blank line. */
		memcpy(out, old, len);
		n = len;
		if (n && out[n - 1] != '\n')
			out[n++] = '\n';
		if (n && (n < 2 || out[n - 2] != '\n'))
			out[n++] = '\n';
		memcpy(out + n, section, (size_t)k);
		n += (size_t)k;
	}
	if (n == len && memcmp(out, old, len) == 0)
		return 0;
	return replace_file(GREETER_CONF, GREETER_TMP, out, n,
			    st.st_mode & 0777, st.st_uid, st.st_gid);
}

/* The theme is saved: the login screen's copy follows.  The desktop has its
 * theme even when that fails, and the next login screen tries again. */
static int saved(void)
{
	if (sync_greeter() != 0)
		fprintf(stderr, "%s: the login screen keeps its theme until "
			"the next sign-in\n", prog);
	return 0;
}

int main(int argc, char **argv)
{
	umask(022);
	if (argc == 2 && strcmp(argv[1], "sync") == 0)
		return sync_greeter() == 0 ? 0 : 1;
	if (argc == 2 && strcmp(argv[1], "classic") == 0) {
		char palette[THEME_ID_MAX], backdrop[THEME_ID_MAX];

		current_cde(palette, backdrop);
		if (write_conf("classic", palette, backdrop) != 0)
			return 1;
		return saved();
	}
	if (argc == 4 && strcmp(argv[1], "cde") == 0) {
		if (!palette_ok(argv[2])) {
			fprintf(stderr, "%s: unknown palette '%s'\n", prog,
				argv[2]);
			return 2;
		}
		if (!backdrop_ok(argv[3], argv[2])) {
			fprintf(stderr, "%s: unknown backdrop '%s'\n", prog,
				argv[3]);
			return 2;
		}
		if (write_conf("cde", argv[2], argv[3]) != 0)
			return 1;
		return saved();
	}
	fprintf(stderr,
		"usage: %s classic\n"
		"       %s cde PALETTE BACKDROP\n"
		"       %s sync\n",
		prog, prog, prog);
	return 2;
}
