// LikeOS -- Device Viewer: names from the hardware databases (dv-ids.h).
//
// The two ID lists share one layout: an unindented line starts a vendor
// ("8086  Intel Corporation"), one tab a device of it, two tabs a
// subsystem (pci.ids) or an interface (usb.ids); "C cc  name" starts the
// class section, whose tab levels are subclass and programming interface
// or protocol.  Other sections (usb.ids has several: HID usages, languages,
// ...) are skipped.  Every name lands in one hash table under a key that
// says what it names ("p:8086:7740", "uc:03:01:01").
//
// Copyright (C) 2026 The LikeOS Project

#include <stdio.h>
#include <string.h>

#include "dv-ids.h"

struct DvIds {
	GHashTable *names;	/* key -> name, both in `chunk' */
	GStringChunk *chunk;
};

static void put(DvIds *ids, const char *key, const char *name)
{
	if (g_hash_table_contains(ids->names, key))
		return;
	g_hash_table_insert(ids->names, g_string_chunk_insert(ids->chunk, key),
			    g_string_chunk_insert(ids->chunk, name));
}

/* `n' hex digits at the start of s, followed by white space; -1 if not. */
static long hexword(const char *s, int n)
{
	long v = 0;

	for (int i = 0; i < n; i++) {
		int c = (unsigned char)s[i];

		if (!g_ascii_isxdigit(c))
			return -1;
		v = v * 16 + g_ascii_xdigit_value(c);
	}
	if (s[n] != ' ' && s[n] != '\t')
		return -1;
	return v;
}

/* The name after the ID and its white space, trailing blanks cut. */
static char *name_after(char *s)
{
	char *e;

	while (*s == ' ' || *s == '\t')
		s++;
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
			 e[-1] == '\n'))
		*--e = '\0';
	return s;
}

/* p = "p" for pci.ids, "u" for usb.ids. */
static void load_idlist(DvIds *ids, const char *path, const char *p)
{
	FILE *f = fopen(path, "re");
	char line[1024], key[64];
	long vendor = -1, device = -1, cls = -1, sub = -1;
	enum { NONE, VENDORS, CLASSES } sect = VENDORS;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		int tabs = 0;
		long a, b;

		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
			continue;
		while (line[tabs] == '\t')
			tabs++;
		if (tabs == 0) {
			vendor = device = cls = sub = -1;
			a = hexword(line, 4);
			if (a >= 0 && line[4] == ' ' && line[5] == ' ' &&
			    !g_ascii_isupper(line[0])) {
				sect = VENDORS;
				vendor = a;
				g_snprintf(key, sizeof(key), "%s:%04lx", p, a);
				put(ids, key, name_after(line + 4));
			} else if (line[0] == 'C' && line[1] == ' ' &&
				   (a = hexword(line + 2, 2)) >= 0) {
				sect = CLASSES;
				cls = a;
				g_snprintf(key, sizeof(key), "%sc:%02lx", p, a);
				put(ids, key, name_after(line + 4));
			} else {
				sect = NONE;
			}
			continue;
		}
		if (sect == VENDORS && vendor >= 0) {
			if (tabs == 1 && (a = hexword(line + 1, 4)) >= 0) {
				device = a;
				g_snprintf(key, sizeof(key), "%s:%04lx:%04lx",
					   p, vendor, a);
				put(ids, key, name_after(line + 5));
			} else if (tabs == 2 && device >= 0 && p[0] == 'p' &&
				   (a = hexword(line + 2, 4)) >= 0 &&
				   (b = hexword(line + 7, 4)) >= 0) {
				g_snprintf(key, sizeof(key),
					   "%s:%04lx:%04lx:%04lx:%04lx", p,
					   vendor, device, a, b);
				put(ids, key, name_after(line + 11));
			}
		} else if (sect == CLASSES && cls >= 0) {
			if (tabs == 1 && (a = hexword(line + 1, 2)) >= 0) {
				sub = a;
				g_snprintf(key, sizeof(key), "%sc:%02lx:%02lx",
					   p, cls, a);
				put(ids, key, name_after(line + 3));
			} else if (tabs == 2 && sub >= 0 &&
				   (a = hexword(line + 2, 2)) >= 0) {
				g_snprintf(key, sizeof(key),
					   "%sc:%02lx:%02lx:%02lx", p, cls,
					   sub, a);
				put(ids, key, name_after(line + 4));
			}
		}
	}
	fclose(f);
}

