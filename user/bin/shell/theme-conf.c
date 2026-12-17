/* LikeOS -- the desktop theme setting and the CDE theme's data.
 *
 * See theme-conf.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "theme-conf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const slot_names[TS_COUNT] = {
	"active", "inactive", "ws1",	"ws2",	"ws3",
	"ws4",	  "panel",    "window", "text", "select",
};

const char *theme_slot_name(enum theme_slot s)
{
	return (unsigned)s < TS_COUNT ? slot_names[s] : "";
}

int theme_id_ok(const char *s)
{
	size_t n = 0;

	if (!s)
		return 0;
	for (; *s; s++, n++) {
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
		      (*s >= '0' && *s <= '9') || *s == '_' || *s == '-'))
			return 0;
	}
	return n > 0 && n < THEME_ID_MAX;
}

/* Trim blanks (and a trailing comment) off a value in place. */
static char *trim(char *v)
{
	char *e;

	v[strcspn(v, "#\r\n")] = '\0';
	while (*v == ' ' || *v == '\t')
		v++;
	e = v + strlen(v);
	while (e > v && (e[-1] == ' ' || e[-1] == '\t'))
		*--e = '\0';
	return v;
}

/* Trim blanks and the line end off a value in place: for the palette
 * files, whose colours start with '#'. */
static char *trim_blanks(char *v)
{
	char *e;

	v[strcspn(v, "\r\n")] = '\0';
	while (*v == ' ' || *v == '\t')
		v++;
	e = v + strlen(v);
	while (e > v && (e[-1] == ' ' || e[-1] == '\t'))
		*--e = '\0';
	return v;
}

void theme_conf_read(const char *path, struct theme_conf *out)
{
	char line[256];
	FILE *f;

	memset(out, 0, sizeof(*out));
	out->kind = THEME_CLASSIC;
	f = fopen(path ? path : THEME_CONF_PATH, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *eq = strchr(line, '='), *k = line, *v;

		if (line[0] == '#' || !eq)
			continue;
		*eq = '\0';
		v = trim(eq + 1);
		k = trim(k);
		if (strcmp(k, "theme") == 0)
			out->kind = strcmp(v, "cde") == 0 ? THEME_CDE :
							    THEME_CLASSIC;
		else if (strcmp(k, "palette") == 0 && theme_id_ok(v))
			snprintf(out->palette, sizeof(out->palette), "%s", v);
		else if (strcmp(k, "backdrop") == 0 && theme_id_ok(v))
			snprintf(out->backdrop, sizeof(out->backdrop), "%s", v);
	}
	fclose(f);
}

static int file_exists(const char *path)
{
	return access(path, R_OK) == 0;
}

static int palette_exists(const char *id)
{
	char path[512];

	if (!theme_id_ok(id))
		return 0;
	snprintf(path, sizeof(path), THEME_CDE_DIR "/palettes/%s.conf", id);
	return file_exists(path);
}

enum theme_kind theme_conf_resolve(struct theme_conf *tc)
{
	char path[512];

	if (tc->kind != THEME_CDE)
		return tc->kind = THEME_CLASSIC;
	if (!tc->palette[0])
		theme_list_first("palettes", tc->palette, sizeof(tc->palette));
	if (!tc->backdrop[0])
		theme_list_first("backdrops", tc->backdrop,
				 sizeof(tc->backdrop));
	if (!palette_exists(tc->palette) || !theme_id_ok(tc->backdrop) ||
	    theme_backdrop_path(tc->backdrop, tc->palette, path,
				sizeof(path)) != 0)
		tc->kind = THEME_CLASSIC;
	return tc->kind;
}

enum theme_kind theme_conf_load(struct theme_conf *out)
{
	theme_conf_read(NULL, out);
	return theme_conf_resolve(out);
}

