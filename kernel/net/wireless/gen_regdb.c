/* LikeOS wireless core -- build-time generator of the regulatory table.
 *
 * A host program (built and run by the kernel build): reads the
 * wireless-regdb source db.txt and writes a C file with the table that
 * kernel/net/wireless/regdb.h declares.
 *
 *   gen_regdb <db.txt> <version> <output.c>
 *
 * Grammar (the database's own): comments start with '#';
 *   wmmrule NAME:
 *       vo_c: cw_min=N, cw_max=N, aifsn=N, cot=N     (vi_c, be_c, bk_c,
 *       vo_ap: ...                                    vo_ap .. bk_ap)
 *   country XX: [DFS-FCC|DFS-ETSI|DFS-JP]
 *       (START - END @ BW), (POWER)[, FLAG ...][, wmmrule=NAME]
 * with frequencies in MHz (fractions allowed), POWER in dBm or "N mW"
 * (converted to dBm as 10*log10(mW)), the EIRP stored in mBm truncated as
 * the binary database does.  Only the flags the binary database carries
 * are kept; rules marked NO-INDOOR are dropped like there.  Any syntax
 * error, unknown flag, unknown WMM rule, inverted range, bandwidth wider
 * than its range or duplicated country stops the build.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The enum nl80211_reg_rule_flags / nl80211_dfs_regions values (the
 * interface's, fixed) -- the generated file uses the names. */
#define RRF_NO_OFDM (1u << 0)
#define RRF_NO_OUTDOOR (1u << 3)
#define RRF_DFS (1u << 4)
#define RRF_NO_IR (1u << 7)
#define RRF_AUTO_BW (1u << 11)

#define MAX_WMM 32
#define MAX_RULES 4096
#define MAX_COUNTRIES 512

struct wmm_ac {
	int cw_min, cw_max, aifsn, cot;
};

struct wmm {
	char name[32];
	struct wmm_ac ac[8]; /* vo_c vi_c be_c bk_c vo_ap vi_ap be_ap bk_ap */
	unsigned int seen;
};

struct rule {
	long start_khz, end_khz, bw_khz;
	long eirp_mbm;
	unsigned int flags;
	int wmm;
};

struct country {
	char alpha2[3];
	int dfs;
	int first, n;
};

static struct wmm wmms[MAX_WMM];
static int n_wmm;
static struct rule rules[MAX_RULES];
static int n_rules;
static struct country countries[MAX_COUNTRIES];
static int n_countries;
static const char *src_name;
static int lineno;

static void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "gen_regdb: %s:%d: ", src_name, lineno);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static char *trim(char *s)
{
	char *e;

	while (isspace((unsigned char)*s))
		s++;
	e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = 0;
	return s;
}

static long mhz_to_khz(const char *s)
{
	char *end;
	double v;

	errno = 0;
	v = strtod(s, &end);
	if (errno || end == s || *trim(end) || v <= 0 || v > 1000000)
		die("bad frequency '%s'", s);
	return (long)llround(v * 1000.0);
}

static int find_wmm(const char *name)
{
	for (int i = 0; i < n_wmm; i++)
		if (!strcmp(wmms[i].name, name))
			return i;
	return -1;
}

static int pow2m1(int v)
{
	return v >= 1 && v < 32768 && ((v + 1) & v) == 0;
}

