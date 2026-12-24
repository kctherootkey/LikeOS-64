/* LikeOS -- likeos-themed, the session's theme daemon.
 *
 * Usage: likeos-themed [--prepare | --programs | --terminal | --xsettings |
 *                       --cursor-theme | --foreground]
 *
 * The desktop has one theme for the whole machine, LikeOS Classic or LikeOS
 * CDE in a palette with a backdrop, named in /etc/likeos/theme.conf (see
 * theme-conf.h).  This program makes a running session follow that file:
 *
 *  1. It is the session's XSETTINGS manager: it owns the _XSETTINGS_S<n>
 *     selection and publishes Net/ThemeName, Net/IconThemeName,
 *     Gtk/FontName, Gtk/MonospaceFontName, Gtk/CursorThemeName and
 *     Gtk/OverlayScrolling, which every GTK 3 program reads and follows the
 *     moment they change.  Classic publishes exactly what GTK would take
 *     from its settings.ini files without a manager -- the user's own
 *     (~/.config/gtk-3.0/settings.ini) over the system's (LikeOS, LikeOS,
 *     Selawik 9, the LikeOS cursors) -- so Classic is what it always was.
 *     CDE publishes the palette's GTK theme LikeOS-CDE-<palette> and the
 *     LikeOS-CDE icons whatever the files say (they are the theme), and the
 *     user's own font, cursors and overlay scroll bars when their
 *     settings.ini sets them, else DejaVu Serif 10, the CDE cursors
 *     (LikeOS-CDE-Cursors) and scroll bars that are always there.  The user's
 *     file is watched, and a change to it is published at once.  Settings
 *     it does not publish still come from settings.ini.
 *  2. It sets the root window property _LIKEOS_THEME ("classic" or
 *     "cde:<palette>:<backdrop>"), which the taskbar follows.
 *  3. It writes the window manager's configuration, ~/.cache/likeos/ctwmrc
 *     -- a copy of /etc/X11/ctwm/system.ctwmrc for Classic, the CDE
 *     template with the palette's colours filled in for CDE -- which
 *     xinitrc starts ctwm with, and on a change restarts ctwm (SIGHUP to the
 *     pid in ~/.ctwm.pid) so it takes the new frames.  A user with a file
 *     of their own that ctwm reads (~/.ctwmrc, ~/.twmrc, or either with
 *     the screen's number after a dot) keeps it, and ctwm is left alone.
 *  4. It writes the session's X resources, ~/.cache/likeos/Xresources:
 *     /etc/X11/Xresources as it is for Classic, with the palette's xterm
 *     colours (the ground, text, cursor, selection and 16 ANSI colours
 *     that all read on that ground), DejaVu Sans Mono and the CDE cursor
 *     theme (Xcursor.theme) after it for CDE.  xinitrc points
 *     $XENVIRONMENT at it, so every xterm started afterwards reads it.
 *  5. When the theme differs from the one last applied for this user
 *     (recorded in ~/.config/likeos/theme-applied), it brings the user's
 *     own settings in step:
 *     - the desktop (PCManFM): the wallpaper -- the backdrop, tiled or
 *       stretched -- and the icon labels' colours, font and boxes, in the
 *       desktop's configuration (desktop-items-<n>.conf, one for each
 *       monitor, group "*").  A running desktop does not read those files
 *       again, and writes its own copy back whenever it saves (an icon
 *       moved), so it is turned off (pcmanfm --desktop-off), the files
 *       written once its process (_NET_WM_PID of its window) has gone, and
 *       the desktop started again;
 *     - the terminal (xfce4-terminal): its colours (the same as xterm's,
 *       its ANSI palette included) and DejaVu Sans Mono through xfconf, which it follows live -- only the settings still at
 *       their defaults or at what was written here last, so a terminal
 *       setting the user chose stays (~/.config/likeos/
 *       theme-xfce4-terminal records what was written, and what was there
 *       before, which Classic gives back); a theme applied while the
 *       terminal is not installed is made up for when it is;
 *     and Classic gives back exactly the system defaults.  Anything the user
 *     changes afterwards -- a wallpaper of their own -- is left alone until
 *     the theme changes again.
 *  6. In the same way, each with a stamp of its own, the colours that
 *     galculator (its display) and Claws Mail (quotes, links, new mail, its
 *     log) keep in their own files -- only while the program is not
 *     running, because each writes its file back when it ends: a program
 *     that runs is brought in step once it has ended.
 *
 * xinitrc starts it before the desktop, the taskbar and the window manager.
 * It returns once the settings are published and its files written, and
 * goes on in the background; it leaves when the X server goes.  At the
 * start it also brings the login and lock screens' copy of the theme in
 * step (likeos-theme-save sync), for a desktop started with startx on a
 * machine whose graphical login never ran.
 * --foreground stays in the foreground; --prepare only writes the files
 * (and the login screen's copy) and exits; --programs only does 6 and
 * exits (3 when a program still waits); --terminal only brings the
 * terminal in step and exits; --xsettings prints what it would publish;
 * --cursor-theme prints the theme's X cursor theme, which xinitrc exports
 * as $XCURSOR_THEME before it starts the session's programs.
 *
 * The file is watched with inotify on its directory, because
 * likeos-theme-save replaces it by renaming a new one over it; the user's
 * gtk-3.0 directory likewise.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "theme-conf.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#define PROG "likeos-themed"

/* Compile-time defaults; a host test build points them elsewhere. */
#ifndef SYSTEM_CTWMRC
#define SYSTEM_CTWMRC "/etc/X11/ctwm/system.ctwmrc"
#endif
#ifndef SYSTEM_XRESOURCES
#define SYSTEM_XRESOURCES "/etc/X11/Xresources"
#endif
#ifndef SYSTEM_PCMANFM_CONF
#define SYSTEM_PCMANFM_CONF "/etc/xdg/pcmanfm/default/pcmanfm.conf"
#endif
#define CDE_CTWMRC_IN THEME_CDE_DIR "/ctwmrc.in"
#ifndef PCMANFM
#define PCMANFM "/usr/bin/pcmanfm"
#endif
#ifndef XFCONF_QUERY
#define XFCONF_QUERY "/usr/bin/xfconf-query"
#endif
#ifndef THEME_SAVE
#define THEME_SAVE "/usr/libexec/likeos-theme-save"
#endif
/* GTK's own settings files before the user's, in the order GTK reads them
 * ($XDG_CONFIG_DIRS comes between these and the user's). */
#ifndef GTK_DATA_SETTINGS
#define GTK_DATA_SETTINGS "/usr/share/gtk-3.0/settings.ini"
#endif
#ifndef GTK_SYSCONF_SETTINGS
#define GTK_SYSCONF_SETTINGS "/etc/gtk-3.0/settings.ini"
#endif

/* The X cursor themes (host/gen-cursors.c): Classic's, and CDE's, which
 * has the busy cursors in the CDE colours and inherits Classic's for every
 * other cursor. */
#define CLASSIC_CURSOR_THEME "LikeOS"
#define CDE_CURSOR_THEME "LikeOS-CDE-Cursors"

/* What a desktop is drawn with when the system's PCManFM configuration
 * cannot be read: the values that file ships (res/xorg/gtk3/pcmanfm.conf). */
#define CLASSIC_WALLPAPER "/usr/share/wallpapers/LikeOS.png"

static Display *dpy;
static Window root, owner;
static Atom a_selection, a_settings, a_manager, a_theme, a_utf8, a_pid;
static unsigned long serial;

static struct theme_conf cur;	  /* the theme being shown */
static int have_cur;
static struct theme_palette pal; /* its palette, under CDE */

static char path_rc[PATH_MAX], path_rc_tmp[PATH_MAX], path_xres[PATH_MAX],
	path_xres_tmp[PATH_MAX], path_stamp[PATH_MAX],
	path_pid[PATH_MAX], path_desk_dir[PATH_MAX],
	path_pcmanfm_user[PATH_MAX], path_galc[PATH_MAX],
	path_galc_tmp[PATH_MAX], path_claws[PATH_MAX], path_claws_tmp[PATH_MAX],
	path_claws_ours[PATH_MAX], path_term_ours[PATH_MAX],
	path_term_missed[PATH_MAX],
	path_config[PATH_MAX], path_gtk_dir[PATH_MAX];

static void join(char *buf, size_t cap, const char *a, const char *b);
static int keys_get(const char *text, const char *group, int implicit,
		    const char *key, char *out, size_t cap);

/* Bringing the user's settings in step (5 above). */
static enum {
	US_IDLE,
	US_DESK_OFF,  /* pcmanfm --desktop-off runs */
	US_DESK_GONE, /* waiting for the desktop's process to end */
} us_state;
static pid_t us_child;	    /* the --desktop-off client */
static pid_t us_desk_pid;   /* the desktop's process */
static struct timespec us_deadline;
static int us_again;	    /* the theme changed again meanwhile */

/* --- small file helpers -------------------------------------------------------- */

static void mkdirs(const char *path)
{
	char tmp[PATH_MAX];

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		mkdir(tmp, 0755);
		*p = '/';
	}
	mkdir(tmp, 0755);
}

static void mkdirs_for(const char *file)
{
	char dir[PATH_MAX];
	char *slash;

	snprintf(dir, sizeof(dir), "%s", file);
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		mkdirs(dir);
	}
}

/* The whole of a small file, NUL-terminated; NULL when it cannot be read. */
static char *slurp(const char *path, size_t *len_out)
{
	FILE *f = fopen(path, "r");
	char *buf = NULL;
	size_t len = 0, cap = 0;

	if (!f)
		return NULL;
	for (;;) {
		if (cap - len < 4096) {
			char *nb;

			cap = cap ? cap * 2 : 16384;
			if (cap > (4u << 20)) {
				free(buf);
				fclose(f);
				return NULL;
			}
			nb = realloc(buf, cap + 1);
			if (!nb) {
				free(buf);
				fclose(f);
				return NULL;
			}
			buf = nb;
		}
		size_t n = fread(buf + len, 1, cap - len, f);

		len += n;
		if (n == 0)
			break;
	}
	fclose(f);
	buf[len] = '\0';
	if (len_out)
		*len_out = len;
	return buf;
}

/* Replace `path' with `len' bytes of `data' (through a temporary file and a
 * rename).  Returns 1 when the content changed, 0 when it was the same
 * already, -1 on an error. */
static int replace_file(const char *path, const char *tmp, const char *data,
			size_t len)
{
	size_t old_len = 0;
	char *old = slurp(path, &old_len);
	int same = old && old_len == len && memcmp(old, data, len) == 0;
	FILE *f;

	struct stat st;

	free(old);
	if (same)
		return 0;
	mkdirs_for(path);
	f = fopen(tmp, "w");
	if (!f) {
		fprintf(stderr, PROG ": %s: %s\n", tmp, strerror(errno));
		return -1;
	}
	/* A file that is there keeps its permissions. */
	if (stat(path, &st) == 0)
		fchmod(fileno(f), st.st_mode & 07777);
	if (fwrite(data, 1, len, f) != len || fclose(f) != 0) {
		fprintf(stderr, PROG ": %s: %s\n", tmp, strerror(errno));
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0) {
		fprintf(stderr, PROG ": %s: %s\n", path, strerror(errno));
		unlink(tmp);
		return -1;
	}
	return 1;
}