void theme_conf_to_property(const struct theme_conf *tc, char *buf,
			    size_t cap)
{
	if (tc->kind == THEME_CDE)
		snprintf(buf, cap, "cde:%s:%s", tc->palette, tc->backdrop);
	else
		snprintf(buf, cap, "classic");
}

void theme_conf_from_property(const char *value, struct theme_conf *out)
{
	char tmp[2 * THEME_ID_MAX + 8];
	char *p, *b;

	memset(out, 0, sizeof(*out));
	out->kind = THEME_CLASSIC;
	if (!value || strncmp(value, "cde:", 4) != 0 ||
	    strlen(value) >= sizeof(tmp))
		return;
	snprintf(tmp, sizeof(tmp), "%s", value + 4);
	p = tmp;
	b = strchr(p, ':');
	if (!b)
		return;
	*b++ = '\0';
	if (!theme_id_ok(p) || !theme_id_ok(b))
		return;
	/* theme_id_ok() said both fit. */
	out->kind = THEME_CDE;
	memcpy(out->palette, p, strlen(p) + 1);
	memcpy(out->backdrop, b, strlen(b) + 1);
}

int theme_conf_same(const struct theme_conf *a, const struct theme_conf *b)
{
	if (a->kind != b->kind)
		return 0;
	if (a->kind != THEME_CDE)
		return 1;
	return strcmp(a->palette, b->palette) == 0 &&
	       strcmp(a->backdrop, b->backdrop) == 0;
}

/* --- the CDE data ------------------------------------------------------------ */

int theme_list_read(const char *list, char ids[][THEME_ID_MAX], int max)
{
	char path[512], line[256];
	FILE *f;
	int n = 0;

	snprintf(path, sizeof(path), THEME_CDE_DIR "/%s.list", list);
	f = fopen(path, "r");
	if (!f)
		return 0;
	while (n < max && fgets(line, sizeof(line), f)) {
		char *v = trim(line);

		if (!theme_id_ok(v))
			continue;
		snprintf(ids[n], THEME_ID_MAX, "%s", v);
		n++;
	}
	fclose(f);
	return n;
}

int theme_list_first(const char *list, char *out, size_t cap)
{
	char id[1][THEME_ID_MAX];

	if (cap)
		out[0] = '\0';
	if (theme_list_read(list, id, 1) != 1 || cap == 0)
		return 0;
	snprintf(out, cap, "%s", id[0]);
	return 1;
}

static int parse_rgb(const char *v, unsigned int *out)
{
	unsigned int x = 0;

	if (v[0] != '#' || strlen(v) != 7)
		return -1;
	for (int i = 1; i < 7; i++) {
		char c = v[i];
		unsigned int d;

		if (c >= '0' && c <= '9')
			d = (unsigned)(c - '0');
		else if (c >= 'a' && c <= 'f')
			d = (unsigned)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			d = (unsigned)(c - 'A' + 10);
		else
			return -1;
		x = x << 4 | d;
	}
	*out = x;
	return 0;
}

