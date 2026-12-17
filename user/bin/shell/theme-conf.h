/* LikeOS -- the desktop theme setting and the CDE theme's data, as the
 * desktop's programs read them.
 *
 * The machine has one desktop theme, LikeOS Classic or LikeOS CDE, named in
 * /etc/likeos/theme.conf:
 *
 *	theme=classic		classic | cde
 *	palette=<id>		the CDE palette (kept, unused, under classic)
 *	backdrop=<id>		the CDE backdrop (likewise)
 *
 * A missing file, an unknown theme or a CDE palette or backdrop that does
 * not exist all mean Classic.  The file is written only by the setuid helper
 * likeos-theme-save (and by the installer, on the new system), always by
 * renaming a new file over the old one.
 *
 * The CDE theme's data lives in /usr/share/likeos/themes/cde:
 *  - palettes.list and backdrops.list, one id per line in display order;
 *    the first line is the default;
 *  - palettes/<id>.conf, one palette: name=<Display Name> and, for each
 *    slot S of active inactive ws1 ws2 ws3 ws4 panel window text select,
 *    S_bg, S_fg, S_ts and S_bs as #rrggbb (background, the text on it, the
 *    light top shadow and the dark bottom shadow);
 *  - backdrops/<backdrop>-<palette>.png, the backdrop recoloured to the
 *    palette: a tile, or a full-size picture (the sky);
 *  - thumbs/palette-<id>.png and thumbs/backdrop-<backdrop>-<palette>.png,
 *    small previews.
 *
 * The session publishes the theme in use on the root window as the
 * UTF8_STRING property _LIKEOS_THEME: "classic" or
 * "cde:<palette>:<backdrop>" (likeos-themed).
 *
 * Plain C and libc only: likeos-themed, which has no GLib, uses it too.
 * The paths are compile-time defaults, so a test build can point them at
 * files of its own.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_THEME_CONF_H
#define _LIKEOS_THEME_CONF_H

#include <stddef.h>

#ifndef THEME_CONF_PATH
#define THEME_CONF_PATH "/etc/likeos/theme.conf"
#endif
#ifndef THEME_CDE_DIR
#define THEME_CDE_DIR "/usr/share/likeos/themes/cde"
#endif

/* The root window property the session publishes the theme in. */
#define THEME_PROPERTY "_LIKEOS_THEME"

enum theme_kind {
	THEME_CLASSIC = 0,
	THEME_CDE = 1,
};

/* Palette and backdrop ids: letters, digits, '_' and '-', 1..47 bytes. */
#define THEME_ID_MAX 48

struct theme_conf {
	enum theme_kind kind;
	char palette[THEME_ID_MAX];  /* "" when none */
	char backdrop[THEME_ID_MAX]; /* "" when none */
};

/* Is `s' a well-formed palette or backdrop id? */
int theme_id_ok(const char *s);

/* Read a theme.conf (THEME_CONF_PATH when path is NULL) as it is written,
 * without checking the CDE data: a missing or unreadable file, or an
 * unknown theme, read as Classic with no palette or backdrop. */
void theme_conf_read(const char *path, struct theme_conf *out);

/* Make a setting usable: for CDE, an empty palette or backdrop becomes the
 * default (the first line of its list), and a palette or backdrop that does
 * not exist turns the whole setting into Classic.  Returns the kind. */
enum theme_kind theme_conf_resolve(struct theme_conf *tc);

/* The setting in use: theme_conf_read() and theme_conf_resolve(). */
enum theme_kind theme_conf_load(struct theme_conf *out);

/* The _LIKEOS_THEME value for a resolved setting, and back.  The parse
 * accepts exactly what the format makes; anything else is Classic. */
void theme_conf_to_property(const struct theme_conf *tc, char *buf,
			    size_t cap);
void theme_conf_from_property(const char *value, struct theme_conf *out);

/* Do two settings name the same theme?  Palette and backdrop count only
 * for CDE. */
int theme_conf_same(const struct theme_conf *a, const struct theme_conf *b);

/* --- the CDE data --------------------------------------------------------- */

/* The ids of palettes.list or backdrops.list ("palettes" or "backdrops"),
 * up to `max', in order.  Malformed lines are skipped.  Returns the count. */
int theme_list_read(const char *list, char ids[][THEME_ID_MAX], int max);

/* The default: the list's first id, or "" (0 returned) when it has none. */
int theme_list_first(const char *list, char *out, size_t cap);

/* A palette's ten slots. */
enum theme_slot {
	TS_ACTIVE,
	TS_INACTIVE,
	TS_WS1,
	TS_WS2,
	TS_WS3,
	TS_WS4,
	TS_PANEL,
	TS_WINDOW,
	TS_TEXT,
	TS_SELECT,
	TS_COUNT
};

/* One slot as 0xRRGGBB. */
struct theme_colors {
	unsigned int bg, fg, ts, bs;
};

struct theme_palette {
	char id[THEME_ID_MAX];
	char name[64];
	struct theme_colors slot[TS_COUNT];
};

/* The slot's name in a palette file and in ctwmrc.in ("active", ...). */
const char *theme_slot_name(enum theme_slot s);

/* Load palettes/<id>.conf.  Every slot has to be there; 0 on success. */
int theme_palette_load(const char *id, struct theme_palette *out);

/* A neutral grey-blue palette, for when the data cannot be read. */
void theme_palette_fallback(struct theme_palette *out);

/* The backdrop's picture for a palette: backdrops/<backdrop>-<palette>.png,
 * else backdrops/<backdrop>.png.  0 and the path when one exists. */
int theme_backdrop_path(const char *backdrop, const char *palette, char *buf,
			size_t cap);

/* How a backdrop picture is laid on the screen: a tile is repeated, a
 * picture at least 640 pixels wide (the sky) is stretched.  Read from the
 * PNG header; 1 for tile, 0 for stretch. */
int theme_backdrop_is_tile(const char *png_path);

#endif /* _LIKEOS_THEME_CONF_H */
