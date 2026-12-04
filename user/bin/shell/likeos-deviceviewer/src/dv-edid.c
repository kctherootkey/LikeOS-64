// LikeOS -- Device Viewer: what a screen says about itself (dv-edid.h).
//
// The base block of the VESA EDID structure: the header, the manufacturer
// (three letters of five bits each, big-endian), the product code, the
// week and year, the size in centimetres, and four 18-byte descriptors, of
// which tag 0xFC holds the screen's name and 0xFF its serial number.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "dv-edid.h"

/* A descriptor's text: up to 13 bytes, ended by a line feed, padded with
 * blanks. */
static void descriptor_text(const guchar *p, char out[14])
{
	int n = 0;

	for (int i = 0; i < 13 && p[i] != '\n' && p[i]; i++)
		out[n++] = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '?';
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = '\0';
}

gboolean dv_edid_parse(const guchar *d, gsize len, DvEdid *out)
{
	static const guchar header[8] = { 0x00, 0xff, 0xff, 0xff,
					  0xff, 0xff, 0xff, 0x00 };
	guint m;
	guchar sum = 0;

	memset(out, 0, sizeof(*out));
	if (!d || len < 128 || memcmp(d, header, sizeof(header)))
		return FALSE;
	for (int i = 0; i < 128; i++)
		sum += d[i];
	if (sum)
		return FALSE;
	m = (guint)d[8] << 8 | d[9];
	for (int i = 0; i < 3; i++) {
		guint c = (m >> (10 - 5 * i)) & 0x1f;

		if (c < 1 || c > 26)
			return FALSE;
		out->maker[i] = (char)('A' + c - 1);
	}
	out->product = (guint)d[10] | (guint)d[11] << 8;
	out->year = d[17] ? 1990 + d[17] : 0;
	out->width_cm = d[21];
	out->height_cm = d[22];
	for (int k = 0; k < 4; k++) {
		const guchar *p = d + 54 + 18 * k;

		if (p[0] || p[1] || p[2])
			continue; /* a timing, not a descriptor */
		if (p[3] == 0xfc)
			descriptor_text(p + 5, out->name);
		else if (p[3] == 0xff)
			descriptor_text(p + 5, out->serial);
	}
	return TRUE;
}
