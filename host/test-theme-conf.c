/* Host test of user/bin/shell/theme-conf.c, run by host/test-theme-conf.sh
 * with THEME_CONF_PATH and THEME_CDE_DIR pointed at a test directory that
 * holds a copy of the CDE theme's data (res/xorg/themes/cde).
 *
 *   test-theme-conf CONF   CONF is the theme.conf the build reads
 *
 * One line per check, "PASS ..." or "FAIL ..."; exit status 0 when every
 * check passed.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "theme-conf.h"

static int failures;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f) {
		perror(path);
		exit(2);
	}
	fputs(text, f);
	fclose(f);
}

int main(int argc, char **argv)
{
	struct theme_conf tc, tc2;
	struct theme_palette pal;
	char ids[64][THEME_ID_MAX], first[THEME_ID_MAX], buf[256];
	char what[256], path[512];
	int n;

	if (argc != 2) {
		fprintf(stderr, "usage: test-theme-conf CONF\n");
		return 2;
	}

	/* ids */
	check(theme_id_ok("harbor") && theme_id_ok("a_b-9"), "ids: good ones");
	check(!theme_id_ok("") && !theme_id_ok("../x") && !theme_id_ok("a b") &&
	      !theme_id_ok("a:b") &&
	      !theme_id_ok("0123456789012345678901234567890123456789012345678"),
	      "ids: empty, path, blank, colon, too long refused");

	/* the lists and palettes of the real data */
	n = theme_list_read("palettes", ids, 64);
	check(n >= 8, "palettes.list: at least 8 palettes");
	for (int i = 0; i < n; i++) {
		snprintf(what, sizeof(what), "palette %.47s loads with a name",
			 ids[i]);
		check(theme_palette_load(ids[i], &pal) == 0 && pal.name[0],
		      what);
	}
	check(theme_list_first("palettes", first, sizeof(first)) &&
	      strcmp(first, ids[0]) == 0, "palettes: the first is the default");
	n = theme_list_read("backdrops", ids, 64);
	check(n >= 6, "backdrops.list: at least 6 backdrops");
	for (int i = 0; i < n; i++) {
		snprintf(what, sizeof(what),
			 "backdrop %.47s has a picture for %.47s", ids[i], first);
		check(theme_backdrop_path(ids[i], first, path, sizeof(path)) ==
			      0, what);
	}
	check(theme_palette_load("nosuch", &pal) != 0,
	      "an unknown palette does not load");
	theme_palette_fallback(&pal);
	check(pal.slot[TS_PANEL].bg != pal.slot[TS_PANEL].fg,
	      "the fallback palette has readable panel text");

	/* theme.conf */
	write_file(argv[1], "# a comment\ntheme=cde\n");
	check(theme_conf_load(&tc) == THEME_CDE && tc.palette[0] &&
	      tc.backdrop[0], "cde without ids: the defaults");
	write_file(argv[1], "theme = cde\npalette = nosuch\nbackdrop = sky\n");
	check(theme_conf_load(&tc) == THEME_CLASSIC,
	      "cde with an unknown palette: Classic");
	write_file(argv[1], "theme=neon\n");
	check(theme_conf_load(&tc) == THEME_CLASSIC, "unknown theme: Classic");
	unlink(argv[1]);
	check(theme_conf_load(&tc) == THEME_CLASSIC, "no file: Classic");

	/* the root window property */
	write_file(argv[1], "theme=cde\n");
	theme_conf_load(&tc);
	theme_conf_to_property(&tc, buf, sizeof(buf));
	theme_conf_from_property(buf, &tc2);
	check(strncmp(buf, "cde:", 4) == 0 && theme_conf_same(&tc, &tc2),
	      "property round trip (cde)");
	tc.kind = THEME_CLASSIC;
	theme_conf_to_property(&tc, buf, sizeof(buf));
	theme_conf_from_property(buf, &tc2);
	check(strcmp(buf, "classic") == 0 && tc2.kind == THEME_CLASSIC,
	      "property round trip (classic)");
	theme_conf_from_property("cde:a/b:sky", &tc2);
	check(tc2.kind == THEME_CLASSIC, "property with a bad id: Classic");
	theme_conf_from_property("cde:harbor", &tc2);
	check(tc2.kind == THEME_CLASSIC, "property without a backdrop: Classic");

	printf("%d failed\n", failures);
	return failures ? 1 : 0;
}