/* A growing string. */
struct sbuf {
	char *d;
	size_t len, cap;
};

static void sb_add(struct sbuf *b, const char *s, size_t n)
{
	if (b->len + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap * 2 : 4096;
		char *nd;

		while (cap < b->len + n + 1)
			cap *= 2;
		nd = realloc(b->d, cap);
		if (!nd)
			exit(1);
		b->d = nd;
		b->cap = cap;
	}
	memcpy(b->d + b->len, s, n);
	b->len += n;
	b->d[b->len] = '\0';
}

static void sb_str(struct sbuf *b, const char *s)
{
	sb_add(b, s, strlen(s));
}

static void sb_printf(struct sbuf *b, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void sb_printf(struct sbuf *b, const char *fmt, ...)
{
	char tmp[1024];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n > 0)
		sb_add(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n :
							 sizeof(tmp) - 1);
}

/* --- colours ------------------------------------------------------------------ */

static unsigned int mix(unsigned int a, unsigned int b, double t)
{
	unsigned int out = 0;

	for (int sh = 16; sh >= 0; sh -= 8) {
		double x = ((a >> sh) & 0xff) * (1 - t) + ((b >> sh) & 0xff) * t;

		out |= (unsigned int)(x + 0.5) << sh;
	}
	return out;
}

/* --- the terminal's colours ---------------------------------------------------- */

#define TERM_PI 3.14159265358979323846

/* Colours for text are judged by their contrast (relative luminance with
 * the exact sRGB curve) and made in OKLCH -- lightness, chroma, hue --
 * where a lighter or darker colour of a hue still looks like that hue. */
static double srgb_lin(double v)
{
	return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double rel_lum(unsigned int c)
{
	return 0.2126 * srgb_lin(((c >> 16) & 0xff) / 255.0) +
	       0.7152 * srgb_lin(((c >> 8) & 0xff) / 255.0) +
	       0.0722 * srgb_lin((c & 0xff) / 255.0);
}

static double text_contrast(unsigned int a, unsigned int b)
{
	double la = rel_lum(a), lb = rel_lum(b);

	return la > lb ? (la + 0.05) / (lb + 0.05) : (lb + 0.05) / (la + 0.05);
}

/* OKLCH (hue in degrees) as linear sRGB; 0 when outside the sRGB gamut. */
static int oklch_lin(double l, double c, double h, double rgb[3])
{
	double a = c * cos(h * TERM_PI / 180), b = c * sin(h * TERM_PI / 180);
	double l_ = l + 0.3963377774 * a + 0.2158037573 * b;
	double m_ = l - 0.1055613458 * a - 0.0638541728 * b;
	double s_ = l - 0.0894841775 * a - 1.2914855480 * b;
	double L = l_ * l_ * l_, M = m_ * m_ * m_, S = s_ * s_ * s_;

	rgb[0] = 4.0767416621 * L - 3.3077115913 * M + 0.2309699292 * S;
	rgb[1] = -1.2684380046 * L + 2.6097574011 * M - 0.3413193965 * S;
	rgb[2] = -0.0041960863 * L - 0.7034186147 * M + 1.7076147010 * S;
	for (int i = 0; i < 3; i++)
		if (rgb[i] < -1e-4 || rgb[i] > 1 + 1e-4)
			return 0;
	return 1;
}

/* The colour of lightness `l' and hue `h' with as much of the chroma `c'
 * as the sRGB gamut holds there. */
static unsigned int oklch(double l, double c, double h)
{
	double rgb[3], lo = 0, hi = c;
	unsigned int out = 0;

	if (!oklch_lin(l, c, h, rgb)) {
		for (int i = 0; i < 24; i++) {
			double mid = (lo + hi) / 2;

			if (oklch_lin(l, mid, h, rgb))
				lo = mid;
			else
				hi = mid;
		}
		oklch_lin(l, lo, h, rgb);
	}
	for (int i = 0; i < 3; i++) {
		double v = rgb[i] < 0 ? 0 : rgb[i] > 1 ? 1 : rgb[i];

		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		out = out << 8 | (unsigned int)(v * 255 + 0.5);
	}
	return out;
}

/* A colour's OKLCH lightness, chroma and hue. */
static void to_oklch(unsigned int c, double *l, double *ch, double *h)
{
	double r = srgb_lin(((c >> 16) & 0xff) / 255.0),
	       g = srgb_lin(((c >> 8) & 0xff) / 255.0),
	       b = srgb_lin((c & 0xff) / 255.0);
	double l_ = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
	double m_ = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
	double s_ = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
	double A = 1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_;
	double B = 0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_;

	*l = 0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_;
	*ch = sqrt(A * A + B * B);
	*h = atan2(B, A) * 180 / TERM_PI;
}

/* The darkest colour of the hue, from lightness `from' up, that reads on
 * `ground' (a dark one) with at least the contrast `want'. */
static double lightness_for(double c, double h, unsigned int ground,
			    double want, double from)
{
	double lo = from, hi = 1;

	if (text_contrast(oklch(from, c, h), ground) >= want)
		return from;
	for (int i = 0; i < 30; i++) {
		double mid = (lo + hi) / 2;

		if (text_contrast(oklch(mid, c, h), ground) >= want)
			hi = mid;
		else
			lo = mid;
	}
	return hi;
}

/* The terminal of a palette (xfce4-terminal and xterm alike). */
static struct term_scheme {
	unsigned int bg, fg, cursor;
	unsigned int ansi[16];
} term;

/* Normal text on the ground, and the colours of ANSI 1..6 (red, green,
 * yellow, blue, magenta, cyan): the contrast each has at least, and the
 * hue it is drawn in. */
#define TERM_NORMAL 4.6
#define TERM_BRIGHT 7.0
static const double term_hue[7] = { 0, 27, 142, 100, 265, 330, 200 };

/* The terminal's colours for the palette.  The ground is the palette's
 * slate (between the selection colour and its dark shadow) taken down to a
 * deep shade of the same hue: on a mid-tone ground no colour other than
 * black or white could be read.  Each ANSI colour is then the darkest of
 * its hue that reads on it -- 4.6:1 for colours 1..6, 7:1 for the bright
 * 9..14, which a bold text takes (ls draws directories in bold blue) --
 * so the colours stay as deep as they can and the light text 7 still
 * reads on them where they are a background (ls: 37;41, 37;44).  Green is
 * light enough for blue to read on it (ls: 34;42, a world-writable
 * directory such as /tmp).  0 is a black deeper than the ground, 8 a grey
 * that reads.  The cursor is the active frame colour, made light enough to
 * be seen. */
static void term_compute(void)
{
	const struct theme_colors *sel = &pal.slot[TS_SELECT];
	double l, c, h, cl, cc, ch, gc, nl[7];

	to_oklch(mix(sel->bg, sel->bs, 0.45), &l, &c, &h);
	gc = c < 0.03 ? c : 0.03;
	term.bg = oklch(0.24, gc, h);
	term.fg = oklch(0.93, c < 0.012 ? c : 0.012, h);
	term.ansi[0] = oklch(0.16, c < 0.02 ? c : 0.02, h);
	term.ansi[7] = oklch(0.95, c < 0.008 ? c : 0.008, h);
	term.ansi[15] = 0xffffff;
	term.ansi[8] = oklch(lightness_for(c < 0.012 ? c : 0.012, h, term.bg,
					   TERM_NORMAL, 0),
			     c < 0.012 ? c : 0.012, h);
	for (int i = 1; i <= 6; i++) {
		nl[i] = lightness_for(0.3, term_hue[i], term.bg, TERM_NORMAL,
				      0);
		if (i == 2)
			continue;
		term.ansi[i] = oklch(nl[i], 0.3, term_hue[i]);
	}
	/* Green: blue on it reads too, at the contrast of large text. */
	while (nl[2] < 0.99 &&
	       text_contrast(oklch(nl[2], 0.3, term_hue[2]), term.ansi[4]) <
		       3.0)
		nl[2] += 0.002;
	term.ansi[2] = oklch(nl[2], 0.3, term_hue[2]);
	for (int i = 1; i <= 6; i++) {
		double b = lightness_for(0.3, term_hue[i], term.bg, TERM_BRIGHT,
					 nl[i] + 0.015);

		term.ansi[8 + i] = oklch(b > 0.985 ? 0.985 : b, 0.3,
					 term_hue[i]);
	}
	to_oklch(pal.slot[TS_ACTIVE].bg, &cl, &cc, &ch);
	term.cursor = oklch(lightness_for(cc, ch, term.bg, 3.0, cl), cc, ch);
}

/* The palette as xfce4-terminal's color-palette wants it. */
static void term_palette_str(char *out, size_t cap)
{
	size_t n = 0;

	out[0] = '\0';
	for (int i = 0; i < 16 && n < cap; i++)
		n += (size_t)snprintf(out + n, cap - n, "%s#%06x",
				      i ? ";" : "", term.ansi[i]);
}

/* --- the window manager's configuration ---------------------------------------- */

/* The CDE template with its @SLOT_KEY@ tokens (@ACTIVE_BG@, @PANEL_TS@ ...)
 * and @PALETTE_NAME@ filled in from the palette.  NULL when the template
 * cannot be read. */
static char *cde_ctwmrc(size_t *len_out)
{
	char *in = slurp(CDE_CTWMRC_IN, NULL);
	struct sbuf out = { 0 };

	if (!in)
		return NULL;
	for (const char *p = in; *p;) {
		const char *end = *p == '@' ? strchr(p + 1, '@') : NULL;
		char tok[64], val[80];
		int done = 0;

		if (end && (size_t)(end - p - 1) < sizeof(tok)) {
			memcpy(tok, p + 1, (size_t)(end - p - 1));
			tok[end - p - 1] = '\0';
			if (strcmp(tok, "PALETTE_NAME") == 0) {
				snprintf(val, sizeof(val), "%s", pal.name);
				done = 1;
			}
			for (int s = 0; !done && s < TS_COUNT; s++) {
				const char *n = theme_slot_name(s);
				const struct theme_colors *c = &pal.slot[s];
				size_t nl = strlen(n);
				const char *k = tok + nl + 1;
				unsigned int v;

				if (strncasecmp(tok, n, nl) != 0 ||
				    tok[nl] != '_')
					continue;
				if (strcmp(k, "BG") == 0)
					v = c->bg;
				else if (strcmp(k, "FG") == 0)
					v = c->fg;
				else if (strcmp(k, "TS") == 0)
					v = c->ts;
				else if (strcmp(k, "BS") == 0)
					v = c->bs;
				else
					continue;
				snprintf(val, sizeof(val), "#%06x", v);
				done = 1;
			}
		}
		if (done) {
			sb_str(&out, val);
			p = end + 1;
			continue;
		}
		sb_add(&out, p, 1);
		p++;
	}
	free(in);
	*len_out = out.len;
	return out.d;
}

/* Write ~/.cache/likeos/ctwmrc for the current theme.  1 when it changed. */
static int write_ctwmrc(void)
{
	size_t len = 0;
	char *data = NULL;
	int r;

	if (cur.kind == THEME_CDE)
		data = cde_ctwmrc(&len);
	if (!data)
		data = slurp(SYSTEM_CTWMRC, &len);
	if (!data) {
		fprintf(stderr, PROG ": %s: %s\n", SYSTEM_CTWMRC,
			strerror(errno));
		return -1;
	}
	r = replace_file(path_rc, path_rc_tmp, data, len);
	free(data);
	return r;
}

/* Does the user have a file of their own that ctwm reads instead of the
 * system's?  Then xinitrc started ctwm without ours (the same names). */
static int own_wm_rc(void)
{
	static const char *const names[] = { "/.ctwmrc", "/.twmrc" };
	const char *home = getenv("HOME");
	char path[PATH_MAX];

	if (!home || !*home)
		home = "/";
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		snprintf(path, sizeof(path), "%s%s", home, names[i]);
		if (access(path, F_OK) == 0)
			return 1;
		snprintf(path, sizeof(path), "%s%s.%d", home, names[i],
			 dpy ? DefaultScreen(dpy) : 0);
		if (access(path, F_OK) == 0)
			return 1;
	}
	return 0;
}

