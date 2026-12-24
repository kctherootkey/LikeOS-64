/*
 * unit.c - the parts of the engine that need no system to work on
 *
 *	unit DIR	(an empty directory for a root)
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "likepkg/proto.h"
#include "lp_internal.h"

static int g_bad, g_checks;

#define CHECK(c) check(!!(c), #c, __LINE__)
static void check(int ok, const char *text, int line)
{
	g_checks++;
	if (ok)
		return;
	g_bad++;
	printf("unit.c:%d: %s\n", line, text);
}

/* --- versions ---------------------------------------------------------------- */

static int sign(int v)
{
	return v < 0 ? -1 : v > 0;
}

static void versions(void)
{
	/* each one older than the next */
	static const char *const up[] = {
		"0", "0.0~rc1", "0.0", "0.1~~", "0.1~", "0.1", "0.1-1",
		"0.1-2", "0.1-10", "0.1a", "0.1+", "0.1.0", "0.2", "0.10",
		"1.0~beta1", "1.0~beta2", "1.0~beta10", "1.0", "1.0a",
		"1.0b", "1.0+git1", "1.0.1", "1.1", "2", "10",
		"99999999999999999999999999",
		"100000000000000000000000000",
	};
	static const char *const bad[] = {
		"", "a", ".1", "-1", "1-", "1-a", "1-1-1", "1 ", " 1", "1/2",
		"1_2", "1:2", "1\n", "~1", "+1", "1-+1", "1-1.2",
		"11111111111111111111111111111111111111111111111111111111"
		"111111111",
	};

	for (size_t i = 0; i < LP_COUNT(up); i++)
		for (size_t k = 0; k < LP_COUNT(up); k++) {
			int want = i < k ? -1 : i > k;

			if (sign(lp_version_cmp(up[i], up[k])) != want) {
				printf("%s against %s: %d\n", up[i], up[k],
				       lp_version_cmp(up[i], up[k]));
				g_bad++;
			}
			g_checks++;
		}
	for (size_t i = 0; i < LP_COUNT(up); i++)
		CHECK(lp_version_valid(up[i]));
	for (size_t i = 0; i < LP_COUNT(bad); i++)
		if (lp_version_valid(bad[i])) {
			printf("\"%s\" is no version\n", bad[i]);
			g_bad++;
		}
	CHECK(!lp_version_valid(NULL));
	CHECK(lp_version_cmp("1.0", "1.0-0") == 0);
	CHECK(lp_version_cmp("1.00", "1.0") == 0);
	CHECK(lp_version_cmp("1.007", "1.7") == 0);
	CHECK(lp_version_cmp("1.0-01", "1.0-1") == 0);
}

static void constraints(void)
{
	static const struct {
		const char *c, *v;
		int ok;
	} t[] = {
		{ "", "1", 1 }, { ">=3.24", "3.24", 1 },
		{ ">=3.24", "3.24-1", 1 }, { ">=3.24", "3.23.9", 0 },
		{ ">=3.2 <3.3", "3.2.12", 1 }, { ">=3.2 <3.3", "3.3", 0 },
		{ ">=3.2 <3.3", "3.3~rc1", 1 }, { "<3.3", "3.3-1", 0 },
		{ "=2.0", "2.0-7", 1 }, { "=2.0-7", "2.0-7", 1 },
		{ "=2.0-7", "2.0-8", 0 }, { "<=2.0", "2.0-9", 1 },
		{ "<=2.0-1", "2.0-9", 0 }, { "<=2.0", "2.0.1", 0 },
		{ ">2.0", "2.0", 0 }, { ">2.0", "2.1", 1 },
		{ "<2 >1", "1.5", 1 }, { "<2 >1", "2", 0 },
	};
	static const char *const bad[] = {
		"1", "==1", ">= 1", ">=1  <2", ">=1 ", " >=1", ">=1 >2",
		"<1 <=2", "=1 <2", "=1 >0", ">=1 <2 <3", "!=1", ">=", "~1",
		">=1,<2", ">=a",
	};
	char *min, *max, *j;

	for (size_t i = 0; i < LP_COUNT(t); i++) {
		g_checks++;
		if (!lp_constraint_valid(t[i].c) ||
		    lp_constraint_match(t[i].c, t[i].v) != t[i].ok) {
			printf("\"%s\" and %s: not %d\n", t[i].c, t[i].v,
			       t[i].ok);
			g_bad++;
		}
		CHECK(!lp_constraint_split(t[i].c, &min, &max));
		j = lp_constraint_join(min, max);
		CHECK(j && lp_constraint_match(j, t[i].v) == t[i].ok);
		free(min);
		free(max);
		free(j);
	}
	for (size_t i = 0; i < LP_COUNT(bad); i++) {
		g_checks++;
		if (lp_constraint_valid(bad[i])) {
			printf("\"%s\" is no constraint\n", bad[i]);
			g_bad++;
		}
	}
	CHECK(!lp_constraint_split(">=3.2 <3.3", &min, &max));
	CHECK(!strcmp(min, ">=3.2") && !strcmp(max, "<3.3"));
	free(min);
	free(max);
	CHECK(!lp_constraint_split("=2", &min, &max));
	CHECK(!strcmp(min, "=2") && !strcmp(max, "=2"));
	free(min);
	free(max);
}

