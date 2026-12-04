// LikeOS -- Device Viewer: the device list of a tree, as text.
//
//   DV_SYSROOT=<dir> dv-dump [-v]
//
// Copyright (C) 2026 The LikeOS Project

#include <stdio.h>
#include <string.h>

#include "../src/dv-model.h"

int main(int argc, char **argv)
{
	DvScanInput in = { 0 };
	DvScan *s;
	char *text;

	in.sysroot = dv_default_sysroot();
	in.cpu_brand = !*in.sysroot;
	in.audio = dv_audio_probe_default();
	s = dv_scan_run(&in);
	text = dv_scan_dump(s, argc > 1 && !strcmp(argv[1], "-v"));
	fputs(text, stdout);
	g_free(text);
	dv_scan_unref(s);
	return 0;
}