/* Restart ctwm, so it reads its file again -- the pid xinitrc recorded,
 * and only when that process really is ctwm (a stale file from an earlier
 * session would name some other process). */
static void restart_wm(void)
{
	char *text, comm_path[64];
	char *comm;
	long pid;

	if (own_wm_rc())
		return; /* the user's own file: not ours to restart */
	text = slurp(path_pid, NULL);
	if (!text)
		return;
	pid = strtol(text, NULL, 10);
	free(text);
	if (pid <= 1)
		return;
	snprintf(comm_path, sizeof(comm_path), "/proc/%ld/comm", pid);
	comm = slurp(comm_path, NULL);
	if (!comm || strncmp(comm, "ctwm", 4) != 0) {
		free(comm);
		return;
	}
	free(comm);
	kill((pid_t)pid, SIGHUP);
}

/* --- the X resources ------------------------------------------------------------ */

/* ~/.cache/likeos/Xresources: the system's file, and for CDE the xterm
 * colours and font and the CDE cursor theme after it (a later line of the
 * same name wins). */
static void write_xresources(void)
{
	struct sbuf b = { 0 };
	char *sys = slurp(SYSTEM_XRESOURCES, NULL);

	if (sys) {
		sb_str(&b, sys);
		free(sys);
	}
	if (cur.kind == THEME_CDE) {
		const struct theme_colors *w = &pal.slot[TS_WINDOW];
		const struct theme_colors *sel = &pal.slot[TS_SELECT];

		term_compute();
		if (b.len && b.d[b.len - 1] != '\n')
			sb_str(&b, "\n");
		sb_printf(&b,
			  "\n! LikeOS CDE, palette %s (likeos-themed)\n"
			  "XTerm*VT100*background:\t#%06x\n"
			  "XTerm*VT100*foreground:\t#%06x\n"
			  "XTerm*VT100*cursorColor:\t#%06x\n"
			  "XTerm*VT100*highlightColor:\t#%06x\n"
			  "XTerm*VT100*highlightTextColor:\t#%06x\n"
			  "XTerm*VT100*highlightColorMode:\ttrue\n",
			  pal.name, term.bg, term.fg, term.cursor, sel->bg,
			  sel->fg);
		/* The ANSI colours; bold text takes the bright 8..15
		 * (boldColors). */
		for (int i = 0; i < 16; i++)
			sb_printf(&b, "XTerm*VT100*color%d:\t#%06x\n", i,
				  term.ansi[i]);
		sb_printf(&b,
			  "XTerm*VT100*faceName:\tDejaVu Sans Mono\n"
			  "XTerm*VT100*faceSize:\t9\n"
			  "XTerm*scrollbar.background:\t#%06x\n"
			  "XTerm*scrollbar.foreground:\t#%06x\n"
			  "XTerm*scrollbar.borderColor:\t#%06x\n"
			  "Xcursor.theme:\t" CDE_CURSOR_THEME "\n",
			  w->bg, w->ts, w->bs);
	}
	if (!b.d)
		sb_str(&b, "");
	replace_file(path_xres, path_xres_tmp, b.d, b.len);
	free(b.d);
}

/* --- GTK's settings files ---------------------------------------------------------- */

/* What GTK's settings.ini files say of the settings published here: ""
 * or -1 where they say nothing. */
struct gtk_ini {
	char theme[128], icons[128], font[128], cursor[128];
	int overlay;
};

static struct gtk_ini ini_sys;	/* the system's files, in GTK's order */
static struct gtk_ini ini_user; /* the user's own */

static void ini_read(const char *path, struct gtk_ini *g)
{
	char *text = slurp(path, NULL);
	char v[128];

	if (!text)
		return;
	if (keys_get(text, "Settings", 0, "gtk-theme-name", v, sizeof(v)) &&
	    v[0])
		snprintf(g->theme, sizeof(g->theme), "%s", v);
	if (keys_get(text, "Settings", 0, "gtk-icon-theme-name", v,
		     sizeof(v)) &&
	    v[0])
		snprintf(g->icons, sizeof(g->icons), "%s", v);
	if (keys_get(text, "Settings", 0, "gtk-font-name", v, sizeof(v)) &&
	    v[0])
		snprintf(g->font, sizeof(g->font), "%s", v);
	if (keys_get(text, "Settings", 0, "gtk-cursor-theme-name", v,
		     sizeof(v)) &&
	    v[0])
		snprintf(g->cursor, sizeof(g->cursor), "%s", v);
	if (keys_get(text, "Settings", 0, "gtk-overlay-scrolling", v,
		     sizeof(v))) {
		if (strcmp(v, "true") == 0 || strcmp(v, "1") == 0)
			g->overlay = 1;
		else if (strcmp(v, "false") == 0 || strcmp(v, "0") == 0)
			g->overlay = 0;
	}
	free(text);
}

/* Read the files again, as GTK reads them: the system's, then
 * $XDG_CONFIG_DIRS in its order, then the user's (a later file wins). */
static void ini_load(void)
{
	const char *dirs = getenv("XDG_CONFIG_DIRS");
	char path[PATH_MAX + 32];

	memset(&ini_sys, 0, sizeof(ini_sys));
	memset(&ini_user, 0, sizeof(ini_user));
	ini_sys.overlay = ini_user.overlay = -1;
	ini_read(GTK_DATA_SETTINGS, &ini_sys);
	ini_read(GTK_SYSCONF_SETTINGS, &ini_sys);
	if (!dirs || !*dirs)
		dirs = "/etc/xdg";
	for (const char *d = dirs; *d;) {
		size_t n = strcspn(d, ":");

		if (n > 0 && n < PATH_MAX) {
			snprintf(path, sizeof(path), "%.*s/gtk-3.0/settings.ini",
				 (int)n, d);
			ini_read(path, &ini_sys);
		}
		d += n;
		if (*d == ':')
			d++;
	}
	snprintf(path, sizeof(path), "%s/settings.ini", path_gtk_dir);
	ini_read(path, &ini_user);
}

/* --- XSETTINGS ------------------------------------------------------------------ */

/* What is published.  Classic: exactly what GTK would take from its
 * settings files without a settings manager -- the user's own file over
 * the system's (LikeOS, LikeOS, Selawik 9 and the LikeOS cursors as LikeOS
 * ships it), GTK's own defaults where no file says -- so Classic is what
 * it always was, a user's own settings.ini included.  CDE: the palette's
 * GTK theme and the LikeOS-CDE icons whatever the files say (they are the
 * theme); the user's own font, cursors and overlay scroll bars when their
 * file sets them, else DejaVu Serif 10, the CDE cursors and scroll bars
 * that are always there. */
struct xs_values {
	char theme[128], icons[128], font[128], mono[64], cursor[128];
	int overlay;
};

static struct xs_values xs_shown; /* as published last */

static const char *pick(const char *user, const char *sys, const char *def)
{
	return user[0] ? user : sys[0] ? sys : def;
}

static void xs_values(struct xs_values *v)
{
	memset(v, 0, sizeof(*v));
	if (cur.kind == THEME_CDE) {
		snprintf(v->theme, sizeof(v->theme), "LikeOS-CDE-%s",
			 cur.palette);
		snprintf(v->icons, sizeof(v->icons), "LikeOS-CDE");
		snprintf(v->font, sizeof(v->font), "%s",
			 pick(ini_user.font, "", "DejaVu Serif 10"));
		snprintf(v->mono, sizeof(v->mono), "DejaVu Sans Mono 10");
		snprintf(v->cursor, sizeof(v->cursor), "%s",
			 pick(ini_user.cursor, "", CDE_CURSOR_THEME));
		v->overlay = ini_user.overlay >= 0 ? ini_user.overlay : 0;
		return;
	}
	snprintf(v->theme, sizeof(v->theme), "%s",
		 pick(ini_user.theme, ini_sys.theme, "Adwaita"));
	snprintf(v->icons, sizeof(v->icons), "%s",
		 pick(ini_user.icons, ini_sys.icons, "Adwaita"));
	snprintf(v->font, sizeof(v->font), "%s",
		 pick(ini_user.font, ini_sys.font, "Sans 10"));
	snprintf(v->mono, sizeof(v->mono), "DejaVu Sans Mono 9");
	snprintf(v->cursor, sizeof(v->cursor), "%s",
		 pick(ini_user.cursor, ini_sys.cursor, CLASSIC_CURSOR_THEME));
	v->overlay = ini_user.overlay >= 0 ? ini_user.overlay :
		     ini_sys.overlay >= 0  ? ini_sys.overlay :
					     1;
}


static void xs_u32(struct sbuf *b, uint32_t v)
{
	sb_add(b, (const char *)&v, 4); /* this machine's order, byte 0 says */
}

static void xs_pad(struct sbuf *b)
{
	static const char zero[4];

	if (b->len & 3)
		sb_add(b, zero, 4 - (b->len & 3));
}

static void xs_string(struct sbuf *b, const char *name, const char *value)
{
	char head[4] = { 1, 0, 0, 0 }; /* XSettingsTypeString */
	uint16_t nl = (uint16_t)strlen(name);

	memcpy(head + 2, &nl, 2);
	sb_add(b, head, 4);
	sb_add(b, name, nl);
	xs_pad(b);
	xs_u32(b, (uint32_t)serial); /* last-change-serial */
	xs_u32(b, (uint32_t)strlen(value));
	sb_add(b, value, strlen(value));
	xs_pad(b);
}

static void xs_int(struct sbuf *b, const char *name, int32_t value)
{
	char head[4] = { 0, 0, 0, 0 }; /* XSettingsTypeInteger */
	uint16_t nl = (uint16_t)strlen(name);

	memcpy(head + 2, &nl, 2);
	sb_add(b, head, 4);
	sb_add(b, name, nl);
	xs_pad(b);
	xs_u32(b, (uint32_t)serial); /* last-change-serial */
	xs_u32(b, (uint32_t)value);
}

