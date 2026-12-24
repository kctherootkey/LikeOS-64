// LikeOS -- package programs: test of the texts (pk-text.c).
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "pk-text.h"

#define NBSP "\xc2\xa0"
#define ARROW "\xe2\x86\x92"

static void same(char *got, const char *want)
{
	g_assert_cmpstr(got, ==, want);
	g_free(got);
}

static void sizes(void)
{
	same(pk_size(0), "0" NBSP "bytes");
	same(pk_size(999), "999" NBSP "bytes");
	same(pk_size(1000), "1" NBSP "KB");
	same(pk_size(90000), "90" NBSP "KB");
	same(pk_size(999499), "999" NBSP "KB");
	same(pk_size(999500), "1.0" NBSP "MB");
	same(pk_size(1300000), "1.3" NBSP "MB");
	same(pk_size(9949999), "9.9" NBSP "MB");
	same(pk_size(9950000), "10" NBSP "MB");
	same(pk_size(412600000), "413" NBSP "MB");
	same(pk_size(2500000000u), "2.5" NBSP "GB");
	same(pk_size(G_MAXUINT64), "18446744" NBSP "TB");
}

static void versions(void)
{
	same(pk_version_short("3.72.1-2"), "3.72.1");
	same(pk_version_short("1.0"), "1.0");
	same(pk_version_short(""), "");
	same(pk_version_short(NULL), "");
	same(pk_version_step("2.16.2-1", "2.17.0-1"), "2.16.2 " ARROW " 2.17.0");
	same(pk_version_step("2.16.2-1", "2.16.2-3"),
	     "2.16.2-1 " ARROW " 2.16.2-3");
}

static gint64 at(int y, int m, int d, int h, int min)
{
	GDateTime *t = g_date_time_new_local(y, m, d, h, min, 0);
	gint64 r = g_date_time_to_unix(t);

	g_date_time_unref(t);
	return r;
}

static void dates(void)
{
	gint64 now = at(2026, 3, 1, 0, 30);

	same(pk_date(at(2026, 3, 1, 0, 1), now), "Today");
	same(pk_date(at(2026, 2, 28, 23, 59), now), "Yesterday");
	same(pk_date(at(2026, 2, 27, 23, 59), now), "27 February 2026");
	same(pk_date(0, now), "");
	/* A clock that was wrong once. */
	same(pk_date(at(2027, 1, 5, 9, 0), now), "5 January 2027");
	same(pk_date_time(0, now), "never");
	same(pk_date_time(at(2026, 3, 1, 0, 5), now), "today at 00:05");
	same(pk_date_time(at(2026, 2, 28, 14, 2), now), "yesterday at 14:02");
	same(pk_date_time(at(2025, 12, 24, 14, 2), now),
	     "on 24 December 2025");
}

static struct lp_package package(const char *id, const char *name)
{
	struct lp_package p = { 0 };

	p.id = (char *)id;
	p.name = (char *)name;
	p.summary = (char *)"Transfer files with FTP and SFTP";
	p.description = (char *)"Two lists side by side.";
	p.category = (char *)"Network";
	return p;
}

static void states(void)
{
	struct lp_package p = package("org.likeos.filezilla", "FileZilla");
	struct lp_package q = package("org.likeos.claws-mail", "Claws Mail");

	g_assert_false(pk_is_application(&p));
	p.available = 1;
	g_assert_true(pk_is_application(&p));
	g_assert_cmpint(pk_package_state(&p), ==, PK_CAN_INSTALL);
	p.installed = 1;
	g_assert_cmpint(pk_package_state(&p), ==, PK_IS_INSTALLED);
	p.update = 1;
	g_assert_cmpint(pk_package_state(&p), ==, PK_CAN_UPDATE);
	p.available = 0;
	g_assert_true(pk_is_application(&p));
	p.kind = LP_LIBRARY;
	g_assert_false(pk_is_application(&p));

	g_assert_true(pk_matches(&p, NULL));
	g_assert_true(pk_matches(&p, "  "));
	g_assert_true(pk_matches(&p, "sftp FILE"));
	g_assert_true(pk_matches(&p, "side"));
	g_assert_false(pk_matches(&p, "sftp mail"));
	g_assert_cmpint(pk_compare(&q, &p), <, 0);
	g_assert_cmpint(pk_compare(&p, &p), ==, 0);
}