static void parse_wmm_line(struct wmm *w, char *line)
{
	static const char *const acs[8] = { "vo_c", "vi_c", "be_c", "bk_c",
					    "vo_ap", "vi_ap", "be_ap", "bk_ap" };
	char *colon = strchr(line, ':');
	struct wmm_ac ac = { -1, -1, -1, -1 };
	char *tok, *save;
	int idx = -1;

	if (!colon)
		die("wmm line without ':'");
	*colon = 0;
	for (int i = 0; i < 8; i++)
		if (!strcmp(trim(line), acs[i]))
			idx = i;
	if (idx < 0)
		die("unknown access category '%s'", trim(line));
	for (tok = strtok_r(colon + 1, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		char *eq = strchr(tok, '=');
		long v;
		char *end;

		if (!eq)
			die("wmm value without '='");
		*eq = 0;
		errno = 0;
		v = strtol(trim(eq + 1), &end, 10);
		if (errno || *trim(end) || v < 0 || v > 65535)
			die("bad wmm value");
		tok = trim(tok);
		if (!strcmp(tok, "cw_min"))
			ac.cw_min = (int)v;
		else if (!strcmp(tok, "cw_max"))
			ac.cw_max = (int)v;
		else if (!strcmp(tok, "aifsn"))
			ac.aifsn = (int)v;
		else if (!strcmp(tok, "cot"))
			ac.cot = (int)v;
		else
			die("unknown wmm field '%s'", tok);
	}
	if (!pow2m1(ac.cw_min) || !pow2m1(ac.cw_max) || ac.cw_min > ac.cw_max ||
	    ac.aifsn < 1 || ac.aifsn > 255 || ac.cot < 0 || ac.cot > 65)
		die("invalid wmm parameters");
	w->ac[idx] = ac;
	w->seen |= 1u << idx;
}

static void parse_rule(struct country *c, char *line)
{
	char *p = line, *close, *band, *at, *dash, *power;
	struct rule r = { 0, 0, 0, 0, 0, -1 };
	int no_indoor = 0;
	double dbm;

	if (*p != '(')
		die("rule must start with '('");
	close = strchr(p, ')');
	if (!close)
		die("unterminated band");
	*close = 0;
	band = p + 1;
	at = strchr(band, '@');
	if (!at)
		die("band without '@'");
	*at = 0;
	dash = strchr(band, '-');
	if (!dash)
		die("band without '-'");
	*dash = 0;
	r.start_khz = mhz_to_khz(trim(band));
	r.end_khz = mhz_to_khz(trim(dash + 1));
	r.bw_khz = mhz_to_khz(trim(at + 1));
	if (r.end_khz <= r.start_khz)
		die("inverted range");
	if (r.bw_khz > r.end_khz - r.start_khz)
		die("bandwidth wider than the range");

	p = trim(close + 1);
	if (*p != ',')
		die("missing power");
	p = trim(p + 1);
	if (*p != '(')
		die("power must be in '()'");
	close = strchr(p, ')');
	if (!close)
		die("unterminated power");
	*close = 0;
	power = p + 1;
	/* "(gain, eirp)": the EIRP is the last item */
	if (strrchr(power, ','))
		power = strrchr(power, ',') + 1;
	power = trim(power);
	if (!strcmp(power, "N/A")) {
		dbm = 0;
	} else {
		char *end;
		size_t len = strlen(power);
		int mw = 0;

		if (len > 2 && !strcmp(power + len - 2, "mW")) {
			power[len - 2] = 0;
			mw = 1;
		}
		errno = 0;
		dbm = strtod(trim(power), &end);
		if (errno || end == power || *trim(end))
			die("bad power '%s'", power);
		if (mw) {
			if (dbm <= 0)
				die("bad power in mW");
			dbm = 10.0 * log10(dbm);
		}
	}
	if (dbm < -100 || dbm > 100)
		die("power out of range");
	r.eirp_mbm = (long)(dbm * 100.0); /* truncated, as the binary db */

	p = close + 1;
	for (char *save = NULL, *tok = strtok_r(p, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		tok = trim(tok);
		if (!*tok)
			continue;
		if (!strncmp(tok, "wmmrule=", 8)) {
			r.wmm = find_wmm(tok + 8);
			if (r.wmm < 0)
				die("unknown wmm rule '%s'", tok + 8);
		} else if (!strcmp(tok, "NO-OFDM")) {
			r.flags |= RRF_NO_OFDM;
		} else if (!strcmp(tok, "NO-OUTDOOR")) {
			r.flags |= RRF_NO_OUTDOOR;
		} else if (!strcmp(tok, "DFS")) {
			r.flags |= RRF_DFS;
		} else if (!strcmp(tok, "NO-IR") || !strcmp(tok, "PASSIVE-SCAN") ||
			   !strcmp(tok, "NO-IBSS")) {
			r.flags |= RRF_NO_IR;
		} else if (!strcmp(tok, "AUTO-BW")) {
			r.flags |= RRF_AUTO_BW;
		} else if (!strcmp(tok, "NO-INDOOR")) {
			no_indoor = 1;
		} else if (!strcmp(tok, "NO-CCK") || !strcmp(tok, "PTP-ONLY") ||
			   !strcmp(tok, "PTMP-ONLY") || !strcmp(tok, "NO-HT40")) {
			/* not carried by the binary database either */
		} else {
			die("unknown flag '%s'", tok);
		}
	}
	if (no_indoor)
		return;
	if (n_rules >= MAX_RULES)
		die("too many rules");
	rules[n_rules++] = r;
	c->n++;
}

static int cmp_country(const void *a, const void *b)
{
	return strcmp(((const struct country *)a)->alpha2,
		      ((const struct country *)b)->alpha2);
}

static const char *dfs_name(int d)
{
	switch (d) {
	case 1:
		return "NL80211_DFS_FCC";
	case 2:
		return "NL80211_DFS_ETSI";
	case 3:
		return "NL80211_DFS_JP";
	default:
		return "NL80211_DFS_UNSET";
	}
}

static void put_flags(FILE *o, unsigned int f)
{
	static const struct {
		unsigned int bit;
		const char *name;
	} names[] = {
		{ RRF_NO_OFDM, "NL80211_RRF_NO_OFDM" },
		{ RRF_NO_OUTDOOR, "NL80211_RRF_NO_OUTDOOR" },
		{ RRF_DFS, "NL80211_RRF_DFS" },
		{ RRF_NO_IR, "NL80211_RRF_NO_IR" },
		{ RRF_AUTO_BW, "NL80211_RRF_AUTO_BW" },
	};
	int any = 0;

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (f & names[i].bit) {
			fprintf(o, "%s%s", any ? " | " : "", names[i].name);
			any = 1;
		}
	}
	if (!any)
		fputc('0', o);
}

int main(int argc, char **argv)
{
	char buf[1024];
	struct wmm *cur_wmm = NULL;
	struct country *cur = NULL;
	FILE *in, *o;

	if (argc != 4) {
		fprintf(stderr, "usage: gen_regdb <db.txt> <version> <out.c>\n");
		return 2;
	}
	src_name = argv[1];
	in = fopen(argv[1], "r");
	if (!in) {
		perror(argv[1]);
		return 1;
	}
	while (fgets(buf, sizeof(buf), in)) {
		char *line, *hash;

		lineno++;
		if (!strchr(buf, '\n') && !feof(in))
			die("line too long");
		hash = strchr(buf, '#');
		if (hash)
			*hash = 0;
		line = trim(buf);
		if (!*line)
			continue;
		if (!strncmp(line, "wmmrule ", 8)) {
			char *name = trim(line + 8);
			size_t l = strlen(name);

			if (!l || name[l - 1] != ':')
				die("wmmrule needs 'NAME:'");
			name[l - 1] = 0;
			name = trim(name);
			if (find_wmm(name) >= 0 || n_wmm >= MAX_WMM ||
			    strlen(name) >= sizeof(wmms[0].name))
				die("bad or duplicate wmm rule '%s'", name);
			cur_wmm = &wmms[n_wmm++];
			strcpy(cur_wmm->name, name);
			cur = NULL;
		} else if (!strncmp(line, "country ", 8)) {
			char *a = trim(line + 8), *colon = strchr(a, ':');
			char *dfs;

			if (!colon)
				die("country needs ':'");
			*colon = 0;
			a = trim(a);
			if (strlen(a) != 2 ||
			    !((isupper((unsigned char)a[0]) &&
			       isupper((unsigned char)a[1])) ||
			      !strcmp(a, "00")))
				die("bad alpha2 '%s'", a);
			for (int i = 0; i < n_countries; i++)
				if (!strcmp(countries[i].alpha2, a))
					die("duplicate country %s", a);
			if (n_countries >= MAX_COUNTRIES)
				die("too many countries");
			cur = &countries[n_countries++];
			memcpy(cur->alpha2, a, 3);
			cur->first = n_rules;
			cur->n = 0;
			dfs = trim(colon + 1);
			if (!*dfs)
				cur->dfs = 0;
			else if (!strcmp(dfs, "DFS-FCC"))
				cur->dfs = 1;
			else if (!strcmp(dfs, "DFS-ETSI"))
				cur->dfs = 2;
			else if (!strcmp(dfs, "DFS-JP"))
				cur->dfs = 3;
			else
				die("unknown DFS region '%s'", dfs);
			cur_wmm = NULL;
		} else if (*line == '(') {
			if (!cur)
				die("rule outside a country");
			parse_rule(cur, line);
		} else if (cur_wmm && strchr(line, '=')) {
			parse_wmm_line(cur_wmm, line);
		} else {
			die("unexpected '%s'", line);
		}
	}
	fclose(in);
	for (int i = 0; i < n_wmm; i++)
		if (wmms[i].seen != 0xff)
			die("wmm rule %s incomplete", wmms[i].name);
	if (!n_countries)
		die("no countries");
	/* sorted by alpha2; the rules stay where they are */
	qsort(countries, (size_t)n_countries, sizeof(countries[0]), cmp_country);
	if (strcmp(countries[0].alpha2, "00"))
		die("no world domain 00");

	o = fopen(argv[3], "w");
	if (!o) {
		perror(argv[3]);
		return 1;
	}
	fprintf(o, "/* Generated by kernel/net/wireless/gen_regdb.c from %s\n"
		   " * (wireless-regdb %s, ISC licence, regdb/LICENSE).  Do not edit.\n"
		   " *\n * Copyright (C) 2026 The LikeOS Project\n */\n",
		argv[1], argv[2]);
	fprintf(o, "#include <kernel/net/wireless/regdb.h>\n"
		   "#include <wl/compat.h>\n#include <wl/nl80211.h>\n\n");
	fprintf(o, "const char regdb_version[] = \"%s\";\n\n", argv[2]);
	fprintf(o, "const struct regdb_wmm regdb_wmm_rules[] = {\n");
	for (int i = 0; i < n_wmm; i++) {
		fprintf(o, "\t{ /* %s */\n", wmms[i].name);
		for (int half = 0; half < 2; half++) {
			fprintf(o, "\t\t.%s = {\n", half ? "ap" : "client");
			for (int a = 0; a < 4; a++) {
				const struct wmm_ac *ac = &wmms[i].ac[half * 4 + a];

				fprintf(o, "\t\t\t{ %d, %d, %d, %d },\n",
					ac->cw_min, ac->cw_max, ac->cot * 1000,
					ac->aifsn);
			}
			fprintf(o, "\t\t},\n");
		}
		fprintf(o, "\t},\n");
	}
	if (!n_wmm)
		fprintf(o, "\t{ { { 0, 0, 0, 0 } }, { { 0, 0, 0, 0 } } },\n");
	fprintf(o, "};\nconst unsigned int regdb_n_wmm_rules = %d;\n\n", n_wmm);
	fprintf(o, "const struct regdb_rule regdb_rules[] = {\n");
	for (int i = 0; i < n_rules; i++) {
		fprintf(o, "\t{ %ld, %ld, %ld, %ld, ", rules[i].start_khz,
			rules[i].end_khz, rules[i].bw_khz, rules[i].eirp_mbm);
		put_flags(o, rules[i].flags);
		fprintf(o, ", %d },\n", rules[i].wmm);
	}
	fprintf(o, "};\nconst unsigned int regdb_n_rules = %d;\n\n", n_rules);
	fprintf(o, "const struct regdb_country regdb_countries[] = {\n");
	for (int i = 0; i < n_countries; i++)
		fprintf(o, "\t{ { '%c', '%c' }, %s, %d, %d },\n",
			countries[i].alpha2[0], countries[i].alpha2[1],
			dfs_name(countries[i].dfs), countries[i].first,
			countries[i].n);
	fprintf(o, "};\nconst unsigned int regdb_n_countries = %d;\n",
		n_countries);
	if (fclose(o)) {
		perror(argv[3]);
		return 1;
	}
	return 0;
}