static void xs_publish(void)
{
	struct sbuf b = { 0 };
	const uint32_t one = 1;
	char order[4] = { 0, 0, 0, 0 };
	struct xs_values v;

	xs_values(&v);
	/* LSBFirst (0) or MSBFirst (1): the order the numbers are in. */
	order[0] = *(const unsigned char *)&one == 1 ? LSBFirst : MSBFirst;
	sb_add(&b, order, 4);
	xs_u32(&b, (uint32_t)serial);
	xs_u32(&b, 6);
	xs_string(&b, "Net/ThemeName", v.theme);
	xs_string(&b, "Net/IconThemeName", v.icons);
	xs_string(&b, "Gtk/FontName", v.font);
	xs_string(&b, "Gtk/MonospaceFontName", v.mono);
	xs_string(&b, "Gtk/CursorThemeName", v.cursor);
	xs_int(&b, "Gtk/OverlayScrolling", v.overlay);
	XChangeProperty(dpy, owner, a_settings, a_settings, 8, PropModeReplace,
			(unsigned char *)b.d, (int)b.len);
	free(b.d);
	xs_shown = v;
	serial++;
}

/* A server timestamp: a zero-length append to our own window and the
 * PropertyNotify it causes.  The selection is never taken at CurrentTime. */
static Time server_time(void)
{
	XEvent ev;
	unsigned char nothing = 0;

	XChangeProperty(dpy, owner, a_theme, a_utf8, 8, PropModeAppend,
			&nothing, 0);
	for (;;) {
		XWindowEvent(dpy, owner, PropertyChangeMask, &ev);
		if (ev.type == PropertyNotify)
			return ev.xproperty.time;
	}
}

static int xs_acquire(void)
{
	XSetWindowAttributes swa;
	XEvent ev;
	Time t;
	char name[32];
	int screen = DefaultScreen(dpy);

	snprintf(name, sizeof(name), "_XSETTINGS_S%d", screen);
	a_selection = XInternAtom(dpy, name, False);
	a_settings = XInternAtom(dpy, "_XSETTINGS_SETTINGS", False);
	a_manager = XInternAtom(dpy, "MANAGER", False);

	swa.override_redirect = True;
	swa.event_mask = PropertyChangeMask;
	owner = XCreateWindow(dpy, root, -10, -10, 1, 1, 0, CopyFromParent,
			      InputOnly, CopyFromParent,
			      CWOverrideRedirect | CWEventMask, &swa);
	XStoreName(dpy, owner, PROG);
	t = server_time();
	xs_publish();
	XSetSelectionOwner(dpy, a_selection, owner, t);
	if (XGetSelectionOwner(dpy, a_selection) != owner) {
		fprintf(stderr, PROG ": cannot own %s\n", name);
		return -1;
	}
	/* Announce the new manager: a MANAGER client message to the root. */
	memset(&ev, 0, sizeof(ev));
	ev.xclient.type = ClientMessage;
	ev.xclient.window = root;
	ev.xclient.message_type = a_manager;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = (long)t;
	ev.xclient.data.l[1] = (long)a_selection;
	ev.xclient.data.l[2] = (long)owner;
	XSendEvent(dpy, root, False, StructureNotifyMask, &ev);
	return 0;
}

/* --- the user's settings: the desktop --------------------------------------------- */

/* The value of `key' in group `group' of a key file's text, into out;
 * 0 when there is none. */
static int keyfile_get(const char *text, const char *group, const char *key,
		       char *out, size_t cap)
{
	size_t gl = strlen(group), kl = strlen(key);
	int in = 0;

	for (const char *l = text; l && *l;) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);

		if (*l == '[')
			in = len >= gl + 2 && l[gl + 1] == ']' &&
			     strncmp(l + 1, group, gl) == 0;
		else if (in && len > kl && strncmp(l, key, kl) == 0 &&
			 l[kl] == '=') {
			size_t vl = len - kl - 1;

			if (vl >= cap)
				vl = cap - 1;
			memcpy(out, l + kl + 1, vl);
			out[vl] = '\0';
			return 1;
		}
		l = nl ? nl + 1 : NULL;
	}
	return 0;
}

/* The lines of group `group' of a key file's text (without its header). */
static void keyfile_group(const char *text, const char *group,
			  struct sbuf *out)
{
	size_t gl = strlen(group);
	int in = 0;

	for (const char *l = text; l && *l;) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);

		if (*l == '[')
			in = len >= gl + 2 && l[gl + 1] == ']' &&
			     strncmp(l + 1, group, gl) == 0;
		else if (in && len && *l != '#') {
			sb_add(out, l, len);
			sb_str(out, "\n");
		}
		l = nl ? nl + 1 : NULL;
	}
}

#define DESK_KEYS 8

/* The desktop's look for the current theme: wallpaper, its mode, and the
 * label colours and font.  Classic is the system configuration's own. */
static void desk_values(char vals[DESK_KEYS][PATH_MAX])
{
	static const char *const keys[DESK_KEYS] = {
		"wallpaper_mode", "wallpaper",	    "desktop_bg",
		"desktop_fg",	  "desktop_shadow", "desktop_font",
		"wallpaper_common", "desktop_label_box",
	};
	static const char *const classic[DESK_KEYS] = {
		"stretch", CLASSIC_WALLPAPER, "#000000", "#ffffff",
		"#000000", "Selawik 9",	      "1",	 "0",
	};

	if (cur.kind == THEME_CDE) {
		char path[PATH_MAX];
		int tile = 1;

		if (theme_backdrop_path(cur.backdrop, cur.palette, path,
					sizeof(path)) == 0)
			tile = theme_backdrop_is_tile(path);
		else
			path[0] = '\0';
		snprintf(vals[0], PATH_MAX, "%s", tile ? "tile" : "stretch");
		snprintf(vals[1], PATH_MAX, "%s", path);
		snprintf(vals[2], PATH_MAX, "#%06x", pal.slot[TS_PANEL].bg);
		/* Labels white on the dark boxes the desktop draws them in. */
		snprintf(vals[3], PATH_MAX, "#ffffff");
		snprintf(vals[4], PATH_MAX, "#000000");
		snprintf(vals[5], PATH_MAX, "DejaVu Serif 10");
		snprintf(vals[6], PATH_MAX, "1");
		snprintf(vals[7], PATH_MAX, "1");
		return;
	}
	{
		char *sys = slurp(SYSTEM_PCMANFM_CONF, NULL);

		for (int i = 0; i < DESK_KEYS; i++)
			if (!sys || !keyfile_get(sys, "desktop", keys[i],
						 vals[i], PATH_MAX))
				snprintf(vals[i], PATH_MAX, "%s", classic[i]);
		free(sys);
	}
}

/* The theme's keys a "*" group did not have yet, at its end. */
static void desk_rest(struct sbuf *out, const char *const keys[DESK_KEYS],
		      char vals[DESK_KEYS][PATH_MAX], int done[DESK_KEYS])
{
	for (int i = 0; i < DESK_KEYS; i++) {
		if (done[i])
			continue;
		sb_printf(out, "%s=%s\n", keys[i], vals[i]);
		done[i] = 1;
	}
}

/* Write one desktop's configuration (group "*" of desktop-items-<n>.conf)
 * with the theme's values.  A file that exists keeps everything else --
 * its other keys and the icons' places; a new one starts from the user's
 * own PCManFM defaults, or the system's, because a group "*" stands for the
 * whole desktop configuration and the desktop takes nothing else once it
 * is there.  Only while the desktop is not running: it would write its
 * own copy over it. */
static void desk_write(const char *path)
{
	static const char *const keys[DESK_KEYS] = {
		"wallpaper_mode", "wallpaper",	    "desktop_bg",
		"desktop_fg",	  "desktop_shadow", "desktop_font",
		"wallpaper_common", "desktop_label_box",
	};
	char vals[DESK_KEYS][PATH_MAX], tmp[PATH_MAX + 16];
	char *old = slurp(path, NULL);
	struct sbuf out = { 0 }, base = { 0 };
	int done[DESK_KEYS] = { 0 };
	int in_star = 0, had_star = 0;

	desk_values(vals);
	if (old) {
		for (const char *l = old; *l;) {
			const char *nl = strchr(l, '\n');
			size_t len = nl ? (size_t)(nl - l) : strlen(l);
			int skip = 0;

			if (*l == '[') {
				/* Close the "*" group with what it lacked. */
				if (in_star)
					desk_rest(&out, keys, vals, done);
				in_star = len >= 3 && strncmp(l, "[*]", 3) == 0;
				had_star |= in_star;
			} else if (in_star) {
				for (int i = 0; i < DESK_KEYS; i++) {
					size_t kl = strlen(keys[i]);

					if (len > kl &&
					    strncmp(l, keys[i], kl) == 0 &&
					    l[kl] == '=') {
						sb_printf(&out, "%s=%s\n",
							  keys[i], vals[i]);
						done[i] = 1;
						skip = 1;
					}
				}
			}
			if (!skip) {
				sb_add(&out, l, len);
				sb_str(&out, "\n");
			}
			if (!nl)
				break;
			l = nl + 1;
		}
		if (in_star)
			desk_rest(&out, keys, vals, done);
	}
	if (!had_star) {
		/* A new "*" group first, from the PCManFM defaults. */
		char *user = slurp(path_pcmanfm_user, NULL);
		char *sys = slurp(SYSTEM_PCMANFM_CONF, NULL);
		const char *src = user && strstr(user, "[desktop]") ? user :
								      sys;
		struct sbuf grp = { 0 };

		sb_str(&base, "[*]\n");
		if (src)
			keyfile_group(src, "desktop", &grp);
		for (const char *l = grp.d; l && *l;) {
			const char *nl = strchr(l, '\n');
			size_t len = nl ? (size_t)(nl - l) : strlen(l);
			int ours = 0;

			for (int i = 0; i < DESK_KEYS; i++) {
				size_t kl = strlen(keys[i]);

				if (len > kl && strncmp(l, keys[i], kl) == 0 &&
				    l[kl] == '=')
					ours = 1;
			}
			if (!ours) {
				sb_add(&base, l, len);
				sb_str(&base, "\n");
			}
			if (!nl)
				break;
			l = nl + 1;
		}
		for (int i = 0; i < DESK_KEYS; i++)
			sb_printf(&base, "%s=%s\n", keys[i], vals[i]);
		sb_str(&base, "\n");
		if (out.d)
			sb_str(&base, out.d);
		free(out.d);
		out = base;
		free(grp.d);
		free(user);
		free(sys);
	}
	free(old);
	snprintf(tmp, sizeof(tmp), "%s.likeos-tmp", path);
	if (out.d)
		replace_file(path, tmp, out.d, out.len);
	free(out.d);
}

/* Every desktop's configuration: PCManFM draws one desktop per monitor,
 * each with its own file (desktop-items-0.conf for the first, -1 for the
 * second, ...), so all that are there follow the theme; the first is
 * written also when it is not there yet. */