static void names(void)
{
	static const char *const n[] = { "A", "B", "C", "D" };

	same(pk_dependency_name("org.likeos.gtk3"), "GTK 3");
	same(pk_dependency_name("org.likeos.libstdcxx"), "the C++ library");
	same(pk_dependency_name("org.likeos.lib.new-thing"), "New thing");
	same(pk_dependency_name("com.example.x"), "Com.example.x");
	g_assert_true(pk_is_library_id("org.likeos.lib.nss"));
	g_assert_false(pk_is_library_id("org.likeos.libpng"));
	same(pk_join(n, 0, 3), "");
	same(pk_join(n, 1, 3), "A");
	same(pk_join(n, 2, 3), "A and B");
	same(pk_join(n, 3, 3), "A, B and C");
	same(pk_join(n, 4, 3), "A, B and 2 more");
	same(pk_join(n, 4, 0), "A, B, C and D");
	same(pk_join(n, 4, 1), "A and 3 more");
}

static void removal(void)
{
	char *by[] = { (char *)"Claws Mail", (char *)"FileZilla" };
	struct lp_strings who = { by, 2 }, nobody = { NULL, 0 };
	struct lp_op ops[] = {
		{ .kind = LP_OP_REMOVE, .id = "a", .name = "HexChat",
		  .version = "" },
		{ .kind = LP_OP_REMOVE, .id = "l", .name = "GTK 2",
		  .version = "" },
	};
	struct lp_kept kept[] = {
		{ "s", "startup-notification", &who },
		{ "m", "Mousepad", &nobody },
	};
	struct lpc_plan plan = { 1, ops, 2, kept, 2, 0, -15900000 };
	struct lpc_plan alone = { 1, ops, 1, NULL, 0, 0, 0 };
	struct lp_package_list none = { NULL, 0 };
	struct lp_dependency on_s = { (char *)"s", NULL };
	struct lp_dependency on_x = { (char *)"virtual-x", NULL };
	struct lp_dependency is_x = { (char *)"virtual-x", (char *)"1" };
	struct lp_package v[4] = { package("s", "startup-notification"),
				   package("x", "Xfce libraries"),
				   package("t", "Xfce Terminal"),
				   package("a", "HexChat") };
	struct lp_package_list all = { v, 4 };
	PkRemoval *r = pk_removal_text(&plan, "a", &none);

	g_assert_cmpstr(r->title, ==, "Uninstall HexChat?");
	g_assert_nonnull(strstr(r->removes, "documents and settings stay"));
	g_assert_cmpstr(r->along, ==,
			"GTK 2 goes with it.  No other application needs it.");
	g_assert_nonnull(r->stays);
	g_assert_cmpuint(r->because->len, ==, 2);
	g_assert_nonnull(strstr(r->because->pdata[0],
				"needed by Claws Mail and FileZilla"));
	g_assert_nonnull(strstr(r->because->pdata[1], "yourself"));
	g_assert_cmpstr(r->space, ==, "16" NBSP "MB of disk space becomes free.");
	pk_removal_free(r);

	r = pk_removal_text(&alone, "a", &none);
	g_assert_null(r->along);
	g_assert_null(r->stays);
	g_assert_null(r->space);
	g_assert_cmpuint(r->because->len, ==, 0);
	pk_removal_free(r);

	/* The terminal needs it, by way of a library and of what that one
	 * provides; HexChat does not count, it goes. */
	v[0].kind = v[1].kind = LP_LIBRARY;
	for (int i = 0; i < 4; i++)
		v[i].installed = 1;
	v[1].deps = v[3].deps = &on_s;
	v[2].deps = &on_x;
	v[1].ndeps = v[2].ndeps = v[3].ndeps = 1;
	v[1].provides = &is_x;
	v[1].nprovides = 1;
	r = pk_removal_text(&plan, "a", &all);
	g_assert_nonnull(strstr(r->because->pdata[0],
				"needed by Xfce Terminal"));
	pk_removal_free(r);

	g_assert_true(pk_plans_equal(&plan, &plan));
	g_assert_false(pk_plans_equal(&plan, &alone));
	alone.nops = 2;
	g_assert_true(pk_plans_equal(&plan, &alone));
	pk_removal_free(NULL);
}