/* "AAA<tab>Company" per line. */
static void load_pnp(DvIds *ids, const char *path)
{
	FILE *f = fopen(path, "re");
	char line[512], key[16];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (strlen(line) < 5 || line[3] != '\t' || line[0] == '#')
			continue;
		g_snprintf(key, sizeof(key), "n:%c%c%c",
			   g_ascii_toupper(line[0]), g_ascii_toupper(line[1]),
			   g_ascii_toupper(line[2]));
		put(ids, key, name_after(line + 4));
	}
	fclose(f);
}

DvIds *dv_ids_load(const char *dir)
{
	DvIds *ids = g_new0(DvIds, 1);
	char *path;

	ids->names = g_hash_table_new(g_str_hash, g_str_equal);
	ids->chunk = g_string_chunk_new(256 * 1024);
	if (!dir)
		return ids;
	path = g_build_filename(dir, "pci.ids", NULL);
	load_idlist(ids, path, "p");
	g_free(path);
	path = g_build_filename(dir, "usb.ids", NULL);
	load_idlist(ids, path, "u");
	g_free(path);
	path = g_build_filename(dir, "pnp.ids", NULL);
	load_pnp(ids, path);
	g_free(path);
	return ids;
}

void dv_ids_free(DvIds *ids)
{
	if (!ids)
		return;
	g_hash_table_destroy(ids->names);
	g_string_chunk_free(ids->chunk);
	g_free(ids);
}

guint dv_ids_count(const DvIds *ids)
{
	return ids ? g_hash_table_size(ids->names) : 0;
}

static const char *get(const DvIds *ids, const char *key)
{
	return ids ? g_hash_table_lookup(ids->names, key) : NULL;
}

const char *dv_ids_pci_vendor(const DvIds *ids, guint vendor)
{
	char key[16];

	g_snprintf(key, sizeof(key), "p:%04x", vendor & 0xffff);
	return get(ids, key);
}

const char *dv_ids_pci_device(const DvIds *ids, guint vendor, guint device)
{
	char key[24];

	g_snprintf(key, sizeof(key), "p:%04x:%04x", vendor & 0xffff,
		   device & 0xffff);
	return get(ids, key);
}

const char *dv_ids_pci_subsystem(const DvIds *ids, guint vendor, guint device,
				 guint subvendor, guint subdevice)
{
	char key[40];

	g_snprintf(key, sizeof(key), "p:%04x:%04x:%04x:%04x", vendor & 0xffff,
		   device & 0xffff, subvendor & 0xffff, subdevice & 0xffff);
	return get(ids, key);
}

static const char *class_name(const DvIds *ids, const char *p, guint cls,
			      guint sub, int last)
{
	char key[32];
	const char *n = NULL;

	if (last >= 0) {
		g_snprintf(key, sizeof(key), "%sc:%02x:%02x:%02x", p,
			   cls & 0xff, sub & 0xff, (guint)last & 0xff);
		n = get(ids, key);
	}
	if (!n) {
		g_snprintf(key, sizeof(key), "%sc:%02x:%02x", p, cls & 0xff,
			   sub & 0xff);
		n = get(ids, key);
	}
	if (!n) {
		g_snprintf(key, sizeof(key), "%sc:%02x", p, cls & 0xff);
		n = get(ids, key);
	}
	return n;
}

const char *dv_ids_pci_class(const DvIds *ids, guint cls, guint sub,
			     int prog_if)
{
	return class_name(ids, "p", cls, sub, prog_if);
}

const char *dv_ids_usb_vendor(const DvIds *ids, guint vendor)
{
	char key[16];

	g_snprintf(key, sizeof(key), "u:%04x", vendor & 0xffff);
	return get(ids, key);
}

const char *dv_ids_usb_product(const DvIds *ids, guint vendor, guint product)
{
	char key[24];

	g_snprintf(key, sizeof(key), "u:%04x:%04x", vendor & 0xffff,
		   product & 0xffff);
	return get(ids, key);
}

const char *dv_ids_usb_class(const DvIds *ids, guint cls, guint sub,
			     int protocol)
{
	return class_name(ids, "u", cls, sub, protocol);
}

const char *dv_ids_pnp(const DvIds *ids, const char *code)
{
	char key[8];

	if (!code || strlen(code) < 3)
		return NULL;
	g_snprintf(key, sizeof(key), "n:%c%c%c", g_ascii_toupper(code[0]),
		   g_ascii_toupper(code[1]), g_ascii_toupper(code[2]));
	return get(ids, key);
}