static void desk_write_all(void)
{
	char path[PATH_MAX + 32];
	unsigned int more[16];
	int n = 0;
	DIR *d = opendir(path_desk_dir);

	/* The numbers first: the directory changes while the files are
	 * written (each through a new file renamed over it). */
	while (d && n < 16) {
		struct dirent *e = readdir(d);
		const char *num;
		size_t digits;

		if (!e)
			break;
		if (strncmp(e->d_name, "desktop-items-", 14) != 0)
			continue;
		num = e->d_name + 14;
		digits = strspn(num, "0123456789");
		if (digits == 0 || digits > 4 || strcmp(num + digits, ".conf") != 0)
			continue;
		more[n] = (unsigned int)atoi(num);
		if (more[n] != 0)
			n++;
	}
	if (d)
		closedir(d);
	snprintf(path, sizeof(path), "%s/desktop-items-0.conf", path_desk_dir);
	desk_write(path);
	for (int i = 0; i < n; i++) {
		snprintf(path, sizeof(path), "%s/desktop-items-%u.conf",
			 path_desk_dir, more[i]);
		desk_write(path);
	}
}

/* The desktop's window (PCManFM names it "pcmanfm-desktop") and its
 * process; 0 when the desktop is not running. */
static pid_t desk_find(void)
{
	Window r, parent, *kids = NULL, *sub = NULL;
	unsigned int n = 0, m = 0;
	pid_t pid = 0;

	if (!XQueryTree(dpy, root, &r, &parent, &kids, &n))
		return 0;
	for (unsigned int i = 0; i < n && !pid; i++) {
		/* The window itself, or its frame's child. */
		Window cand[8];
		unsigned int nc = 0;

		cand[nc++] = kids[i];
		if (XQueryTree(dpy, kids[i], &r, &parent, &sub, &m)) {
			for (unsigned int j = 0; j < m && nc < 8; j++)
				cand[nc++] = sub[j];
			if (sub)
				XFree(sub);
			sub = NULL;
		}
		for (unsigned int c = 0; c < nc && !pid; c++) {
			char *name = NULL;
			Atom type;
			int fmt;
			unsigned long cnt, after;
			unsigned char *d = NULL;

			if (!XFetchName(dpy, cand[c], &name) || !name)
				continue;
			if (strcmp(name, "pcmanfm-desktop") == 0 &&
			    XGetWindowProperty(dpy, cand[c], a_pid, 0, 1,
					       False, XA_CARDINAL, &type, &fmt,
					       &cnt, &after, &d) == Success &&
			    type == XA_CARDINAL && cnt == 1 && d)
				pid = (pid_t)*(unsigned long *)d;
			if (d)
				XFree(d);
			XFree(name);
		}
	}
	if (kids)
		XFree(kids);
	return pid;
}

/* Start a program and forget it: a grandchild, so it is never ours to
 * wait for (the desktop, the terminal settings). */
static void spawn_detached(char *const argv[])
{
	pid_t pid = fork();

	if (pid < 0)
		return;
	if (pid == 0) {
		if (fork() == 0) {
			int fd = open("/dev/null", O_RDWR);

			setsid();
			if (fd >= 0) {
				dup2(fd, 0);
				if (fd > 2)
					close(fd);
			}
			execv(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	waitpid(pid, NULL, 0);
}

/* --- the user's settings: the terminal ------------------------------------------- */

/* xfce4-terminal's settings that follow the theme, through xfconf (the
 * program follows its channel live), each with its default: the
 * program's own, and for the font also the system's
 * (res/xorg/gtk3/xfce4-terminal.xml).  Like Claws Mail's colours below,
 * one is changed only while it is at its default or at what was written
 * here last -- a value the user chose stays -- and what was written here
 * is recorded in ~/.config/likeos/theme-xfce4-terminal with what it was
 * before, which Classic gives back. */
static const struct term_prop {
	const char *prop, *type, *def, *def2;
} term_props[] = {
	{ "/color-background", "string", "#000000", NULL },
	{ "/color-foreground", "string", "#ffffff", NULL },
	{ "/color-cursor", "string", "", NULL },
	{ "/color-cursor-use-default", "bool", "true", NULL },
	{ "/color-cursor-foreground", "string", "", NULL },
	{ "/color-selection", "string", "", NULL },
	{ "/color-selection-background", "string", "", NULL },
	{ "/color-selection-use-default", "bool", "true", NULL },
	{ "/color-use-theme", "bool", "false", NULL },
	{ "/font-name", "string", "Monospace 12", "DejaVu Sans Mono 9" },
	{ "/color-palette", "string",
	  "#000000;#aa0000;#00aa00;#aa5500;#0000aa;#aa00aa;#00aaaa;#aaaaaa;"
	  "#555555;#ff5555;#55ff55;#ffff55;#5555ff;#ff55ff;#55ffff;#ffffff",
	  NULL },
};
#define TERM_PROPS (sizeof(term_props) / sizeof(term_props[0]))

static int term_is_default(size_t i, const char *v)
{
	return strcasecmp(v, term_props[i].def) == 0 ||
	       (term_props[i].def2 && strcasecmp(v, term_props[i].def2) == 0);
}

static int wait_ok(pid_t pid)
{
	int status;

	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* The property's value now; 0 when it has none (or xfconf cannot say). */
static int term_query(const char *prop, char *out, size_t cap)
{
	int fd[2];
	size_t n = 0;
	ssize_t r;
	pid_t pid;
	char drain[256];

	out[0] = '\0';
	if (pipe(fd) != 0)
		return 0;
	pid = fork();
	if (pid < 0) {
		close(fd[0]);
		close(fd[1]);
		return 0;
	}
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		dup2(fd[1], 1);
		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 2);
		}
		execl(XFCONF_QUERY, "xfconf-query", "-c", "xfce4-terminal", "-p",
		      prop, (char *)NULL);
		_exit(127);
	}
	close(fd[1]);
	while ((r = read(fd[0], n + 1 < cap ? out + n : drain,
			 n + 1 < cap ? cap - 1 - n : sizeof(drain))) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n + 1 < cap)
			n += (size_t)r;
	}
	close(fd[0]);
	out[n] = '\0';
	out[strcspn(out, "\n")] = '\0';
	return wait_ok(pid);
}

/* Set the property (value non-NULL) or take it back to its default. */
static int term_write(size_t i, const char *value)
{
	pid_t pid = fork();

	if (pid < 0)
		return 0;
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
		}
		if (value)
			execl(XFCONF_QUERY, "xfconf-query", "-c",
			      "xfce4-terminal", "-p", term_props[i].prop, "-n",
			      "-t", term_props[i].type, "-s", value,
			      (char *)NULL);
		else
			execl(XFCONF_QUERY, "xfconf-query", "-c",
			      "xfce4-terminal", "-p", term_props[i].prop, "-r",
			      (char *)NULL);
		_exit(127);
	}
	return wait_ok(pid);
}

/* Bring the terminal in step with the theme (`vals': the CDE values, in
 * term_props' order), one run at a time (a lock beside the record). */
static void term_sync(const char *const vals[TERM_PROPS])
{
	char lock_path[PATH_MAX + 8], tmp[PATH_MAX + 8];
	char now[256], last[256], before[260];
	struct sbuf theme = { 0 }, prior = { 0 }, f = { 0 };
	char *ours;
	int lock;

	snprintf(lock_path, sizeof(lock_path), "%s.lock", path_term_ours);
	mkdirs_for(path_term_ours);
	lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (lock >= 0)
		flock(lock, LOCK_EX);
	ours = slurp(path_term_ours, NULL);
	for (size_t i = 0; i < TERM_PROPS; i++) {
		const char *p = term_props[i].prop;
		int have_now = term_query(p, now, sizeof(now));
		int have_last = ours && keys_get(ours, "theme", 0, p, last,
						 sizeof(last));
		int at_last = have_last && have_now && strcmp(now, last) == 0;
		int ok;

		if (!(ours && keys_get(ours, "before", 0, p, before,
				       sizeof(before))))
			snprintf(before, sizeof(before), "-");
		if (cur.kind == THEME_CDE) {
			/* The user's own value stays. */
			if (!at_last && have_now && !term_is_default(i, now))
				continue;
			/* Taken over now: what it was, for Classic. */
			if (!at_last)
				snprintf(before, sizeof(before), "%s%s",
					 have_now ? "=" : "-",
					 have_now ? now : "");
			ok = (have_now && strcmp(now, vals[i]) == 0) ||
			     term_write(i, vals[i]);
			if (!ok && !at_last)
				continue;
			sb_printf(&theme, "%s=%s\n", p, ok ? vals[i] : last);
			sb_printf(&prior, "%s=%s\n", p, before);
			continue;
		}
		/* Classic: what was there before, where the theme's value is
		 * still in place. */
		if (!at_last)
			continue;
		if (before[0] == '=' && !term_is_default(i, before + 1))
			ok = term_write(i, before + 1);
		else
			ok = term_write(i, NULL);
		if (!ok) {
			sb_printf(&theme, "%s=%s\n", p, last);
			sb_printf(&prior, "%s=%s\n", p, before);
		}
	}
	sb_str(&f, "# What likeos-themed last wrote into xfce4-terminal's "
		   "settings (theme), and what\n# each was before (before: '=' "
		   "and the value, or '-' when it had none).\n[theme]\n");
	if (theme.d)
		sb_str(&f, theme.d);
	sb_str(&f, "[before]\n");
	if (prior.d)
		sb_str(&f, prior.d);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path_term_ours);
	replace_file(path_term_ours, tmp, f.d, f.len);
	free(f.d);
	free(theme.d);
	free(prior.d);
	free(ours);
	if (lock >= 0)
		close(lock);
}

/* The CDE values of term_props for the palette. */
#define TERM_VAL_MAX 160
static void term_values(char vals[TERM_PROPS][TERM_VAL_MAX])
{
	const struct theme_colors *sel = &pal.slot[TS_SELECT];

	term_compute();
	snprintf(vals[0], TERM_VAL_MAX, "#%06x", term.bg);
	snprintf(vals[1], TERM_VAL_MAX, "#%06x", term.fg);
	snprintf(vals[2], TERM_VAL_MAX, "#%06x", term.cursor);
	snprintf(vals[3], TERM_VAL_MAX, "false");
	snprintf(vals[4], TERM_VAL_MAX, "#%06x", term.bg);
	snprintf(vals[5], TERM_VAL_MAX, "#%06x", sel->fg);
	snprintf(vals[6], TERM_VAL_MAX, "#%06x", sel->bg);
	snprintf(vals[7], TERM_VAL_MAX, "false");
	snprintf(vals[8], TERM_VAL_MAX, "false");
	snprintf(vals[9], TERM_VAL_MAX, "DejaVu Sans Mono 10");
	term_palette_str(vals[10], TERM_VAL_MAX);
}

/* term_sync() for the current theme, here (wait) or in a child of its own
 * (a session bus still starting up does not hold the session up). */
static void term_run(int wait)
{
	char v[TERM_PROPS][TERM_VAL_MAX];
	const char *vals[TERM_PROPS];
	pid_t pid;

	if (access(XFCONF_QUERY, X_OK) != 0) {
		/* Not installed now: apps_step() makes up for it once it is. */
		mkdirs_for(path_term_missed);
		close(open(path_term_missed, O_WRONLY | O_CREAT | O_CLOEXEC,
			   0644));
		return;
	}
	unlink(path_term_missed);
	term_values(v);
	for (size_t i = 0; i < TERM_PROPS; i++)
		vals[i] = v[i];
	if (wait) {
		term_sync(vals);
		return;
	}
	pid = fork();
	if (pid < 0)
		return;
	if (pid > 0) {
		waitpid(pid, NULL, 0); /* the intermediate child, at once */
		return;
	}
	if (fork() != 0)
		_exit(0);
	setsid();
	term_sync(vals);
	_exit(0);
}