static void ids(void)
{
	static const char *const good[] = {
		"org.likeos.hexchat", "org.likeos.lib.wxwidgets-3.2", "a.b",
		"0.9", "x-y.z",
	}, *const bad[] = {
		"", "org", "org.", ".org.a", "org..a", "Org.a", "org.a-",
		"-org.a", "org/a.b", "org.a b", "org.a\n", "org._a",
		"org.\xc3\xa4",
	};
	char lng[120];

	for (size_t i = 0; i < LP_COUNT(good); i++)
		CHECK(lp_id_valid(good[i]));
	for (size_t i = 0; i < LP_COUNT(bad); i++)
		CHECK(!lp_id_valid(bad[i]));
	CHECK(!lp_id_valid(NULL));
	memset(lng, 'a', sizeof(lng));
	lng[1] = '.';
	lng[100] = '\0';
	CHECK(lp_id_valid(lng));
	lng[100] = 'a';
	lng[101] = '\0';
	CHECK(!lp_id_valid(lng));
}

/* --- JSON ----------------------------------------------------------------------- */

static int json_ok(const char *s, size_t n)
{
	lp_ctx lp = { .rootfd = -1 };
	struct lp_json_doc d;
	int r = lp_json_parse(&lp, s, n, &d);

	if (!r)
		lp_json_free(&d);
	else
		CHECK(lp.err[0]);
	return !r;
}

static void json(void)
{
	static const char *const good[] = {
		"{}", " { \"a\" : [ 1 , -2, true, false, null, \"\" ] } ",
		"{\"a\":{\"b\":{\"c\":[]}}}", "{\"n\":9223372036854775807}",
		"{\"n\":-9223372036854775807}", "{\"\\u00fc\":\"\\ud83d\\ude00\"}",
		"{\"a\":\"\\\"\\\\\\/\\b\\f\\n\\r\\t\"}",
	}, *const bad[] = {
		"", " ", "{", "}", "{}{}", "{\"a\"}", "{\"a\":}", "{a:1}",
		"{'a':1}", "{\"a\":1,}", "[1,]", "[1 2]", "{\"a\":1 \"b\":2}",
		"{\"a\":01}", "{\"a\":+1}", "{\"a\":1.0}", "{\"a\":1e3}",
		"{\"a\":-}", "{\"a\":9223372036854775808}",
		"{\"a\":-9223372036854775809}", "{\"a\":tru}", "{\"a\":\"\\x\"}",
		"{\"a\":\"\\u12\"}", "{\"a\":\"\\udc00\"}",
		"{\"a\":\"\\ud800\\u0041\"}", "{\"a\":\"\\u0000\"}",
		"{\"a\":\"\n\"}", "{\"a\":\"\xc0\x80\"}", "{\"a\":\"\xff\"}",
		"{\"a\":1,\"a\":2}", "{\"a\":1,\"\\u0061\":2}", "{\"a\":1}x",
		"{\"a\":\"", "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]"
		"]]]]]]]]]]]]]]]]]]]",
	};
	lp_ctx lp = { .rootfd = -1 };
	struct lp_json_doc d;

	for (size_t i = 0; i < LP_COUNT(good); i++) {
		g_checks++;
		if (!json_ok(good[i], strlen(good[i]))) {
			printf("refused: %s\n", good[i]);
			g_bad++;
		}
	}
	for (size_t i = 0; i < LP_COUNT(bad); i++) {
		g_checks++;
		if (json_ok(bad[i], strlen(bad[i]))) {
			printf("accepted: %s\n", bad[i]);
			g_bad++;
		}
	}
	CHECK(!json_ok("{}\0", 3));
	CHECK(!lp_json_parse(&lp, good[5], strlen(good[5]), &d));
	CHECK(lp_json_get(d.root, "\xc3\xbc") &&
	      !strcmp(lp_json_get(d.root, "\xc3\xbc")->str,
		      "\xf0\x9f\x98\x80"));
	CHECK(!lp_json_get(d.root, "x"));
	lp_json_free(&d);
	CHECK(!lp_json_parse(&lp, good[1], strlen(good[1]), &d));
	CHECK(lp_json_get(d.root, "a")->count == 6);
	CHECK(lp_json_get(d.root, "a")->child->next->num == -2);
	lp_json_free(&d);
}