int theme_palette_load(const char *id, struct theme_palette *out)
{
	char path[512], line[256];
	unsigned int seen[TS_COUNT] = { 0 };
	FILE *f;

	memset(out, 0, sizeof(*out));
	if (!theme_id_ok(id))
		return -1;
	snprintf(path, sizeof(path), THEME_CDE_DIR "/palettes/%s.conf", id);
	f = fopen(path, "r");
	if (!f)
		return -1;
	snprintf(out->id, sizeof(out->id), "%s", id);
	snprintf(out->name, sizeof(out->name), "%s", id);
	while (fgets(line, sizeof(line), f)) {
		char *k = line, *v, *sep, *us;
		unsigned int rgb;

		if (line[0] == '#')
			continue;
		/* key=value, or key and value apart by blanks */
		sep = strpbrk(line, "= \t");
		if (!sep)
			continue;
		*sep = '\0';
		v = trim_blanks(sep + 1);
		if (*v == '=')
			v = trim_blanks(v + 1);
		if (strcmp(k, "name") == 0) {
			if (*v)
				snprintf(out->name, sizeof(out->name), "%s",
					 v);
			continue;
		}
		us = strrchr(k, '_');
		if (!us || parse_rgb(v, &rgb) != 0)
			continue;
		*us++ = '\0';
		for (int s = 0; s < TS_COUNT; s++) {
			if (strcmp(k, slot_names[s]) != 0)
				continue;
			if (strcmp(us, "bg") == 0)
				out->slot[s].bg = rgb, seen[s] |= 1;
			else if (strcmp(us, "fg") == 0)
				out->slot[s].fg = rgb, seen[s] |= 2;
			else if (strcmp(us, "ts") == 0)
				out->slot[s].ts = rgb, seen[s] |= 4;
			else if (strcmp(us, "bs") == 0)
				out->slot[s].bs = rgb, seen[s] |= 8;
		}
	}
	fclose(f);
	for (int s = 0; s < TS_COUNT; s++)
		if (seen[s] != 15)
			return -1;
	return 0;
}

void theme_palette_fallback(struct theme_palette *out)
{
	static const struct theme_colors def[TS_COUNT] = {
		[TS_ACTIVE] = { 0xd9a07a, 0x000000, 0xf2cdb3, 0x8a5c3e },
		[TS_INACTIVE] = { 0xaeb2c3, 0x000000, 0xdfe1e8, 0x666b7d },
		[TS_WS1] = { 0x8c9ab4, 0x000000, 0xc6cdda, 0x4d5869 },
		[TS_WS2] = { 0xc4b1a8, 0x000000, 0xe5dad4, 0x7b6a62 },
		[TS_WS3] = { 0x4f94a8, 0xffffff, 0x9cc4d0, 0x2a5562 },
		[TS_WS4] = { 0xb98c94, 0x000000, 0xdcc3c8, 0x6e4c52 },
		[TS_PANEL] = { 0xaeb2c3, 0x000000, 0xdfe1e8, 0x666b7d },
		[TS_WINDOW] = { 0xaeb2c3, 0x000000, 0xdfe1e8, 0x666b7d },
		[TS_TEXT] = { 0xc8cbd6, 0x000000, 0xeceef2, 0x777b8b },
		[TS_SELECT] = { 0x8a90a8, 0xffffff, 0xc1c5d2, 0x4c5163 },
	};

	memset(out, 0, sizeof(*out));
	snprintf(out->id, sizeof(out->id), "fallback");
	snprintf(out->name, sizeof(out->name), "Fallback");
	memcpy(out->slot, def, sizeof(def));
}

int theme_backdrop_path(const char *backdrop, const char *palette, char *buf,
			size_t cap)
{
	if (!theme_id_ok(backdrop))
		return -1;
	if (theme_id_ok(palette)) {
		snprintf(buf, cap, THEME_CDE_DIR "/backdrops/%s-%s.png",
			 backdrop, palette);
		if (file_exists(buf))
			return 0;
	}
	snprintf(buf, cap, THEME_CDE_DIR "/backdrops/%s.png", backdrop);
	return file_exists(buf) ? 0 : -1;
}

int theme_backdrop_is_tile(const char *png_path)
{
	static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G',
					      '\r', '\n', 0x1a, '\n' };
	unsigned char h[24];
	FILE *f = fopen(png_path, "rb");
	size_t n;
	unsigned int w;

	if (!f)
		return 1;
	n = fread(h, 1, sizeof(h), f);
	fclose(f);
	/* The signature, then the IHDR chunk: length, "IHDR", width. */
	if (n != sizeof(h) || memcmp(h, sig, 8) != 0 ||
	    memcmp(h + 12, "IHDR", 4) != 0)
		return 1;
	w = (unsigned)h[16] << 24 | (unsigned)h[17] << 16 |
	    (unsigned)h[18] << 8 | h[19];
	return w < 640;
}