static void term_apply(void)
{
	term_run(0);
}

/* --- the user's settings: when and how ------------------------------------------- */

static void write_stamp(const char *value)
{
	char tmp[PATH_MAX + 8], line[2 * THEME_ID_MAX + 16];
	int n = snprintf(line, sizeof(line), "%s\n", value);

	snprintf(tmp, sizeof(tmp), "%s.tmp", path_stamp);
	replace_file(path_stamp, tmp, line, (size_t)n);
}

/* Does the user's stamp differ from the theme shown?  A user who has never
 * had a theme applied and is on Classic has the system's defaults already:
 * the stamp is written and nothing is changed. */
static int user_needs_apply(void)
{
	char want[2 * THEME_ID_MAX + 8];
	char *stamp = slurp(path_stamp, NULL);
	int differs;

	theme_conf_to_property(&cur, want, sizeof(want));
	if (!stamp) {
		if (cur.kind == THEME_CLASSIC) {
			write_stamp(want);
			return 0;
		}
		return 1;
	}
	stamp[strcspn(stamp, "\r\n")] = '\0';
	differs = strcmp(stamp, want) != 0;
	free(stamp);
	return differs;
}

/* The desktop is off (or never was on): write its file, start it again
 * when it was running, and record the theme as applied. */
static void user_finish(int restart_desktop)
{
	char want[2 * THEME_ID_MAX + 8];

	desk_write_all();
	if (restart_desktop) {
		char *argv[] = { (char *)PCMANFM, (char *)"--desktop", NULL };

		spawn_detached(argv);
	}
	theme_conf_to_property(&cur, want, sizeof(want));
	write_stamp(want);
	us_state = US_IDLE;
	/* The theme changed again while the desktop was off: the desktop
	 * took the newest already, the terminal had the one before. */
	if (us_again) {
		us_again = 0;
		term_apply();
	}
}

static void user_apply(void)
{
	pid_t desk;

	if (us_state != US_IDLE) {
		us_again = 1; /* after the desktop has come back */
		return;
	}
	if (!user_needs_apply())
		return;
	term_apply();
	desk = dpy ? desk_find() : 0;
	if (desk <= 0) {
		user_finish(0);
		return;
	}
	/* The running desktop: off, and its file written once it has gone. */
	us_desk_pid = desk;
	us_child = fork();
	if (us_child < 0) {
		user_finish(0);
		return;
	}
	if (us_child == 0) {
		int fd = open("/dev/null", O_RDWR);

		if (fd >= 0) {
			dup2(fd, 0);
			if (fd > 2)
				close(fd);
		}
		execl(PCMANFM, "pcmanfm", "--desktop-off", (char *)NULL);
		_exit(127);
	}
	us_state = US_DESK_OFF;
	clock_gettime(CLOCK_MONOTONIC, &us_deadline);
	us_deadline.tv_sec += 5;
}

/* Is the process still there?  A zombie no longer counts: the desktop's
 * parent is the session script, which reaps it only when it gets to. */
static int pid_alive(pid_t pid)
{
	char path[64], *stat, *p;
	int alive;

	if (kill(pid, 0) != 0)
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	stat = slurp(path, NULL);
	if (!stat)
		return 1;
	p = strrchr(stat, ')');
	alive = !(p && p[1] == ' ' && (p[2] == 'Z' || p[2] == 'X'));
	free(stat);
	return alive;
}

/* Called from the main loop while a desktop restart is under way. */
static void user_step(void)
{
	struct timespec now;

	if (us_state == US_IDLE)
		return;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (us_state == US_DESK_OFF) {
		int status;
		pid_t r = waitpid(us_child, &status, WNOHANG);

		if (r == 0) {
			if (now.tv_sec < us_deadline.tv_sec)
				return;
			/* --desktop-off has not come back: ended, and the
			 * restart goes on without it. */
			kill(us_child, SIGKILL);
			while (waitpid(us_child, &status, 0) < 0 &&
			       errno == EINTR)
				;
		}
		us_child = 0;
		us_state = US_DESK_GONE;
		/* As long again for the desktop's process to end. */
		us_deadline = now;
		us_deadline.tv_sec += 5;
	}
	if (pid_alive(us_desk_pid) && now.tv_sec < us_deadline.tv_sec)
		return;
	user_finish(1);
}

/* --- the user's settings: programs that write their own files ------------------- */

/* galculator and Claws Mail keep their colours in files of their own and
 * write those files back when they end, so a change made while one runs
 * would be lost.  Each is brought in step with the theme only while it is
 * not running: at once when it is not, otherwise as soon as it has ended
 * (the main loop looks every few seconds) or at the next session start.
 * Each has its own stamp (theme-applied-<program>, like theme-applied), so
 * a program is changed once per change of theme, and what the user sets
 * afterwards stays. */

static int apps_pending;
static struct timespec apps_next; /* when to look again */

/* Is a process of this user called `comm' running? */
static int app_running(const char *comm)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	uid_t me = getuid();
	int found = 0;

	if (!d)
		return 0;
	while (!found && (e = readdir(d)) != NULL) {
		char path[64], name[32];
		struct stat st;
		FILE *f;

		if (e->d_name[0] < '1' || e->d_name[0] > '9')
			continue;
		snprintf(path, sizeof(path), "/proc/%.20s", e->d_name);
		if (stat(path, &st) != 0 || st.st_uid != me)
			continue;
		snprintf(path, sizeof(path), "/proc/%.20s/comm", e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f)) {
			name[strcspn(name, "\n")] = '\0';
			found = strcmp(name, comm) == 0;
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

/* Relative luminance, with the sRGB curve taken as a square (close
 * enough to tell readable from not), and the contrast of two colours. */
static double lum(unsigned int c)
{
	double r = ((c >> 16) & 0xff) / 255.0, g = ((c >> 8) & 0xff) / 255.0,
	       b = (c & 0xff) / 255.0;

	return 0.2126 * r * r + 0.7152 * g * g + 0.0722 * b * b;
}

static double contrast(unsigned int a, unsigned int b)
{
	double la = lum(a), lb = lum(b);

	return la > lb ? (la + 0.05) / (lb + 0.05) : (lb + 0.05) / (la + 0.05);
}

/* `c' as it reads on `bg': itself when it does, else lightened (on a dark
 * ground, where the palette's text `fg' is the lighter) or darkened (on a
 * light one) until it does -- towards white or black rather than towards
 * `fg', which keeps more of its hue.  3:1, the contrast asked of large
 * text: on the mid-tone grounds of some palettes anything clearer is close
 * to white, and a blue quote that is white is no longer told apart. */
static unsigned int readable_on(unsigned int c, unsigned int bg,
				unsigned int fg)
{
	unsigned int end = lum(fg) > lum(bg) ? 0xffffff : 0x000000;

	for (int i = 0; i <= 20; i++) {
		unsigned int m = mix(c, end, i / 20.0);

		if (contrast(m, bg) >= 3.0)
			return m;
	}
	return fg;
}

/* Set keys of a key file's group in `text' and return the new text:
 * each line of the group with one of the keys gets the new value, and the
 * keys it lacked come right after the group's header -- or, with no
 * header, at the top when lines before any header belong to the group
 * (`implicit'), else in a new group at the end.  `fmt' writes one line
 * from a key and a value.  A key with a NULL value is left alone. */
static char *keys_set(const char *text, const char *group, int implicit,
		      const char *fmt, const char *const *keys,
		      const char *const *vals, int n)
{
	struct sbuf out = { 0 }, add = { 0 };
	char header[64];
	int in = implicit, done[64] = { 0 }, had = 0;

	if (n > 64)
		n = 64;
	snprintf(header, sizeof(header), "[%s]", group);
	/* The lines for the keys a group lacks, once it is known which. */
	for (int pass = 0; pass < 2; pass++) {
		const char *l = text ? text : "";

		in = implicit;
		had = 0;
		free(out.d);
		out = (struct sbuf){ 0 };
		while (*l) {
			const char *nl = strchr(l, '\n');
			size_t len = nl ? (size_t)(nl - l) : strlen(l);
			const char *s = l, *t = l + len;
			int skip = 0;

			while (s < t && (*s == ' ' || *s == '\t'))
				s++;
			while (t > s && (t[-1] == ' ' || t[-1] == '\t' ||
					 t[-1] == '\r'))
				t--;
			if (s < t && *s == '[') {
				in = (size_t)(t - s) == strlen(header) &&
				     strncmp(s, header, strlen(header)) == 0;
				if (in && !had) {
					had = 1;
					sb_add(&out, l, len);
					sb_str(&out, "\n");
					if (pass && add.d)
						sb_str(&out, add.d);
					skip = 1;
				}
			} else if (in && *s != '#') {
				for (int i = 0; i < n; i++) {
					size_t kl = strlen(keys[i]);
					const char *p = s + kl;

					if ((size_t)(t - s) < kl ||
					    strncmp(s, keys[i], kl) != 0)
						continue;
					while (p < t && (*p == ' ' || *p == '\t'))
						p++;
					if (p >= t || *p != '=')
						continue;
					done[i] = 1;
					if (vals[i]) {
						sb_printf(&out, fmt, keys[i],
							  vals[i]);
						sb_str(&out, "\n");
						skip = 1;
					}
				}
			}
			if (!skip) {
				sb_add(&out, l, len);
				sb_str(&out, "\n");
			}
			if (!nl)
				break;
			l = nl + 1;
		}
		if (pass == 0) {
			for (int i = 0; i < n; i++) {
				if (done[i] || !vals[i])
					continue;
				sb_printf(&add, fmt, keys[i], vals[i]);
				sb_str(&add, "\n");
			}
			if (!add.d)
				break; /* nothing to add: pass 0 is the result */
		}
	}
	if (add.d && !had) {
		if (implicit) {
			struct sbuf top = { 0 };

			sb_str(&top, add.d);
			if (out.d)
				sb_str(&top, out.d);
			free(out.d);
			out = top;
		} else {
			if (out.len && out.d[out.len - 1] != '\n')
				sb_str(&out, "\n");
			sb_printf(&out, "%s\n", header);
			sb_str(&out, add.d);
		}
	}
	free(add.d);
	if (!out.d)
		sb_str(&out, "");
	return out.d;
}

/* The value of `key' in group `group' of a key file's text, without
 * quotes; 0 when it has none. */
static int keys_get(const char *text, const char *group, int implicit,
		    const char *key, char *out, size_t cap)
{
	char header[64];
	int in = implicit, found = 0;
	size_t kl = strlen(key);

	snprintf(header, sizeof(header), "[%s]", group);
	for (const char *l = text; l && *l;) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		const char *s = l, *t = l + len;

		while (s < t && (*s == ' ' || *s == '\t'))
			s++;
		while (t > s && (t[-1] == ' ' || t[-1] == '\t' || t[-1] == '\r'))
			t--;
		if (s < t && *s == '[') {
			in = (size_t)(t - s) == strlen(header) &&
			     strncmp(s, header, strlen(header)) == 0;
		} else if (in && (size_t)(t - s) > kl &&
			   strncmp(s, key, kl) == 0) {
			const char *p = s + kl;

			while (p < t && (*p == ' ' || *p == '\t'))
				p++;
			if (p < t && *p == '=') {
				p++;
				while (p < t && (*p == ' ' || *p == '\t'))
					p++;
				if (t - p >= 2 && *p == '"' && t[-1] == '"') {
					p++;
					t--;
				}
				snprintf(out, cap, "%.*s", (int)(t - p), p);
				found = 1; /* the last one counts */
			}
		}
		l = nl ? nl + 1 : NULL;
	}
	return found;
}

