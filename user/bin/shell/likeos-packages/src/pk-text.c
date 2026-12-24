// LikeOS -- package programs: everything they say about packages
// (pk-text.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>

#include "pk-text.h"

#define DASH "\xe2\x80\x93"
#define ARROW "\xe2\x86\x92"
#define NBSP "\xc2\xa0"

/* ---- numbers, versions, dates -------------------------------------------- */

char *pk_size(guint64 bytes)
{
	static const char *const units[] = { "KB", "MB", "GB", "TB" };
	double v = (double)bytes / 1000;
	guint u = 0;

	if (bytes < 1000)
		return g_strdup_printf("%u" NBSP "bytes", (guint)bytes);
	while (v >= 999.5 && u + 1 < G_N_ELEMENTS(units)) {
		v /= 1000;
		u++;
	}
	return g_strdup_printf(v < 9.95 && u ? "%.1f" NBSP "%s" :
					       "%.0f" NBSP "%s",
			       v, units[u]);
}

char *pk_version_short(const char *version)
{
	const char *dash = version ? strrchr(version, '-') : NULL;

	return dash ? g_strndup(version, (gsize)(dash - version)) :
		      g_strdup(version ? version : "");
}

char *pk_version_step(const char *from, const char *to)
{
	char *a = pk_version_short(from), *b = pk_version_short(to), *s;

	if (!strcmp(a, b))
		s = g_strdup_printf("%s " ARROW " %s", from, to);
	else
		s = g_strdup_printf("%s " ARROW " %s", a, b);
	g_free(a);
	g_free(b);
	return s;
}

/* Days between now and then, by the calendar. */
static int days_ago(gint64 when, gint64 now)
{
	GDateTime *a = g_date_time_new_from_unix_local(when);
	GDateTime *b = g_date_time_new_from_unix_local(now);
	GDate da, db;
	int d = -1;

	if (a && b) {
		g_date_clear(&da, 1);
		g_date_clear(&db, 1);
		g_date_set_dmy(&da, (GDateDay)g_date_time_get_day_of_month(a),
			       (GDateMonth)g_date_time_get_month(a),
			       (GDateYear)g_date_time_get_year(a));
		g_date_set_dmy(&db, (GDateDay)g_date_time_get_day_of_month(b),
			       (GDateMonth)g_date_time_get_month(b),
			       (GDateYear)g_date_time_get_year(b));
		d = g_date_days_between(&da, &db);
	}
	g_clear_pointer(&a, g_date_time_unref);
	g_clear_pointer(&b, g_date_time_unref);
	return d;
}

static char *format_date(gint64 when, const char *format)
{
	GDateTime *t = g_date_time_new_from_unix_local(when);
	char *s = t ? g_date_time_format(t, format) : NULL;

	if (t)
		g_date_time_unref(t);
	return s ? s : g_strdup("");
}

char *pk_date(gint64 when, gint64 now)
{
	int d = days_ago(when, now);

	if (when <= 0)
		return g_strdup("");
	if (d == 0)
		return g_strdup("Today");
	if (d == 1)
		return g_strdup("Yesterday");
	return format_date(when, "%-d %B %Y");
}

char *pk_date_time(gint64 when, gint64 now)
{
	int d = days_ago(when, now);

	if (when <= 0)
		return g_strdup("never");
	if (d == 0)
		return format_date(when, "today at %H:%M");
	if (d == 1)
		return format_date(when, "yesterday at %H:%M");
	return format_date(when, "on %-d %B %Y");
}

/* ---- packages ---------------------------------------------------------------- */

PkState pk_package_state(const struct lp_package *p)
{
	if (!p->installed)
		return PK_CAN_INSTALL;
	return p->update ? PK_CAN_UPDATE : PK_IS_INSTALLED;
}

const char *pk_state_name(PkState s)
{
	return s == PK_CAN_INSTALL ? "Install" :
	       s == PK_CAN_UPDATE  ? "Update" :
				     "Installed";
}

gboolean pk_is_application(const struct lp_package *p)
{
	return p->kind == LP_APPLICATION && (p->installed || p->available);
}