static void phrases(void)
{
	same(pk_doing(LPC_INSTALL, "X"), "Installing X");
	same(pk_doing(LPC_UPDATE, NULL), "Installing updates");
	same(pk_did(LPC_INSTALL, "X"), "X is installed");
	same(pk_did(LPC_REMOVE, "X"), "X was uninstalled");
	same(pk_did(LPC_ROLLBACK, "X"), "X is back at its previous version");
	same(pk_did(LPC_UPDATE, NULL), "Everything is up to date");
	same(pk_could_not(LPC_UPDATE, "X"), "X was not updated");
	/* Names are no formats. */
	same(pk_did(LPC_INSTALL, "%s%n"), "%s%n is installed");
}

static void feed(PkProgress *s, enum lp_phase phase, guint64 done,
		 guint64 total)
{
	struct lp_progress p = { phase, "id", "X", done, total };
	double before = s->fraction;

	pk_progress_step(s, &p);
	g_assert_cmpfloat(s->fraction, >=, before);
	g_assert_cmpfloat(s->fraction, <=, 1);
}

static void progress(void)
{
	PkProgress s = { 0 };

	pk_progress_begin(&s, TRUE);
	g_assert_true(s.can_cancel);
	feed(&s, LP_PHASE_DOWNLOAD, 0, 0);
	feed(&s, LP_PHASE_DOWNLOAD, 4200000, 12100000);
	g_assert_cmpstr(s.text, ==,
			"Downloading X: 4.2" NBSP "MB of 12" NBSP "MB");
	feed(&s, LP_PHASE_CHECK, 0, 0);
	feed(&s, LP_PHASE_DOWNLOAD, 12100000, 12100000);
	g_assert_cmpfloat_with_epsilon(s.fraction, 0.6, 0.001);
	/* More than announced does not go over the edge. */
	feed(&s, LP_PHASE_DOWNLOAD, 99100000, 12100000);
	feed(&s, LP_PHASE_UNPACK, 5, 10);
	g_assert_true(s.can_cancel);
	feed(&s, LP_PHASE_COMMIT, 1, 6);
	g_assert_false(s.can_cancel);
	feed(&s, LP_PHASE_FINISH, 6, 6);
	g_assert_cmpfloat(s.fraction, ==, 1);
	pk_progress_begin(&s, FALSE);
	g_assert_cmpfloat(s.fraction, ==, 0);
	feed(&s, LP_PHASE_UNPACK, 1, 2);
	g_assert_cmpfloat_with_epsilon(s.fraction, 0.44, 0.001);
	pk_progress_clear(&s);
	g_assert_null(s.text);
}

static void errors(void)
{
	PkError e = { 0 };

	same(pk_sentence("disk full"), "Disk full.");
	same(pk_sentence("/usr/x is in the way"), "/usr/x is in the way.");
	same(pk_sentence("Really?"), "Really?");
	same(pk_sentence(NULL), "");
	same(pk_sentence("\xff"), "");

	/* Every status has words of its own, and none of them is a code. */
	for (int s = -1; s >= -106; s--) {
		if (s < LP_ENOTHING && s > LPC_EAUTH)
			continue;
		pk_error_set(&e, s, "what the service says");
		g_assert_nonnull(e.text);
		g_assert_cmpuint(strlen(e.text), >, 10);
		g_assert_nonnull(e.detail);
	}
	pk_error_set(&e, LP_ENETWORK, "could not resolve host");
	g_assert_true(e.again);
	g_assert_cmpstr(e.detail, ==, "Could not resolve host.");
	pk_error_set(&e, LP_ESIGNATURE, NULL);
	g_assert_false(e.again);
	pk_error_set(&e, LP_ENEEDED, "GTK 2 is needed by HexChat");
	g_assert_cmpstr(e.text, ==, "GTK 2 is needed by HexChat.");
	pk_error_clear(&e);
	g_assert_null(e.text);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/text/sizes", sizes);
	g_test_add_func("/text/versions", versions);
	g_test_add_func("/text/dates", dates);
	g_test_add_func("/text/states", states);
	g_test_add_func("/text/names", names);
	g_test_add_func("/text/removal", removal);
	g_test_add_func("/text/phrases", phrases);
	g_test_add_func("/text/progress", progress);
	g_test_add_func("/text/errors", errors);
	return g_test_run();
}