/* galculator's display: the text colours of the palette and DejaVu Serif
 * under CDE; galculator's own defaults under Classic.  1 when done. */
static int galc_apply(void)
{
	static const char *const keys[] = {
		"display_bkg_color",	       "display_result_color",
		"display_stack_color",	       "display_module_active_color",
		"display_module_inactive_color", "display_result_font",
		"display_stack_font",	       "display_module_font",
	};
	/* galculator's defaults (its config_file.h). */
	static const char *const classic[] = {
		"#ffffff", "black",	       "black",	      "black",
		"grey",	   "Sans Bold 26", "Sans Bold 11", "Sans Bold 8",
	};
	const int n = (int)(sizeof(keys) / sizeof(keys[0]));
	char cde[5][16];
	const char *vals[8];
	char *old = slurp(path_galc, NULL), *text;

	if (cur.kind == THEME_CDE) {
		const struct theme_colors *t = &pal.slot[TS_TEXT];

		snprintf(cde[0], 16, "#%06x", t->bg);
		snprintf(cde[1], 16, "#%06x", t->fg);
		snprintf(cde[2], 16, "#%06x", t->fg);
		snprintf(cde[3], 16, "#%06x", t->fg);
		snprintf(cde[4], 16, "#%06x", mix(t->fg, t->bg, 0.55));
		for (int i = 0; i < 5; i++)
			vals[i] = cde[i];
		vals[5] = "DejaVu Serif Bold 26";
		vals[6] = "DejaVu Serif Bold 11";
		vals[7] = "DejaVu Serif Bold 8";
	} else {
		/* No file: galculator starts with its defaults anyway. */
		if (!old)
			return 1;
		for (int i = 0; i < n; i++)
			vals[i] = classic[i];
	}
	/* A new file starts the way galculator writes its own. */
	if (!old) {
		old = strdup("\n[general]\n\n");
		if (!old)
			return 0;
	}
	text = keys_set(old, "general", 1, "%s=\"%s\"", keys, vals, n);
	replace_file(path_galc, path_galc_tmp, text, strlen(text));
	free(text);
	free(old);
	return 1;
}

/* Claws Mail's text colours: on a palette whose text ground is dark the
 * fixed blues, greens and blacks it shows quotes, links, new mail and its
 * log in cannot be read.  Under CDE each is the same colour made readable
 * on the palette's text ground, and the coloured labels (headers, tags,
 * the quick search) take the selection colours; under Classic they are
 * Claws Mail's defaults again.  A colour the user set to something else
 * -- neither Claws Mail's default nor what was written here last -- is
 * left alone.  The file has to exist: Claws Mail makes ~/.claws-mail on
 * its first start (from /etc/skel), and making it here would skip that. */
static int claws_apply(void)
{
	/* Claws Mail's own defaults (its prefs_common.c), and whether the
	 * colour is text (made readable) or a label pair's text (1) or
	 * ground (2). */
	static const struct {
		const char *key, *def;
		int pair;
	} k[] = {
		{ "quote_level1_color", "#0000b3", 0 },
		{ "quote_level2_color", "#0000b3", 0 },
		{ "quote_level3_color", "#0000b3", 0 },
		{ "uri_color", "#007f00", 0 },
		{ "emphasis_color", "#0000cf", 0 },
		{ "target_folder_color", "#da1cca", 0 },
		{ "marked_color", "#0000ff", 0 },
		{ "signature_color", "#797979", 0 },
		{ "color_new", "#0000b3", 0 },
		{ "misspelled_color", "#ff0000", 0 },
		{ "log_msg_color", "#00af00", 0 },
		{ "log_warn_color", "#af0000", 0 },
		{ "log_error_color", "#af0000", 0 },
		{ "log_in_color", "#000000", 0 },
		{ "log_out_color", "#0000ef", 0 },
		{ "log_status_ok_color", "#00af00", 0 },
		{ "log_status_nok_color", "#0000af", 0 },
		{ "log_status_skip_color", "#aa00aa", 0 },
		{ "diff_added_color", "#008b8b", 0 },
		{ "diff_deleted_color", "#6a5acd", 0 },
		{ "diff_hunk_color", "#a52a2a", 0 },
		{ "default_header_color", "#000000", 1 },
		{ "default_header_bgcolor", "#f5f6be", 2 },
		{ "tags_color", "#000000", 1 },
		{ "tags_bgcolor", "#f5f6be", 2 },
		{ "qs_active_color", "#000000", 1 },
		{ "qs_active_bgcolor", "#f5f6be", 2 },
	};
	enum { N = sizeof(k) / sizeof(k[0]) };
	const char *keys[N], *vals[N];
	char want[N][16], now[64], last[64];
	char *old, *ours, *text;
	struct sbuf rec = { 0 };

	if (access(path_claws, F_OK) != 0)
		return cur.kind != THEME_CDE; /* Classic: nothing to undo */
	old = slurp(path_claws, NULL);
	if (!old)
		return 0;
	ours = slurp(path_claws_ours, NULL);
	for (int i = 0; i < N; i++) {
		unsigned int c = (unsigned int)strtoul(k[i].def + 1, NULL, 16);

		keys[i] = k[i].key;
		if (cur.kind == THEME_CDE) {
			const struct theme_colors *t = &pal.slot[TS_TEXT];
			const struct theme_colors *s = &pal.slot[TS_SELECT];

			if (k[i].pair == 1)
				c = s->fg;
			else if (k[i].pair == 2)
				c = s->bg;
			else
				c = readable_on(c, t->bg, t->fg);
		}
		snprintf(want[i], 16, "#%06x", c);
		vals[i] = want[i];
		/* The user's own colour stays. */
		if (keys_get(old, "Common", 0, keys[i], now, sizeof(now)) &&
		    strcasecmp(now, k[i].def) != 0 &&
		    !(ours && keys_get(ours, "theme", 0, keys[i], last,
				       sizeof(last)) &&
		      strcasecmp(now, last) == 0))
			vals[i] = NULL;
		if (vals[i])
			sb_printf(&rec, "%s=%s\n", keys[i], vals[i]);
	}
	text = keys_set(old, "Common", 0, "%s=%s", keys, vals, N);
	if (replace_file(path_claws, path_claws_tmp, text, strlen(text)) >= 0) {
		struct sbuf f = { 0 };
		char tmp[PATH_MAX + 8];

		sb_str(&f, "# The colours likeos-themed last wrote into Claws "
			   "Mail's clawsrc.\n[theme]\n");
		if (rec.d)
			sb_str(&f, rec.d);
		snprintf(tmp, sizeof(tmp), "%s.tmp", path_claws_ours);
		replace_file(path_claws_ours, tmp, f.d, f.len);
		free(f.d);
	}
	free(rec.d);
	free(text);
	free(ours);
	free(old);
	return 1;
}

static const struct app {
	const char *comm, *stamp_name;
	const char *conf;	/* its file */
	int needs_conf;		/* changed when it is there, never made */
	int (*apply)(void);
} apps[] = {
	{ "galculator", "/.config/likeos/theme-applied-galculator", path_galc,
	  0, galc_apply },
	{ "claws-mail", "/.config/likeos/theme-applied-claws-mail", path_claws,
	  1, claws_apply },
};

/* Bring each program in step that is behind the theme and not running;
 * apps_pending counts those still waiting. */
static void apps_step(void)
{
	const char *home = getenv("HOME");
	char want[2 * THEME_ID_MAX + 8], line[2 * THEME_ID_MAX + 16];

	if (!home || !*home)
		home = "/";
	theme_conf_to_property(&cur, want, sizeof(want));
	apps_pending = 0;
	for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); i++) {
		char stamp_path[PATH_MAX], tmp[PATH_MAX + 8];
		char *stamp;
		int n;

		join(stamp_path, sizeof(stamp_path), home, apps[i].stamp_name);
		stamp = slurp(stamp_path, NULL);
		if (stamp)
			stamp[strcspn(stamp, "\r\n")] = '\0';
		n = snprintf(line, sizeof(line), "%s\n", want);
		snprintf(tmp, sizeof(tmp), "%s.tmp", stamp_path);
		/* Never themed and on Classic: it has its defaults already. */
		if (!stamp && cur.kind == THEME_CLASSIC) {
			replace_file(stamp_path, tmp, line, (size_t)n);
			continue;
		}
		if (stamp && strcmp(stamp, want) == 0) {
			free(stamp);
			continue;
		}
		free(stamp);
		/* Waiting for the program to make its file: no need to look
		 * for the program meanwhile. */
		if (apps[i].needs_conf && cur.kind == THEME_CDE &&
		    access(apps[i].conf, F_OK) != 0) {
			apps_pending++;
			continue;
		}
		if (app_running(apps[i].comm) || !apps[i].apply()) {
			apps_pending++;
			continue;
		}
		replace_file(stamp_path, tmp, line, (size_t)n);
	}
	/* A theme was applied while the terminal was not installed. */
	if (access(path_term_missed, F_OK) == 0) {
		if (access(XFCONF_QUERY, X_OK) == 0)
			term_apply();
		else
			apps_pending++;
	}
}

/* --- applying a theme ------------------------------------------------------------ */

static void set_root_property(void)
{
	char value[2 * THEME_ID_MAX + 8];

	theme_conf_to_property(&cur, value, sizeof(value));
	XChangeProperty(dpy, root, a_theme, a_utf8, 8, PropModeReplace,
			(unsigned char *)value, (int)strlen(value));
}

/* Read the file and take its theme.  0 when it is the one shown. */
static int load_theme(void)
{
	struct theme_conf tc;

	theme_conf_load(&tc);
	if (have_cur && theme_conf_same(&tc, &cur))
		return 0;
	cur = tc;
	have_cur = 1;
	if (cur.kind == THEME_CDE &&
	    theme_palette_load(cur.palette, &pal) != 0) {
		fprintf(stderr, PROG ": palette '%s' unreadable\n",
			cur.palette);
		theme_palette_fallback(&pal);
	}
	return 1;
}

/* A change of the file in a running session. */
static void apply_change(void)
{
	if (!load_theme())
		return;
	xs_publish();
	set_root_property();
	XFlush(dpy);
	write_xresources();
	if (write_ctwmrc() > 0)
		restart_wm();
	user_apply();
	apps_step();
}

/* --- the program ----------------------------------------------------------------- */

static int io_error(Display *d)
{
	(void)d;
	_exit(0); /* the X server is gone, and the session with it */
}

/* A window that went away while it was looked at (the desktop's search
 * walks other programs' windows) is no reason to end: Xlib's own handler
 * would exit, and the session would lose its settings manager. */
static int x_error(Display *d, XErrorEvent *e)
{
	(void)d;
	(void)e;
	return 0;
}