gboolean pk_matches(const struct lp_package *p, const char *needle)
{
	char *hay, *fold, *n, **words;
	gboolean hit = TRUE;

	if (!needle || !*needle)
		return TRUE;
	hay = g_strjoin(" ", p->name, p->id, p->summary, p->description,
			p->category, NULL);
	fold = g_utf8_casefold(hay, -1);
	n = g_utf8_casefold(needle, -1);
	words = g_strsplit_set(n, " \t", -1);
	for (char **w = words; *w && hit; w++)
		hit = strstr(fold, *w) != NULL;
	g_strfreev(words);
	g_free(n);
	g_free(fold);
	g_free(hay);
	return hit;
}

int pk_compare(const struct lp_package *a, const struct lp_package *b)
{
	char *x = g_utf8_casefold(a->name, -1), *y = g_utf8_casefold(b->name, -1);
	int r = g_utf8_collate(x, y);

	g_free(x);
	g_free(y);
	return r ? r : strcmp(a->id, b->id);
}

#define ORG "org.likeos."
#define LIB ORG "lib."

gboolean pk_is_library_id(const char *id)
{
	return g_str_has_prefix(id, LIB);
}

char *pk_dependency_name(const char *id)
{
	static const struct {
		const char *id, *name;
	} known[] = {
		{ "alsa", "ALSA" },
		{ "atk", "ATK" },
		{ "curl", "cURL" },
		{ "dbus", "D-Bus" },
		{ "expat", "Expat" },
		{ "freetype", "FreeType" },
		{ "gdk-pixbuf", "GdkPixbuf" },
		{ "glib", "GLib" },
		{ "gmp", "GMP" },
		{ "gnutls", "GnuTLS" },
		{ "gstreamer", "GStreamer" },
		{ "gtk3", "GTK 3" },
		{ "harfbuzz", "HarfBuzz" },
		{ "icu", "ICU" },
		{ "libc", "the C library" },
		{ "libiconv", "iconv" },
		{ "libintl", "gettext" },
		{ "libjpeg", "JPEG" },
		{ "libpng", "PNG" },
		{ "libstdcxx", "the C++ library" },
		{ "libtiff", "TIFF" },
		{ "libx11", "X11" },
		{ "libxml2", "XML" },
		{ "mesa", "Mesa" },
		{ "openssl", "OpenSSL" },
		{ "pcre2", "PCRE2" },
		{ "sqlite", "SQLite" },
		{ "system", "LikeOS" },
		{ "webkitgtk", "WebKitGTK" },
		{ "zlib", "zlib" },
	};
	const char *s = g_str_has_prefix(id, LIB) ? id + strlen(LIB) :
			g_str_has_prefix(id, ORG) ? id + strlen(ORG) :
						    id;
	char *name;

	for (guint i = 0; i < G_N_ELEMENTS(known); i++)
		if (!strcmp(s, known[i].id))
			return g_strdup(known[i].name);
	name = g_strdup(s);
	g_strdelimit(name, "-_", ' ');
	name[0] = g_ascii_toupper(name[0]);
	return name;
}

char *pk_join(const char *const *names, gsize n, gsize max)
{
	GString *s = g_string_new(NULL);
	gsize show = n;

	/* "and 1 more" takes the room of the name it hides. */
	if (max && n > max)
		show = max > 1 ? max - 1 : 1;
	for (gsize i = 0; i < show; i++) {
		if (i)
			g_string_append(s, i + 1 == n ? " and " : ", ");
		g_string_append(s, names[i]);
	}
	if (show < n)
		g_string_append_printf(s, " and %" G_GSIZE_FORMAT " more",
				       n - show);
	return g_string_free(s, FALSE);
}

/* ---- what a change does --------------------------------------------------------- */

static gboolean is_removed(const struct lpc_plan *plan, const char *id)
{
	for (size_t i = 0; i < plan->nops; i++)
		if (plan->ops[i].kind == LP_OP_REMOVE &&
		    !strcmp(plan->ops[i].id, id))
			return TRUE;
	return FALSE;
}

/* Does the package satisfy a dependency of that name? */
static gboolean is_named(const struct lp_package *p, const char *name)
{
	if (!strcmp(p->id, name))
		return TRUE;
	for (size_t i = 0; i < p->nprovides; i++)
		if (!strcmp(p->provides[i].name, name))
			return TRUE;
	return FALSE;
}

/* The names of the installed applications that need the package and are not
 * removed themselves; the caller frees the array, not the names. */