/* --- the protocol ------------------------------------------------------------------ */

static void protocol(void)
{
	static char line[LPP_LINE_MAX];
	char out[64], all[256], enc[1024], *tok[8];
	struct lpp_line l;
	int dup = 0;
	uint64_t u;
	int64_t v;

	for (int i = 1; i < 256; i++)
		all[i - 1] = (char)i;
	all[255] = '\0';
	CHECK(lpp_encode(enc, sizeof(enc), all, 255) == strlen(enc));
	CHECK(!strpbrk(enc, " =\n"));
	CHECK(lpp_decode(line, sizeof(line), enc) == 255);
	CHECK(!strcmp(line, all));
	/* What does not fit is cut, never overrun, and the length told. */
	memset(out, 'x', sizeof(out));
	CHECK(lpp_encode(out, 5, "ab c", 4) == 6);
	CHECK(!strcmp(out, "ab") && out[5] == 'x');
	CHECK(lpp_encode(NULL, 0, "a b", 3) == 5);
	CHECK(lpp_decode(out, 4, "abc") == 3 && lpp_decode(out, 3, "abc") < 0);
	CHECK(lpp_decode(out, sizeof(out), "%00") < 0);
	CHECK(lpp_decode(out, sizeof(out), "%2") < 0);
	CHECK(lpp_decode(out, sizeof(out), "%") < 0);
	CHECK(lpp_decode(out, sizeof(out), "%zz") < 0);
	CHECK(lpp_decode(out, sizeof(out), "a=b") < 0);
	CHECK(lpp_decode(out, sizeof(out), "a\x80") < 0);
	CHECK(lpp_decode(out, sizeof(out), "%c3%A4") == 2);
	CHECK(lpp_decode(out, 0, "") < 0);
	CHECK(lpp_decode(out, 1, "") == 0);

	strcpy(line, "LIST what=installed what=x libraries=1");
	CHECK(lpp_split(line, tok, 8) == 4 && !strcmp(tok[0], "LIST"));
	CHECK(!strcmp(lpp_find(tok, 4, 1, "what", &dup), "installed") && dup);
	dup = 0;
	CHECK(!strcmp(lpp_find(tok, 4, 1, "libraries", &dup), "1") && !dup);
	CHECK(!lpp_find(tok, 4, 1, "lib", NULL));
	CHECK(!lpp_find(tok, 4, 1, "LIST", NULL));
	strcpy(line, "a  b");
	CHECK(lpp_split(line, tok, 8) < 0);
	strcpy(line, "a ");
	CHECK(lpp_split(line, tok, 8) < 0);
	strcpy(line, " a");
	CHECK(lpp_split(line, tok, 8) < 0);
	strcpy(line, "a\tb");
	CHECK(lpp_split(line, tok, 8) < 0);
	strcpy(line, "a b c");
	CHECK(lpp_split(line, tok, 2) < 0);
	strcpy(line, "a b");
	CHECK(lpp_split(line, tok, 2) == 2);
	line[0] = '\0';
	CHECK(lpp_split(line, tok, 2) == 0);

	CHECK(!lpp_parse_u64("18446744073709551615", UINT64_MAX, &u) &&
	      u == UINT64_MAX);
	CHECK(lpp_parse_u64("18446744073709551616", UINT64_MAX, &u));
	CHECK(lpp_parse_u64("11", 10, &u) && !lpp_parse_u64("10", 10, &u));
	CHECK(lpp_parse_u64("", 10, &u) && lpp_parse_u64("-1", 10, &u) &&
	      lpp_parse_u64("1 ", 10, &u) && lpp_parse_u64("+1", 10, &u));
	CHECK(!lpp_parse_i64("-9223372036854775808", &v) && v == INT64_MIN);
	CHECK(lpp_parse_i64("-9223372036854775809", &v));
	CHECK(lpp_parse_i64("9223372036854775808", &v));
	CHECK(lpp_parse_i64("-", &v) && lpp_parse_i64("--1", &v));

	lpp_begin(&l, line, "OP");
	lpp_kv(&l, "name", "a b");
	lpp_kv_u64(&l, "u", UINT64_MAX);
	lpp_kv_i64(&l, "i", INT64_MIN);
	lpp_enc(&l, "x=y");
	lpp_word(&l, "end");
	CHECK(lpp_end(&l) == (long)strlen("OP name=a%20b u=18446744073709551615"
					  " i=-9223372036854775808 x%3Dy end\n"));
	CHECK(!memcmp(line, "OP name=a%20b u=18446744073709551615 "
		      "i=-9223372036854775808 x%3Dy end\n", l.len));
	{
		char *big = malloc(LPP_LINE_MAX);

		/* "OK " and the '\n' take four: exactly full, one too many */
		memset(big, 'x', LPP_LINE_MAX);
		big[LPP_LINE_MAX - 4] = '\0';
		lpp_begin(&l, line, "OK");
		lpp_enc(&l, big);
		CHECK(lpp_end(&l) == LPP_LINE_MAX);
		big[LPP_LINE_MAX - 4] = 'x';
		big[LPP_LINE_MAX - 3] = '\0';
		lpp_begin(&l, line, "OK");
		lpp_enc(&l, big);
		CHECK(lpp_end(&l) == -1);
		free(big);
	}
}