/* buf = a followed by b; a path too long for PATH_MAX ends the program
 * (nothing it would do with a cut path is right). */
static void join(char *buf, size_t cap, const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);

	if (la + lb >= cap) {
		fprintf(stderr, "likeos-themed: %s%s: path too long\n", a, b);
		exit(1);
	}
	memcpy(buf, a, la);
	memcpy(buf + la, b, lb + 1);
}

static void paths(void)
{
	const char *home = getenv("HOME");
	const char *xdg = getenv("XDG_CONFIG_HOME");
	char dir[PATH_MAX], conf[PATH_MAX];

	if (!home || !*home)
		home = "/";
	if (xdg && xdg[0] == '/')
		join(conf, sizeof(conf), xdg, "");
	else
		join(conf, sizeof(conf), home, "/.config");
	join(dir, sizeof(dir), home, "/.cache/likeos");
	mkdirs(dir);
	join(path_rc, sizeof(path_rc), dir, "/ctwmrc");
	join(path_rc_tmp, sizeof(path_rc_tmp), dir, "/ctwmrc.tmp");
	join(path_xres, sizeof(path_xres), dir, "/Xresources");
	join(path_xres_tmp, sizeof(path_xres_tmp), dir, "/Xresources.tmp");
	join(path_stamp, sizeof(path_stamp), home,
	     "/.config/likeos/theme-applied");
	join(path_pid, sizeof(path_pid), home, "/.ctwm.pid");
	join(path_desk_dir, sizeof(path_desk_dir), conf, "/pcmanfm/default");
	join(path_pcmanfm_user, sizeof(path_pcmanfm_user), conf,
	     "/pcmanfm/default/pcmanfm.conf");
	join(path_galc, sizeof(path_galc), conf, "/galculator/galculator.conf");
	join(path_galc_tmp, sizeof(path_galc_tmp), conf,
	     "/galculator/galculator.conf.likeos-tmp");
	join(path_claws, sizeof(path_claws), home, "/.claws-mail/clawsrc");
	join(path_claws_tmp, sizeof(path_claws_tmp), home,
	     "/.claws-mail/clawsrc.likeos-tmp");
	join(path_claws_ours, sizeof(path_claws_ours), home,
	     "/.config/likeos/theme-claws-mail");
	join(path_term_ours, sizeof(path_term_ours), home,
	     "/.config/likeos/theme-xfce4-terminal");
	join(path_term_missed, sizeof(path_term_missed), home,
	     "/.config/likeos/theme-xfce4-terminal-missed");
	join(path_config, sizeof(path_config), conf, "");
	join(path_gtk_dir, sizeof(path_gtk_dir), conf, "/gtk-3.0");
}

/* The watches: the theme file's directory (likeos-theme-save renames a new
 * file over it), the user's configuration directory (for gtk-3.0 coming
 * and going) and gtk-3.0 itself (settings.ini); -1 where there is none. */
static int wd_conf = -1, wd_config = -1, wd_gtk = -1;

#define WATCH_MASK                                                        \
	(IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE)

static void watch_gtk(int fd)
{
	if (wd_gtk < 0)
		wd_gtk = inotify_add_watch(fd, path_gtk_dir, WATCH_MASK);
}

static int watch_conf(void)
{
	char dir[PATH_MAX];
	char *slash;
	int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

	if (fd < 0)
		return -1;
	snprintf(dir, sizeof(dir), "%s", THEME_CONF_PATH);
	slash = strrchr(dir, '/');
	if (slash)
		*slash = '\0';
	wd_conf = inotify_add_watch(fd, dir, WATCH_MASK);
	if (wd_conf < 0)
		fprintf(stderr, PROG ": %s: %s\n", dir, strerror(errno));
	mkdirs(path_config);
	wd_config = inotify_add_watch(fd, path_config, WATCH_MASK);
	watch_gtk(fd);
	if (wd_conf < 0 && wd_config < 0 && wd_gtk < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Read the events: did they name the theme file (*theme), or the user's
 * GTK settings (*gtk)? */
static void watch_read(int fd, int *theme, int *gtk)
{
	char buf[4096]
		__attribute__((aligned(__alignof__(struct inotify_event))));
	const char *base = strrchr(THEME_CONF_PATH, '/');
	ssize_t n;

	base = base ? base + 1 : THEME_CONF_PATH;
	*theme = *gtk = 0;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *e = (struct inotify_event *)p;
			const char *name = e->len ? e->name : "";

			if (e->mask & IN_Q_OVERFLOW) {
				*theme = *gtk = 1;
			} else if (e->wd == wd_conf) {
				if (strcmp(name, base) == 0)
					*theme = 1;
			} else if (e->wd == wd_config) {
				if (strcmp(name, "gtk-3.0") == 0)
					*gtk = 1;
			} else if (e->wd == wd_gtk) {
				if (e->mask & IN_IGNORED) {
					wd_gtk = -1; /* the directory went */
					*gtk = 1;
				} else if (strcmp(name, "settings.ini") == 0) {
					*gtk = 1;
				}
			}
			p += sizeof(*e) + e->len;
		}
	}
	if (*gtk)
		watch_gtk(fd); /* gtk-3.0 may be new */
}

/* The user's GTK settings changed (ini_load() has read them): published
 * again when that changes what is published. */
static void gtk_change(void)
{
	struct xs_values v;

	xs_values(&v);
	if (memcmp(&v, &xs_shown, sizeof(v)) != 0) {
		xs_publish();
		XFlush(dpy);
	}
}

static void handle_x(void)
{
	while (XPending(dpy)) {
		XEvent ev;

		XNextEvent(dpy, &ev);
		/* Another manager took the selection over: it is theirs. */
		if (ev.type == SelectionClear &&
		    ev.xselectionclear.selection == a_selection)
			exit(0);
	}
}

static void run(int ready_fd)
{
	int ifd = watch_conf();

	if (ready_fd >= 0) {
		char ok = 1;

		if (write(ready_fd, &ok, 1) != 1) {
			/* the parent has gone; carry on regardless */
		}
		close(ready_fd);
	}
	for (;;) {
		struct pollfd p[2];
		int np = 1;

		handle_x();
		XFlush(dpy);
		p[0].fd = ConnectionNumber(dpy);
		p[0].events = POLLIN;
		if (ifd >= 0) {
			p[1].fd = ifd;
			p[1].events = POLLIN;
			np = 2;
		}
		/* While the desktop restarts, look in on it now and then; while
		 * a program waits to be brought in step, every few seconds. */
		if (poll(p, (nfds_t)np,
			 us_state != US_IDLE ? 100 : apps_pending ? 5000 : -1) <
			    0 &&
		    errno != EINTR)
			break;
		user_step();
		if (apps_pending) {
			struct timespec now;

			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec >= apps_next.tv_sec) {
				apps_step();
				apps_next = now;
				apps_next.tv_sec += 4;
			}
		}
		if (np == 2 && (p[1].revents & POLLIN)) {
			int theme, gtk;

			watch_read(ifd, &theme, &gtk);
			if (gtk)
				ini_load();
			if (theme)
				apply_change();
			if (gtk)
				gtk_change();
		}
	}
}

/* The login and lock screens' copy of the theme (the [likeos] section of
 * the greeter's settings), brought in step by the setuid helper: the lock
 * screen of a desktop the graphical login did not start (likeos-lock)
 * shows it, and on a machine whose graphical login never ran nothing else
 * would.  Harmless for any caller: it only copies /etc/likeos/theme.conf,
 * and changes nothing when the copy is in step. */
static void login_screen_sync(void)
{
	pid_t pid;

	if (access(THEME_SAVE, X_OK) != 0)
		return;
	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
		}
		execl(THEME_SAVE, "likeos-theme-save", "sync", (char *)NULL);
		_exit(127);
	}
	wait_ok(pid);
}

int main(int argc, char **argv)
{
	int prepare = 0, foreground = 0, programs = 0, terminal = 0;
	int xsettings = 0, cursor_theme = 0;
	int pipefd[2] = { -1, -1 };

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--prepare") == 0) {
			prepare = 1;
		} else if (strcmp(argv[i], "--foreground") == 0) {
			foreground = 1;
		} else if (strcmp(argv[i], "--programs") == 0) {
			programs = 1;
		} else if (strcmp(argv[i], "--terminal") == 0) {
			terminal = 1;
		} else if (strcmp(argv[i], "--xsettings") == 0) {
			xsettings = 1;
		} else if (strcmp(argv[i], "--cursor-theme") == 0) {
			cursor_theme = 1;
		} else {
			fprintf(stderr, "usage: " PROG
				" [--prepare | --programs | --terminal | "
				"--xsettings | --cursor-theme | "
				"--foreground]\n");
			return 2;
		}
	}
	paths();
	signal(SIGPIPE, SIG_IGN);
	load_theme();
	ini_load();
	if (prepare) {
		write_ctwmrc();
		write_xresources();
		login_screen_sync();
		return 0;
	}
	if (terminal) {
		term_run(1);
		return 0;
	}
	if (cursor_theme) {
		puts(cur.kind == THEME_CDE ? CDE_CURSOR_THEME :
					     CLASSIC_CURSOR_THEME);
		return 0;
	}
	if (xsettings) {
		struct xs_values v;

		xs_values(&v);
		printf("Net/ThemeName=%s\nNet/IconThemeName=%s\n"
		       "Gtk/FontName=%s\nGtk/MonospaceFontName=%s\n"
		       "Gtk/CursorThemeName=%s\nGtk/OverlayScrolling=%d\n",
		       v.theme, v.icons, v.font, v.mono, v.cursor, v.overlay);
		return 0;
	}
	if (programs) {
		apps_step();
		return apps_pending ? 3 : 0;
	}

	/* In the background once ready: the parent returns to xinitrc when
	 * the child has published the settings and written its files, so
	 * nothing started after it sees a session without them. */
	if (!foreground) {
		pid_t pid;
		char ok = 0;

		if (pipe(pipefd) != 0) {
			fprintf(stderr, PROG ": pipe: %s\n", strerror(errno));
			return 1;
		}
		pid = fork();
		if (pid < 0) {
			fprintf(stderr, PROG ": fork: %s\n", strerror(errno));
			return 1;
		}
		if (pid > 0) {
			close(pipefd[1]);
			if (read(pipefd[0], &ok, 1) != 1)
				ok = 0;
			return ok ? 0 : 1;
		}
		close(pipefd[0]);
		setsid();
	}

	/* The files first: ctwm and xterm find them whatever happens next. */
	write_ctwmrc();
	write_xresources();
	login_screen_sync();

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, PROG ": cannot open the display\n");
		return 1;
	}
	XSetIOErrorHandler(io_error);
	XSetErrorHandler(x_error);
	root = DefaultRootWindow(dpy);
	a_theme = XInternAtom(dpy, THEME_PROPERTY, False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_pid = XInternAtom(dpy, "_NET_WM_PID", False);
	if (xs_acquire() != 0)
		return 1;
	set_root_property();
	XFlush(dpy);
	/* At the start of a session the desktop has not started yet, so its
	 * file is simply written before it reads it. */
	user_apply();
	apps_step();
	run(pipefd[1]);
	return 0;
}