static GPtrArray *applications_using(const struct lp_package_list *all,
				     const struct lpc_plan *plan,
				     const char *id)
{
	GPtrArray *names = g_ptr_array_new();
	gboolean *uses = g_new0(gboolean, all->n + 1), more = TRUE;

	for (size_t i = 0; i < all->n; i++)
		uses[i] = !strcmp(all->v[i].id, id);
	/* Until nobody new needs one of those that need it. */
	while (more) {
		more = FALSE;
		for (size_t i = 0; i < all->n; i++) {
			const struct lp_package *p = &all->v[i];

			if (uses[i] || !p->installed || is_removed(plan, p->id))
				continue;
			for (size_t d = 0; d < p->ndeps && !uses[i]; d++)
				for (size_t k = 0; k < all->n && !uses[i]; k++)
					uses[i] = uses[k] &&
						  is_named(&all->v[k],
							   p->deps[d].name);
			more |= uses[i];
		}
	}
	for (size_t i = 0; i < all->n; i++)
		if (uses[i] && all->v[i].kind == LP_APPLICATION &&
		    strcmp(all->v[i].id, id))
			g_ptr_array_add(names, all->v[i].name);
	g_free(uses);
	return names;
}

PkRemoval *pk_removal_text(const struct lpc_plan *plan, const char *id,
			   const struct lp_package_list *all)
{
	PkRemoval *r = g_new0(PkRemoval, 1);
	GPtrArray *along = g_ptr_array_new(), *stays = g_ptr_array_new();
	const char *name = id;
	char *s;

	r->because = g_ptr_array_new_with_free_func(g_free);
	for (size_t i = 0; i < plan->nops; i++) {
		if (plan->ops[i].kind != LP_OP_REMOVE)
			continue;
		if (!strcmp(plan->ops[i].id, id))
			name = plan->ops[i].name;
		else
			g_ptr_array_add(along, (char *)plan->ops[i].name);
	}
	for (size_t i = 0; i < plan->nkept; i++) {
		const struct lp_kept *k = &plan->kept[i];
		GPtrArray *apps = applications_using(all, plan, k->id);

		g_ptr_array_add(stays, (char *)k->name);
		if (apps->len) {
			s = pk_join((const char *const *)apps->pdata, apps->len,
				    4);
			g_ptr_array_add(r->because,
					g_strdup_printf("%s " DASH " needed by %s",
							k->name, s));
			g_free(s);
		} else if (k->needed_by && k->needed_by->n) {
			s = pk_join((const char *const *)k->needed_by->v,
				    k->needed_by->n, 4);
			g_ptr_array_add(r->because,
					g_strdup_printf("%s " DASH " needed by %s",
							k->name, s));
			g_free(s);
		} else {
			g_ptr_array_add(r->because,
					g_strdup_printf("%s " DASH
							" you installed it yourself",
							k->name));
		}
		g_ptr_array_free(apps, TRUE);
	}
	r->title = g_strdup_printf("Uninstall %s?", name);
	r->removes = g_strdup_printf(
		"%s is removed for everybody who uses this computer.  Your "
		"own documents and settings stay.", name);
	if (along->len) {
		s = pk_join((const char *const *)along->pdata, along->len, 6);
		r->along = g_strdup_printf(
			along->len == 1 ?
				"%s goes with it.  No other application needs it." :
				"%s go with it.  No other application needs them.",
			s);
		g_free(s);
	}
	if (stays->len)
		r->stays = g_strdup(stays->len == 1 ?
					    "This stays, because it is still needed:" :
					    "These stay, because they are still needed:");
	if (plan->size_change < 0) {
		s = pk_size((guint64)-plan->size_change);
		r->space = g_strdup_printf("%s of disk space becomes free.", s);
		g_free(s);
	}
	g_ptr_array_free(along, TRUE);
	g_ptr_array_free(stays, TRUE);
	return r;
}

void pk_removal_free(PkRemoval *r)
{
	if (!r)
		return;
	g_free(r->title);
	g_free(r->removes);
	g_free(r->along);
	g_free(r->stays);
	g_free(r->space);
	g_ptr_array_free(r->because, TRUE);
	g_free(r);
}

static char *phrase(const char *const texts[][2], enum lpc_operation op,
		    const char *name)
{
	const char *t = texts[op][name ? 0 : 1];

	return name ? g_strdup_printf("%s%s%s", *t == '%' ? "" : t, name,
				      *t == '%' ? t + 1 : "") :
		      g_strdup(t);
}