/* --- small things --------------------------------------------------------------------- */

static void small(void)
{
	static const char *const comps[] = { "", ".", "..", "a/b", "a\nb",
					     "a\x7f" };
	unsigned char raw[64], sum[LP_SHA_LEN];
	char hex[LP_SHA_HEX];
	struct lp_buf b = { 0 };

	CHECK(!lp_base64("AAECAw==", 8, raw, 4) && raw[3] == 3);
	CHECK(lp_base64("AAECAw=", 7, raw, 4));
	CHECK(lp_base64("AAECAx==", 8, raw, 4));	/* unused bits */
	CHECK(lp_base64("AAECAw==", 8, raw, 5));
	CHECK(lp_base64("AAEC\nw==", 8, raw, 4));
	CHECK(!lp_base64("AAEC", 4, raw, 3));
	CHECK(!lp_sha_mem("abc", 3, sum));
	lp_hex(hex, sum, LP_SHA_LEN);
	CHECK(!strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410"
			   "ff61f20015ad"));
	CHECK(!lp_unhex(raw, hex, LP_SHA_LEN) && !memcmp(raw, sum, LP_SHA_LEN));
	hex[3] = 'g';
	CHECK(lp_unhex(raw, hex, LP_SHA_LEN));
	CHECK(lp_path_in("/a/b", "/a") && lp_path_in("/a", "/a"));
	CHECK(!lp_path_in("/ab", "/a") && !lp_path_in("/", "/a"));
	for (size_t i = 0; i < LP_COUNT(comps); i++)
		CHECK(!lp_component_ok(comps[i]));
	CHECK(lp_component_ok("...") && lp_component_ok(".a"));
	CHECK(lp_utf8_ok("a\xc3\xbc\xf0\x9f\x98\x80", 7));
	CHECK(!lp_utf8_ok("\xf4\x90\x80\x80", 4) && !lp_utf8_ok("\xc3", 1));
	CHECK(!lp_utf8_ok("\xe0\x80\x80", 3) && !lp_utf8_ok("\xed\xa0\x80", 3));
	for (int i = 0; i < 1000; i++)
		lp_buf_fmt(&b, "%d,", i);
	CHECK(!b.failed && b.len == strlen(b.p) && b.len == 3890);
	lp_buf_free(&b);
	/* The only directories removed with their contents */
	CHECK(lp_is_version_dir("/Applications/org.likeos.a/versions/1.0"));
	CHECK(lp_is_version_dir("/usr/lib/likeos/x/versions/1.0-1"));
	CHECK(!lp_is_version_dir("/Applications/org.likeos.a/versions"));
	CHECK(!lp_is_version_dir("/Applications/org.likeos.a/versions/"));
	CHECK(!lp_is_version_dir("/Applications/org.likeos.a/versions/.."));
	CHECK(!lp_is_version_dir("/Applications/org.likeos.a/versions/1/x"));
	CHECK(!lp_is_version_dir("/Applications/../versions/1"));
	CHECK(!lp_is_version_dir("/usr/lib/versions/1"));
	CHECK(!lp_is_version_dir("/usr"));
	CHECK(!lp_is_version_dir("/"));
	CHECK(!lp_is_version_dir(""));
}

