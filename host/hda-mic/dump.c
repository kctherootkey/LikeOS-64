// The C library's side of the test: reads the codec register dumps, and
// stands in for the few kernel services the codec code needs.
//
// Copyright (C) 2026 The LikeOS Project

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "fake.h"

int shim_verbose;

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

int kprintf(const char *fmt, ...)
{
	va_list ap;
	int n = 0;

	if (!shim_verbose)
		return 0;
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

int kvsnprintf(char *b, size_t n, const char *fmt, va_list ap)
{
	return vsnprintf(b, n, fmt, ap);
}

int ksnprintf(char *b, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(b, n, fmt, ap);
	va_end(ap);
	return r;
}

void *kalloc(size_t n) { return malloc(n); }
void *kcalloc(size_t n, size_t s) { return calloc(n, s); }
void kfree(void *p) { free(p); }
void *kmemset(void *d, int c, size_t n) { return memset(d, c, n); }
void *mm_memset(void *d, int c, size_t n) { return memset(d, c, n); }
size_t kstrlen(const char *s) { return strlen(s); }
int kstrcmp(const char *a, const char *b) { return strcmp(a, b); }
int kstrncmp(const char *a, const char *b, size_t n)
{
	return strncmp(a, b, n);
}

static uint32_t bracket(const char *s)
{
	const char *p = strstr(s, "[0x");

	return p ? (uint32_t)strtoul(p + 1, 0, 16) : 0;
}

static uint32_t ampcaps(const char *s)
{
	unsigned o = 0, n = 0, st = 0, m = 0;
	const char *p = strstr(s, "ofs=");

	if (!p || sscanf(p, "ofs=%x, nsteps=%x, stepsize=%x, mute=%x", &o, &n,
			 &st, &m) != 4)
		return 0;
	return o | n << 8 | st << 16 | m << 31;
}

static int starts(const char *s, const char *w)
{
	return strncmp(s, w, strlen(w)) == 0;
}

int fk_load(const char *file, struct fk_codec *out, int max)
{
	enum { NOWHERE, ROOT, NODE } at = NOWHERE;
	FILE *f = fopen(file, "r");
	struct fk_codec *c = 0;
	struct fk_node *w = 0;
	char line[1024];
	int count = 0, conns = 0, audio = 0;
	uint32_t ssid = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		const char *s = line;
		unsigned a, b;

		line[strcspn(line, "\r\n")] = 0;
		if (strstr(line, " 0403: ") || strstr(line, "Audio device"))
			audio = !ssid;
		else if (audio && strstr(line, "Subsystem: ")) {
			const char *p = strrchr(line, ' ');

			if (p && sscanf(p, " %x:%x", &a, &b) == 2)
				ssid = b << 16 | a;
			p = strrchr(line, '[');
			if (p && sscanf(p, "[%x:%x]", &a, &b) == 2)
				ssid = b << 16 | a;
			audio = 0;
		}
		if (starts(s, "Codec: ")) {
			if (count >= max)
				break;
			c = &out[count++];
			memset(c, 0, sizeof(*c));
			snprintf(c->file, sizeof(c->file), "%s", file);
			snprintf(c->name, sizeof(c->name), "%.79s", s + 7);
			c->afg = 1;
			c->pci_ssid = ssid;
			w = 0;
			at = ROOT;
			continue;
		}
		if (!c)
			continue;
		if (sscanf(s, "Node 0x%x [", &a) == 1 && a < 256 &&
		    strstr(s, "wcaps ")) {
			w = &c->n[a];
			w->valid = 1;
			w->wcaps = (uint32_t)strtoul(strstr(s, "wcaps ") + 6, 0,
						     16);
			if (!c->first)
				c->first = (uint8_t)a;
			c->last = (uint8_t)a;
			conns = 0;
			at = NODE;
			continue;
		}
		if (at == ROOT || (at == NODE && s[0] != ' ')) {
			const char *p;

			if (starts(s, "Address: "))
				c->addr = atoi(s + 9);
			else if ((p = strstr(s, "Function Id: ")) &&
				 !starts(s, "MFG")) {
				c->afg = (uint8_t)strtoul(p + 13, 0, 16);
				c->unsol = !!strstr(s, "unsol 1");
				if (!strstr(s, "unsol"))
					c->unsol = 1;
			} else if (starts(s, "Vendor Id: "))
				c->vendor = (uint32_t)strtoul(s + 11, 0, 16);
			else if (starts(s, "Subsystem Id: "))
				c->subsys = (uint32_t)strtoul(s + 14, 0, 16);
			else if (starts(s, "Revision Id: "))
				c->rev = (uint32_t)strtoul(s + 13, 0, 16);
			else if (starts(s, "    rates "))
				c->pcm |= bracket(s);
			else if (starts(s, "    bits "))
				c->pcm |= bracket(s) << 16;
			else if (starts(s, "    formats "))
				c->fmts = bracket(s);
			else if (starts(s, "Default Amp-In caps: "))
				c->ampcaps[0] = ampcaps(s);
			else if (starts(s, "Default Amp-Out caps: "))
				c->ampcaps[1] = ampcaps(s);
			else if (sscanf(s, "GPIO: io=%u", &a) == 1)
				c->gpio = a | 1u << 30;
			else if (at == NODE && s[0] && s[0] != ' ')
				at = NOWHERE;
			continue;
		}
		if (at != NODE || !w)
			continue;
		if (conns && starts(s, "     0x")) {
			const char *p = s;

			while ((p = strstr(p, "0x")) && w->nconn < FK_CONNS) {
				char *e;

				w->conn[w->nconn++] =
					(uint8_t)strtoul(p, &e, 16);
				p = e;
			}
			continue;
		}
		conns = 0;
		if (starts(s, "  Connection: "))
			conns = 1;
		else if (starts(s, "  Amp-In caps: "))
			w->ampcaps[0] = ampcaps(s);
		else if (starts(s, "  Amp-Out caps: "))
			w->ampcaps[1] = ampcaps(s);
		else if (starts(s, "  Amp-In vals: ")) {
			for (const char *p = s; (p = strchr(p, '[')); p++)
				w->dump_nval++;
		} else if (starts(s, "    rates "))
			w->pcm |= bracket(s);
		else if (starts(s, "    bits "))
			w->pcm |= bracket(s) << 16;
		else if (starts(s, "    formats "))
			w->fmts = bracket(s);
		else if (starts(s, "  Pincap "))
			w->pincap = (uint32_t)strtoul(s + 9, 0, 16);
		else if (starts(s, "  Pin Default "))
			w->cfg = (uint32_t)strtoul(s + 14, 0, 16);
		else if (starts(s, "  Pin-ctls: "))
			w->dump_pinctl = (uint8_t)strtoul(s + 12, 0, 16);
	}
	fclose(f);
	return count;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static char **files;
static int nfiles;

static void collect(const char *path)
{
	struct stat st;
	struct dirent *e;
	DIR *d;

	if (stat(path, &st))
		return;
	if (!S_ISDIR(st.st_mode)) {
		files = realloc(files, (size_t)(nfiles + 1) * sizeof(*files));
		files[nfiles++] = strdup(path);
		return;
	}
	d = opendir(path);
	while (d && (e = readdir(d))) {
		char sub[4096];

		if (e->d_name[0] == '.')
			continue;
		snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
		collect(sub);
	}
	if (d)
		closedir(d);
}

static int split_test(const struct fk_codec *c, struct fk_codec *g, int show)
{
	static const uint32_t none = 0x411111f0;

	for (int i = 0; i < 2; i++) {
		g[i] = *c;
		g[i].addr = i;
		g[i].subsys = 0x10280c1c; /* Dell */
		g[i].pci_ssid = 0x0c1c1028;
		for (int n = 1; n < 256; n++) {
			g[i].n[n].present = 0;
			if (g[i].n[n].cfg)
				g[i].n[n].cfg = none;
		}
	}
	g[0].n[0x14].cfg = 0x90170110; /* speakers */
	g[1].n[0x21].cfg = 0x02211020; /* headphones */
	if (show)
		say("speakers and headset on two codecs\n");
	return hda_split_test(g, show);
}

int main(int argc, char **argv)
{
	static struct fk_codec c[8], g[8], before;
	int show = 0, codecs = 0, groups = 0, pairs = 0, checks, failed,
	    part = -1, split = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v"))
			shim_verbose = show = 1;
		else if (!strcmp(argv[i], "-l"))
			show = 1;
		else if (!strcmp(argv[i], "-p") && i + 1 < argc)
			part = atoi(argv[++i]);
		else
			collect(argv[i]);
	}
	qsort(files, (size_t)nfiles, sizeof(*files), by_name);
	for (int i = 0; i < nfiles; i++) {
		int n = part < 0 || i % 4 == part ? fk_load(files[i], c, 8) : 0;

		/* the card as it is, then each codec beside the one before
		 * it, which no board has, but every kind meets another */
		if (n > 1) {
			memcpy(g, c, sizeof(g));
			if (show)
				say("%s: %d codecs\n", files[i], n);
			groups += hda_group_test(g, n, show);
		}
		for (int k = 0; k < n; k++) {
			/* (0x10438516: its jack's microphone needs a plug in
			 * the headphone jack) */
			if (before.vendor && before.subsys != 0x10438516 &&
			    c[k].subsys != 0x10438516) {
				g[0] = c[k];
				g[1] = before;
				g[0].addr = 0;
				g[1].addr = 1;
				g[1].pci_ssid = g[0].pci_ssid;
				if (show)
					say("%s + %s\n", c[k].name,
					    before.name);
				pairs += hda_group_test(g, 2, show);
			}
			g[0] = c[k];
			if (hda_mic_test(&c[k], show)) {
				codecs++;
				before = g[0];
			}
		}
		/* a notebook with the speakers on one codec and the headset
		 * jack on the other, made from one that has both */
		for (int k = 0; k < n; k++)
			if (c[k].vendor == 0x10ec0236 && !split)
				split = split_test(&c[k], g, show);
		free(files[i]);
	}
	free(files);
	hda_mic_totals(&checks, &failed);
	printf("%d codecs with inputs, %d cards with several, %d pairs, "
	       "%d checks, %d failed\n", codecs, groups, pairs, checks, failed);
	return failed || !codecs;
}