/* A text that begins with '%' has the name in front, the others behind. */
char *pk_doing(enum lpc_operation op, const char *name)
{
	static const char *const t[][2] = {
		{ "Installing ", "Installing applications" },
		{ "Updating ", "Installing updates" },
		{ "Uninstalling ", "Uninstalling applications" },
		{ "Going back to the previous version of ",
		  "Going back to the previous versions" },
		{ "Tidying up ", "Tidying up" },
	};

	return phrase(t, op, name);
}

char *pk_did(enum lpc_operation op, const char *name)
{
	static const char *const t[][2] = {
		{ "% is installed", "The applications are installed" },
		{ "% is up to date", "Everything is up to date" },
		{ "% was uninstalled", "The applications were uninstalled" },
		{ "% is back at its previous version",
		  "The previous versions are back" },
		{ "Tidied up: ", "Tidied up" },
	};

	return phrase(t, op, name);
}

char *pk_could_not(enum lpc_operation op, const char *name)
{
	static const char *const t[][2] = {
		{ "% was not installed", "Nothing was installed" },
		{ "% was not updated", "The updates were not installed" },
		{ "% was not uninstalled", "Nothing was uninstalled" },
		{ "% was left as it is", "Nothing was changed" },
		{ "% was left as it is", "Nothing was changed" },
	};

	return phrase(t, op, name);
}

gboolean pk_plans_equal(const struct lpc_plan *a, const struct lpc_plan *b)
{
	if (a->nops != b->nops)
		return FALSE;
	for (size_t i = 0; i < a->nops; i++) {
		gboolean found = FALSE;

		for (size_t k = 0; k < b->nops && !found; k++)
			found = a->ops[i].kind == b->ops[k].kind &&
				!strcmp(a->ops[i].id, b->ops[k].id) &&
				!strcmp(a->ops[i].version, b->ops[k].version);
		if (!found)
			return FALSE;
	}
	return TRUE;
}

/* ---- how far it is ------------------------------------------------------------------ */

void pk_progress_begin(PkProgress *s, gboolean downloads)
{
	g_free(s->text);
	s->text = g_strdup("Getting ready" "\xe2\x80\xa6");
	s->fraction = 0;
	s->can_cancel = TRUE;
	s->downloads = downloads;
}

void pk_progress_clear(PkProgress *s)
{
	g_free(s->text);
	memset(s, 0, sizeof(*s));
}

/* A bar for all of it.  Download and unpacking count bytes over all the
 * packages, the last two phases steps; the check has no length of its own
 * and comes between two downloads. */
void pk_progress_step(PkProgress *s, const struct lp_progress *p)
{
	double part = p->total ? MIN(1.0, (double)p->done / (double)p->total) :
				 0;
	double from = 0, to = 0, unpack = s->downloads ? 0.6 : 0.0;
	char *a, *b;

	g_free(s->text);
	s->can_cancel = p->phase < LP_PHASE_COMMIT;
	switch (p->phase) {
	case LP_PHASE_DOWNLOAD:
		to = unpack;
		a = pk_size(p->done);
		b = pk_size(p->total);
		s->text = *p->name ?
			g_strdup_printf("Downloading %s: %s of %s", p->name, a, b) :
			g_strdup_printf("Downloading: %s of %s", a, b);
		g_free(a);
		g_free(b);
		break;
	case LP_PHASE_CHECK:
		s->text = *p->name ? g_strdup_printf("Checking %s", p->name) :
				     g_strdup("Checking");
		break;
	case LP_PHASE_UNPACK:
		from = unpack;
		to = 0.88;
		s->text = *p->name ? g_strdup_printf("Unpacking %s", p->name) :
				     g_strdup("Unpacking");
		break;
	case LP_PHASE_COMMIT:
		from = 0.88;
		to = 0.96;
		s->text = g_strdup("Putting everything in its place");
		break;
	default:
		from = 0.96;
		to = 1;
		s->text = g_strdup("Finishing");
		break;
	}
	s->fraction = MAX(s->fraction, from + (to - from) * part);
}

/* ---- errors ------------------------------------------------------------------------------ */