/* --- paths below a root ------------------------------------------------------------------ */

static void paths(const char *dir)
{
	struct lp_options opt = { .root = dir };
	char canon[LP_PATH_MAX], lng[700];
	struct lp_strings names;
	struct stat st;
	lp_ctx *lp;
	int fd;

	CHECK(!lp_open(&opt, &lp));
	CHECK(!lpf_mkdirs(lp, "/a/b/c", 0750));
	CHECK(!lpf_lstat(lp, "/a/b/c", &st) && (st.st_mode & 07777) == 0750);
	CHECK(!lpf_symlink(lp, "/a/b", "/abs"));
	CHECK(!lpf_symlink(lp, "../../../../../..", "/a/up"));
	CHECK(!lpf_symlink(lp, "loop2", "/loop1"));
	CHECK(!lpf_symlink(lp, "loop1", "/loop2"));
	fd = lpf_dir(lp->rootfd, "/abs/c", canon);
	CHECK(fd >= 0 && !strcmp(canon, "/a/b/c"));
	close(fd);
	fd = lpf_dir(lp->rootfd, "/a/up", canon);
	CHECK(fd >= 0 && (!canon[0] || !strcmp(canon, "/")));
	close(fd);
	CHECK(lpf_dir(lp->rootfd, "/loop1", NULL) < 0 && errno == ELOOP);
	CHECK(lpf_exists(lp, "/a/up/a/up/../a/b/../b/c") == 1);
	CHECK(lpf_exists(lp, "/none/x") == 0 && lpf_exists(lp, "/none") == 0);
	/* Written where it belongs, whatever the links say */
	CHECK(!lpf_replace(lp, "/abs/c/f", "hi", 2, 0640));
	CHECK(!lpf_lstat(lp, "/a/b/c/f", &st) && st.st_size == 2 &&
	      (st.st_mode & 0777) == 0640);
	CHECK(lpf_open(lp, "/abs") < 0 && lpf_open(lp, "/a") < 0);
	/* A tree is removed without following the links in it */
	CHECK(!lpf_mkdirs(lp, "/t/u", 0755));
	CHECK(!lpf_symlink(lp, "/a", "/t/u/l"));
	CHECK(!lpf_rmtree(lp, "/t") && lpf_exists(lp, "/t") == 0 &&
	      lpf_exists(lp, "/a/b/c/f") == 1);
	CHECK(!lpf_rmtree(lp, "/abs") && lpf_exists(lp, "/a/b/c") == 1);
	CHECK(!lpf_rmtree(lp, "/none"));
	CHECK(!lpf_list(lp, "/a", &names) && names.n == 2 &&
	      !strcmp(names.v[0], "b") && !strcmp(names.v[1], "up"));
	lp_strings_free(&names);
	memset(lng, 'x', sizeof(lng));
	lng[0] = '/';
	lng[sizeof(lng) - 1] = '\0';
	CHECK(lpf_mkdir(lp, lng, 0755) && errno == ENAMETOOLONG);
	/* Two names of one file: after a rename there is one. */
	{
		struct lp_at at;

		CHECK(!lpf_at(lp, "/a/b/c/f", &at));
		CHECK(!lps_link(at.dir, "f", at.dir, "g"));
		lpf_at_close(&at);
		CHECK(!lpf_rename(lp, "/a/b/c/f", "/a/b/c/g"));
		CHECK(lpf_exists(lp, "/a/b/c/f") == 0 &&
		      lpf_exists(lp, "/a/b/c/g") == 1);
	}
	lp_close(lp);
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	versions();
	constraints();
	ids();
	json();
	protocol();
	small();
	paths(argv[1]);
	printf("unit: %d checks, %d failed\n", g_checks, g_bad);
	return g_bad != 0;
}