char *pk_sentence(const char *s)
{
	GString *g;
	gunichar c;
	char last;

	if (!s || !*s || !g_utf8_validate(s, -1, NULL))
		return g_strdup("");
	g = g_string_new(NULL);
	c = g_utf8_get_char(s);
	/* An id or a path at the start stays as it is spelled. */
	if (strcspn(s, " ") > strcspn(s, "./"))
		g_string_append_unichar(g, c);
	else
		g_string_append_unichar(g, g_unichar_toupper(c));
	g_string_append(g, g_utf8_next_char(s));
	last = g->str[g->len - 1];
	if (!strchr(".!?", last))
		g_string_append_c(g, '.');
	return g_string_free(g, FALSE);
}

void pk_error_clear(PkError *e)
{
	g_free(e->text);
	g_free(e->detail);
	memset(e, 0, sizeof(*e));
}

void pk_error_set(PkError *e, int status, const char *message)
{
	const char *t = NULL;
	gboolean own = FALSE; /* the service's words say it best */

	pk_error_clear(e);
	switch (status) {
	case LP_ENETWORK:
		t = "The package server cannot be reached.  Check the network "
		    "connection, then try again.";
		e->again = TRUE;
		break;
	case LP_ESPACE:
		t = "There is not enough free space on the disk.  Empty the "
		    "Trash or remove files you no longer need, then try again.";
		e->again = TRUE;
		break;
	case LP_ESIGNATURE:
		t = "This package was not signed by a publisher LikeOS trusts, "
		    "so it is not installed.  It may have been changed by "
		    "somebody else.";
		break;
	case LP_ECHECKSUM:
		t = "The package is damaged.  Something went wrong while it was "
		    "downloaded or copied; get it once more.";
		e->again = TRUE;
		break;
	case LP_EFORMAT:
		t = "This is not a LikeOS package, or the file is damaged.";
		break;
	case LP_EARCH:
		t = "This package was made for another kind of computer.";
		break;
	case LP_ENOTFOUND:
		own = TRUE;
		t = "This application is not available.";
		break;
	case LP_EDEPENDS:
		t = "Something this application needs is not available, or only "
		    "in a version that does not fit.  LikeOS may have to be "
		    "updated first.";
		break;
	case LP_ENEEDED:
		own = TRUE;
		t = "Another application still needs it.";
		break;
	case LP_ECONFLICT:
		own = TRUE;
		t = "Something on this computer is in the way.";
		break;
	case LP_EBUSY:
		own = TRUE;
		t = "It is running.  Close it, then try again.";
		e->again = TRUE;
		break;
	case LP_ELOCKED:
		t = "Another installation is running.  Wait until it has "
		    "finished, then try again.";
		e->again = TRUE;
		break;
	case LP_EPROTECTED:
		t = "This is a part of LikeOS and cannot be removed or replaced.";
		break;
	case LP_EDATABASE:
		t = "The record of the installed applications cannot be read.  "
		    "Restart the computer; LikeOS repairs it while starting, if "
		    "that is possible.";
		break;
	case LP_ECANCELLED:
		t = "It was cancelled.  Nothing was changed.";
		e->again = TRUE;
		break;
	case LP_ESTALE:
		t = "The installed applications have changed in the meantime.  "
		    "Have another look, then try again.";
		e->again = TRUE;
		break;
	case LP_ENOTHING:
		own = TRUE;
		t = "There is nothing to do.";
		break;
	case LP_EIO:
		t = "Files could not be written.  Nothing was changed.";
		e->again = TRUE;
		break;
	case LPC_EDENIED:
		own = TRUE;
		t = "The password is wrong.";
		break;
	case LP_EPERM:
	case LPC_EAUTH:
		t = "Only the administrator may do this.";
		break;
	case LPC_ENOSERVICE:
		t = "The part of LikeOS that installs applications is not "
		    "running.  Restarting the computer starts it again.";
		e->again = TRUE;
		break;
	case LPC_ECLOSED:
		t = "The connection to the package service ended.  Look at the "
		    "list of applications to see whether it was finished.";
		e->again = TRUE;
		break;
	case LPC_EREFUSED:
		t = "Too many programs are using the package service.  Close "
		    "some of them, then try again.";
		e->again = TRUE;
		break;
	default:
		t = "Something unexpected happened.  Nothing was changed.";
		e->again = TRUE;
		break;
	}
	e->detail = pk_sentence(message);
	if (own && *e->detail) {
		e->text = e->detail;
		e->detail = g_strdup("");
	} else {
		e->text = g_strdup(t);
	}
}
