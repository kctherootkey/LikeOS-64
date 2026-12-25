/*
 * likepkg.c - install, update and remove packages (likepkg)
 *
 * The command around the package engine: it reads arguments, says in plain
 * words what is going to happen, asks, and shows how far it is.  See
 * usage() and backend.h.
 *
 * Exit status: 0 done or nothing to do, 1 failed or declined, 2 a wrong
 * command line.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"

static const char g_usage[] =
"usage: likepkg COMMAND [options] [NAME...]\n"
"\n"
"  install NAME|FILE.lpkg...   install packages and what they need\n"
"  remove NAME...              remove packages and what only they needed\n"
"  update [NAME...]            update these packages, or all\n"
"  upgrade                     refresh the package lists, then update all\n"
"  rollback NAME               go back to the version before the last update\n"
"  autoremove                  remove dependencies nothing needs any more\n"
"  list                        the installed packages\n"
"  search TEXT                 look for packages\n"
"  info NAME|FILE.lpkg         everything about a package\n"
"  files NAME                  the files of a package\n"
"  owner PATH                  the package a file belongs to\n"
"  verify [NAME...]            compare installed files with the signed lists\n"
"  refresh                     fetch the package lists of the repositories\n"
"  recover                     finish or undo an interrupted transaction\n"
"\n"
"options:\n"
"  -y, --yes            do not ask\n"
"  --keep-dependencies  remove: keep what only the package needed\n"
"  --reinstall          install: also when it is installed already\n"
"  --force              also while programs of the package are running\n"
"  --available          list: what the repositories offer\n"
"  --updates            list: only packages with an update\n"
"  --libraries          list, search: also libraries\n"
"  --json               list, search, info: machine readable\n"
"  --root DIR           work on the system in DIR\n"
"  --keys DIR           trust the keys in DIR\n"
"  --tool NAME=PATH     run glib-compile-schemas or update-mime-database\n"
"                       from PATH\n"
"\n"
"NAME is a package id (io.github.hexchat), its last part (hexchat) or the\n"
"name shown by list.\n";

static struct {
	const char *root, *keys;
	struct lp_tools tools;
	int yes, keep, reinstall, force, json, available, updates, libraries;
} g_opt;

static struct backend g_be;
static int g_progress;		/* a progress line is on the terminal */

static void clear_line(void)
{
	if (g_progress)
		fputs("\r\033[K", stderr);
	g_progress = 0;
}

static void say_error(const char *fmt, ...)
{
	va_list ap;

	clear_line();
	fputs("likepkg: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void on_warning(void *data, const char *text)
{
	(void)data;
	say_error("note: %s", text);
}

/* Report the status of a call; the command's exit status. */
static int failed(int status)
{
	if (status == LP_ENOTHING) {
		clear_line();
		printf("Nothing to do: %s.\n", g_be.errmsg(&g_be));
		return 0;
	}
	say_error("%s", status == LP_ENOMEM ? lp_strerror(status) :
					      g_be.errmsg(&g_be));
	return 1;
}

/* --- text ---------------------------------------------------------------------- */

static const char *size_text(uint64_t n, char buf[32])
{
	static const char *const unit[] = { "bytes", "KB", "MB", "GB" };
	unsigned u = 0;
	uint64_t tenths = n * 10;

	while (tenths >= 10240 && u < 3) {
		tenths /= 1024;
		u++;
	}
	if (!u || tenths >= 1000)
		snprintf(buf, 32, "%llu %s",
			 (unsigned long long)(tenths / 10), unit[u]);
	else
		snprintf(buf, 32, "%llu.%llu %s",
			 (unsigned long long)(tenths / 10),
			 (unsigned long long)(tenths % 10), unit[u]);
	return buf;
}

static void json_text(const char *s)
{
	putchar('"');
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\')
			printf("\\%c", c);
		else if (c < 0x20 || c == 0x7f)
			printf("\\u%04x", c);
		else
			putchar(c);
	}
	putchar('"');
}

static void json_pair(const char *key, const char *value, int last)
{
	printf("\"%s\": ", key);
	json_text(value);
	if (!last)
		fputs(", ", stdout);
}

static const char *kind_text(enum lp_kind kind)
{
	return kind == LP_APPLICATION ? "application" :
	       kind == LP_LIBRARY ? "library" : "system";
}

static void json_deps(const char *key, const struct lp_dependency *v, size_t n)
{
	printf("\"%s\": [", key);
	for (size_t i = 0; i < n; i++) {
		fputs(i ? ", {" : "{", stdout);
		json_pair("name", v[i].name, 0);
		json_pair("version", v[i].constraint, 1);
		putchar('}');
	}
	fputs("], ", stdout);
}

static void json_package(const struct lp_package *p,
			 const struct lp_strings *needed_by)
{
	putchar('{');
	json_pair("id", p->id, 0);
	json_pair("name", p->name, 0);
	json_pair("version", p->version, 0);
	json_pair("architecture", p->architecture, 0);
	json_pair("type", kind_text(p->kind), 0);
	json_pair("publisher", p->publisher, 0);
	json_pair("summary", p->summary, 0);
	json_pair("description", p->description, 0);
	json_pair("category", p->category, 0);
	json_pair("homepage", p->homepage, 0);
	json_pair("license", p->license, 0);
	json_pair("entrypoint", p->entrypoint, 0);
	json_pair("desktop_entry", p->desktop_entry, 0);
	json_pair("icon", p->icon, 0);
	json_deps("dependencies", p->deps, p->ndeps);
	json_deps("provides", p->provides, p->nprovides);
	printf("\"installed_size\": %llu, \"installed\": %s, \"explicit\": %s,"
	       " \"install_date\": %lld, \"available\": %s, \"update\": %s,"
	       " \"download_size\": %llu, ",
	       (unsigned long long)p->installed_size,
	       p->installed ? "true" : "false",
	       p->is_explicit ? "true" : "false", (long long)p->install_date,
	       p->available ? "true" : "false", p->update ? "true" : "false",
	       (unsigned long long)p->download_size);
	json_pair("installed_version", p->installed_version, 0);
	json_pair("previous_version", p->previous_version, 0);
	json_pair("available_version", p->available_version, 0);
	json_pair("icon_file", p->icon_file, 0);
	json_pair("icon_cde_file", p->icon_cde_file, 0);
	json_pair("screenshot_file", p->screenshot_file, !needed_by);
	if (needed_by) {
		fputs("\"needed_by\": [", stdout);
		for (size_t i = 0; i < needed_by->n; i++) {
			if (i)
				fputs(", ", stdout);
			json_text(needed_by->v[i]);
		}
		putchar(']');
	}
	putchar('}');
}

/* --- names ----------------------------------------------------------------------- */

static int is_file_arg(const char *s)
{
	size_t n = strlen(s);

	return strchr(s, '/') || (n > 5 && !strcmp(s + n - 5, ".lpkg"));
}

/* Is the text the end of the id, from one of its dots on?  Not only the last:
 * "org.wxwidgets.wxwidgets-3.2" is wxwidgets-3.2. */
static int is_id_end(const char *id, const char *text)
{
	size_t n = strlen(id), k = strlen(text);

	return k && k < n && id[n - k - 1] == '.' && !strcmp(id + n - k, text);
}

/*
 * The id for what somebody typed.  A free name when nothing matches is
 * left to the backend, whose error text then names it.
 */
static int find_id(const char *text, char **id)
{
	struct lp_package_list l;
	size_t hit = 0, hits = 0;
	int r;

	*id = NULL;
	r = g_be.list(&g_be, NULL, LP_LIST_INSTALLED | LP_LIST_AVAILABLE |
		      LP_LIST_LIBRARIES | LP_LIST_SYSTEM, &l);
	if (r)
		return failed(r);
	for (size_t i = 0; i < l.n && !hits; i++)
		if (!strcmp(l.v[i].id, text)) {
			hit = i;
			hits = 1;
		}
	/* An application goes before a library of the same name. */
	for (int libs = 0; libs < 2 && !hits; libs++)
		for (size_t i = 0; i < l.n; i++)
			if ((l.v[i].kind != LP_APPLICATION) == libs &&
			    (!strcasecmp(l.v[i].name, text) ||
			     is_id_end(l.v[i].id, text))) {
				hit = i;
				hits++;
			}
	if (hits > 1)
		say_error("%s is not clear; use the package id", text);
	else
		*id = strdup(hits ? l.v[hit].id : text);
	lp_package_list_free(&l);
	if (hits <= 1 && !*id)
		say_error("not enough memory");
	return *id ? 0 : 1;
}

/* --- changing ----------------------------------------------------------------------- */

static int on_progress(void *data, const struct lp_progress *p)
{
	static const char *const what[] = { "Downloading", "Checking",
					    "Unpacking", "Installing",
					    "Finishing" };
	static int last_phase = -1, last_percent = -1;
	int percent = p->total ? (int)(p->done * 100 / p->total) : -1;

	(void)data;
	if (!isatty(2) || (last_phase == (int)p->phase &&
			   last_percent == percent && g_progress))
		return 0;
	last_phase = (int)p->phase;
	last_percent = percent;
	fprintf(stderr, "\r\033[K%s%s%s", what[p->phase],
		p->name[0] ? " " : "", p->name);
	if (percent >= 0)
		fprintf(stderr, " %d %%", percent);
	fflush(stderr);
	g_progress = 1;
	return 0;
}

static void show_ops(const struct be_plan *p, enum lp_op_kind kind,
		     const char *title)
{
	int shown = 0;

	for (size_t i = 0; i < p->nops; i++) {
		const struct lp_op *o = p->ops[i];
		int same = o->kind == LP_OP_INSTALL && o->old_version[0];

		if (o->kind != kind)
			continue;
		if (!shown++)
			puts(title);
		printf("  %s %s", o->name,
		       kind == LP_OP_REMOVE ? o->old_version : o->version);
		if (kind == LP_OP_UPDATE || kind == LP_OP_ROLLBACK)
			printf(" (now %s)", o->old_version);
		else if (same)
			fputs(" (again)", stdout);
		else if (o->automatic && kind == LP_OP_REMOVE)
			fputs(" (not needed any more)", stdout);
		else if (o->automatic && kind == LP_OP_INSTALL)
			fputs(" (needed)", stdout);
		putchar('\n');
	}
}

static void show_plan(const struct be_plan *p)
{
	char a[32], b[32];

	show_ops(p, LP_OP_INSTALL, "These packages will be installed:");
	show_ops(p, LP_OP_UPDATE, "These packages will be updated:");
	show_ops(p, LP_OP_ROLLBACK, "These packages go back to an earlier "
				    "version:");
	show_ops(p, LP_OP_REMOVE, "These packages will be removed:");
	show_ops(p, LP_OP_MARK, "These packages are installed already and "
				"will be kept as your own choice:");
	if (p->nkept)
		puts("These dependencies stay:");
	for (size_t i = 0; i < p->nkept; i++) {
		const struct lp_kept *k = p->kept[i];

		printf("  %s", k->name);
		for (size_t n = 0; n < k->needed_by->n; n++)
			printf("%s%s", n ? ", " : ", needed by ",
			       k->needed_by->v[n]);
		if (!k->needed_by->n)
			fputs(g_opt.keep ? ", as you asked" :
					   ", installed by you", stdout);
		putchar('\n');
	}
	if (p->download_size)
		printf("To download: %s.\n", size_text(p->download_size, a));
	if (p->size_change)
		printf("Disk space: %s %s.\n",
		       size_text((uint64_t)(p->size_change < 0 ?
					    -p->size_change :
					    p->size_change), b),
		       p->size_change < 0 ? "will be freed" : "will be used");
}

static int ask(void)
{
	char line[64];

	if (g_opt.yes)
		return 1;
	fputs("Continue? [y/N] ", stdout);
	fflush(stdout);
	return fgets(line, sizeof(line), stdin) &&
	       (line[0] == 'y' || line[0] == 'Y');
}

static int refresh(void)
{
	int r = g_be.refresh(&g_be, on_progress, NULL);

	clear_line();
	return r;
}

/* Plan, show, ask, do. */
static int change(enum be_operation op, char **args, size_t n)
{
	struct lp_source *src = calloc(n + 1, sizeof(*src));
	char **ids = calloc(n + 1, sizeof(*ids));
	struct be_request req = { .op = op, .src = src, .n = n };
	struct be_plan plan = { 0 };
	int r = 0;

	if (!src || !ids) {
		say_error("not enough memory");
		r = 1;
	}
	/* Before the first refresh nothing can be found by name. */
	if (!r && (op == BE_INSTALL || op == BE_UPDATE) &&
	    !g_be.index_time(&g_be)) {
		int names = op == BE_UPDATE;

		for (size_t i = 0; i < n; i++)
			names |= !is_file_arg(args[i]);
		if (names) {
			int s = refresh();

			if (s && s != LP_ENOTFOUND)
				failed(s);
		}
	}
	for (size_t i = 0; i < n && !r; i++) {
		src[i].fd = -1;
		if (op == BE_INSTALL && is_file_arg(args[i])) {
			src[i].fd = open(args[i], O_RDONLY | O_CLOEXEC);
			if (src[i].fd < 0) {
				say_error("%s: %s", args[i], strerror(errno));
				r = 1;
			}
		} else {
			r = find_id(args[i], &ids[i]);
			src[i].id = ids[i];
		}
		if (r)
			n = i + 1;	/* what has to be closed */
	}
	req.flags = (g_opt.keep ? LP_KEEP_DEPENDENCIES : 0) |
		    (g_opt.force ? LP_FORCE_RUNNING : 0) |
		    (g_opt.reinstall ? LP_REINSTALL : 0);
	if (!r) {
		r = g_be.plan(&g_be, &req, &plan);
		if (r) {
			r = failed(r);
		} else {
			show_plan(&plan);
			if (!ask()) {
				puts("Nothing was changed.");
				r = 1;
			} else {
				fflush(stdout);
				r = g_be.execute(&g_be, &plan, on_progress,
						 NULL);
				clear_line();
				if (r)
					r = failed(r);
				else
					puts("Done.");
			}
			g_be.plan_free(&g_be, &plan);
		}
	}
	for (size_t i = 0; src && ids && i < n; i++) {
		if (src[i].fd > 2)
			close(src[i].fd);
		free(ids[i]);
	}
	free(src);
	free(ids);
	return r;
}

/* --- questions ------------------------------------------------------------------------ */

static int list(const char *text)
{
	struct lp_package_list l;
	unsigned what;
	int r;

	what = g_opt.updates ? LP_LIST_UPDATES :
	       g_opt.available ? LP_LIST_AVAILABLE :
	       text ? LP_LIST_INSTALLED | LP_LIST_AVAILABLE :
		      LP_LIST_INSTALLED;
	/* An update of a library is an update too. */
	if (g_opt.libraries || g_opt.updates)
		what |= LP_LIST_LIBRARIES;
	r = g_be.list(&g_be, text, what, &l);
	if (r)
		return failed(r);
	if (g_opt.json)
		putchar('[');
	for (size_t i = 0; i < l.n; i++) {
		const struct lp_package *p = &l.v[i];

		if (g_opt.json) {
			fputs(i ? ",\n" : "\n", stdout);
			json_package(p, NULL);
			continue;
		}
		printf("%-34s %-14s %s", p->id, p->version, p->name);
		if (p->update)
			printf(" [update: %s]", p->available_version);
		if (!g_opt.updates && !g_opt.available && !text) {
			if (p->installed && !p->is_explicit)
				fputs(" (automatic)", stdout);
		} else if (p->installed && !p->update) {
			fputs(" [installed]", stdout);
		}
		putchar('\n');
	}
	if (g_opt.json)
		puts("\n]");
	else if (text && !l.n)
		printf("No package matches \"%s\".\n", text);
	lp_package_list_free(&l);
	return 0;
}

static void info_text(const struct lp_package *p,
		      const struct lp_strings *needed_by)
{
	char buf[32];

	printf("Name:          %s\nId:            %s\nVersion:       %s\n",
	       p->name, p->id, p->version);
	printf("Type:          %s\nSummary:       %s\n", kind_text(p->kind),
	       p->summary);
	if (p->publisher[0])
		printf("Publisher:     %s\n", p->publisher);
	if (p->license[0])
		printf("Licence:       %s\n", p->license);
	if (p->homepage[0])
		printf("Home page:     %s\n", p->homepage);
	if (p->installed_size)
		printf("Size:          %s\n", size_text(p->installed_size,
							buf));
	if (p->installed && p->kind != LP_SYSTEM) {
		time_t t = (time_t)p->install_date;
		char when[64] = "";
		struct tm tm;

		if (localtime_r(&t, &tm))
			strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
		printf("Installed:     %s, %s%s\n", p->installed_version, when,
		       p->is_explicit ? "" : ", for another package");
		if (p->previous_version[0])
			printf("Earlier:       %s (likepkg rollback)\n",
			       p->previous_version);
	} else if (!p->installed) {
		puts("Installed:     no");
	}
	if (p->available)
		printf("Available:     %s, %s to download\n",
		       p->available_version, size_text(p->download_size, buf));
	for (size_t i = 0; i < p->ndeps; i++)
		printf("%s%s%s%s\n", i ? "               " : "Needs:         ",
		       p->deps[i].name, p->deps[i].constraint[0] ? " " : "",
		       p->deps[i].constraint);
	for (size_t i = 0; i < p->nprovides; i++)
		printf("%s%s %s\n", i ? "               " : "Provides:      ",
		       p->provides[i].name, p->provides[i].constraint);
	for (size_t i = 0; i < needed_by->n; i++)
		printf("%s%s\n", i ? "               " : "Needed by:     ",
		       needed_by->v[i]);
	if (p->description[0])
		printf("\n%s\n", p->description);
}

static int info(const char *arg)
{
	struct lp_strings needed_by = { 0 };
	struct lp_package p;
	int r;

	if (is_file_arg(arg)) {
		int fd = open(arg, O_RDONLY | O_CLOEXEC);

		if (fd < 0) {
			say_error("%s: %s", arg, strerror(errno));
			return 1;
		}
		r = g_be.file_info(&g_be, fd, &p);
		close(fd);
	} else {
		char *id;

		r = find_id(arg, &id);
		if (r)
			return r;
		r = g_be.info(&g_be, id, &p, &needed_by);
		free(id);
	}
	if (r)
		return failed(r);
	if (g_opt.json) {
		json_package(&p, &needed_by);
		putchar('\n');
	} else {
		info_text(&p, &needed_by);
	}
	lp_package_free(&p);
	lp_strings_free(&needed_by);
	return 0;
}

static int files(const char *arg)
{
	struct lp_strings s;
	char *id;
	int r = find_id(arg, &id);

	if (r)
		return r;
	r = g_be.files(&g_be, id, &s);
	free(id);
	if (r)
		return failed(r);
	for (size_t i = 0; i < s.n; i++)
		puts(s.v[i]);
	lp_strings_free(&s);
	return 0;
}

static int owner(const char *arg)
{
	char path[PATH_MAX * 2], cwd[PATH_MAX], *id;
	int r;

	if (arg[0] == '/' || g_opt.root || !getcwd(cwd, sizeof(cwd)))
		snprintf(path, sizeof(path), "%s", arg);
	else
		snprintf(path, sizeof(path), "%s/%s",
			 strcmp(cwd, "/") ? cwd : "", arg);
	r = g_be.owner(&g_be, path, &id);
	if (r)
		return failed(r);
	puts(id);
	free(id);
	return 0;
}

static int verify(char **args, size_t n)
{
	int bad = 0;

	for (size_t i = 0; i < (n ? n : 1); i++) {
		struct lp_problem_list l;
		char *id = NULL;
		int r;

		if (n && find_id(args[i], &id))
			return 1;
		r = g_be.verify(&g_be, id, &l);
		free(id);
		if (r)
			return failed(r);
		for (size_t k = 0; k < l.n; k++)
			printf("%s: %s %s\n", l.v[k].id, l.v[k].path,
			       l.v[k].text);
		bad |= l.n != 0;
		lp_problem_list_free(&l);
	}
	if (!bad)
		puts("Everything is as it was installed.");
	return bad;
}

/*
 * Run by init before any other service: silent when there is nothing to
 * do, and quick then: a system without packages is not even touched.
 */
static int recover(void)
{
	int n = 0, r = g_be.recover(&g_be, &n);

	if (r)
		return failed(r);
	if (n)
		puts("likepkg: an interrupted installation was put in order");
	return 0;
}

static int nothing_to_recover(void)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/var/lib/likepkg/transactions",
		 g_opt.root ? g_opt.root : "");
	return access(path, F_OK) != 0 && errno == ENOENT;
}

/* --- the command line -------------------------------------------------------------------- */

enum { ARGS_NONE = 0, ARGS_MANY = 1000000 };

static const struct command {
	const char *name;
	int min, max;
	int writes;
} g_commands[] = {
	{ "install", 1, ARGS_MANY, 1 },
	{ "remove", 1, ARGS_MANY, 1 },
	{ "update", 0, ARGS_MANY, 1 },
	{ "upgrade", 0, 0, 1 },
	{ "rollback", 1, 1, 1 },
	{ "autoremove", 0, 0, 1 },
	{ "refresh", 0, 0, 1 },
	{ "recover", 0, 0, 1 },
	{ "list", 0, 0, 0 },
	{ "search", 1, 1, 0 },
	{ "info", 1, 1, 0 },
	{ "files", 1, 1, 0 },
	{ "owner", 1, 1, 0 },
	{ "verify", 0, ARGS_MANY, 0 },
};

static int run(const char *cmd, char **args, size_t n)
{
	int r;

	if (!strcmp(cmd, "install"))
		return change(BE_INSTALL, args, n);
	if (!strcmp(cmd, "remove"))
		return change(BE_REMOVE, args, n);
	if (!strcmp(cmd, "update"))
		return change(BE_UPDATE, args, n);
	if (!strcmp(cmd, "rollback"))
		return change(BE_ROLLBACK, args, n);
	if (!strcmp(cmd, "autoremove"))
		return change(BE_AUTOREMOVE, args, n);
	if (!strcmp(cmd, "refresh") || !strcmp(cmd, "upgrade")) {
		r = refresh();
		if (r)
			failed(r);
		if (!strcmp(cmd, "refresh"))
			return r != 0;
		/* Without a network the lists at hand still serve. */
		return r && r != LP_ENETWORK ? 1 : change(BE_UPDATE, args, 0);
	}
	if (!strcmp(cmd, "recover"))
		return recover();
	if (!strcmp(cmd, "list"))
		return list(NULL);
	if (!strcmp(cmd, "search"))
		return list(args[0]);
	if (!strcmp(cmd, "info"))
		return info(args[0]);
	if (!strcmp(cmd, "files"))
		return files(args[0]);
	if (!strcmp(cmd, "owner"))
		return owner(args[0]);
	return verify(args, n);
}

static int bad_usage(const char *fmt, const char *arg)
{
	fputs("likepkg: ", stderr);
	fprintf(stderr, fmt, arg);
	fputs("\nTry \"likepkg --help\".\n", stderr);
	return 2;
}

static int set_tool(const char *arg)
{
	const char *path = strchr(arg, '=');
	size_t n = path ? (size_t)(path - arg) : 0;

	if (n == 20 && !strncmp(arg, "glib-compile-schemas", n))
		g_opt.tools.glib_compile_schemas = path + 1;
	else if (n == 20 && !strncmp(arg, "update-mime-database", n))
		g_opt.tools.update_mime_database = path + 1;
	else
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		int *flag;
	} flags[] = {
		{ "--yes", &g_opt.yes },
		{ "-y", &g_opt.yes },
		{ "--keep-dependencies", &g_opt.keep },
		{ "--reinstall", &g_opt.reinstall },
		{ "--force", &g_opt.force },
		{ "--json", &g_opt.json },
		{ "--available", &g_opt.available },
		{ "--updates", &g_opt.updates },
		{ "--libraries", &g_opt.libraries },
	};
	const size_t nflags = sizeof(flags) / sizeof(flags[0]);
	const size_t ncmds = sizeof(g_commands) / sizeof(g_commands[0]);
	const struct command *cmd = NULL;
	struct be_options opt = { .warn = on_warning };
	int n = 0, r, only_args = 0;
	size_t k;

	/* Take the options out; what is left stays in argv[0..n-1]. */
	for (int i = 1; i < argc; i++) {
		char *a = argv[i];

		if (only_args || a[0] != '-' || !a[1]) {
			argv[n++] = a;
			continue;
		}
		if (!strcmp(a, "--")) {
			only_args = 1;
			continue;
		}
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			fputs(g_usage, stdout);
			return 0;
		}
		for (k = 0; k < nflags; k++)
			if (!strcmp(a, flags[k].name))
				break;
		if (k < nflags) {
			*flags[k].flag = 1;
			continue;
		}
		if (strcmp(a, "--root") && strcmp(a, "--keys") &&
		    strcmp(a, "--tool"))
			return bad_usage("unknown option %s", a);
		if (++i == argc)
			return bad_usage("%s needs a value", a);
		if (!strcmp(a, "--root"))
			g_opt.root = argv[i];
		else if (!strcmp(a, "--keys"))
			g_opt.keys = argv[i];
		else if (set_tool(argv[i]))
			return bad_usage("--tool: %s is not NAME=PATH of a "
					 "known tool", argv[i]);
	}
	if (!n) {
		fputs(g_usage, stderr);
		return 2;
	}
	for (k = 0; k < ncmds; k++)
		if (!strcmp(argv[0], g_commands[k].name))
			cmd = &g_commands[k];
	if (!cmd)
		return bad_usage("there is no command %s", argv[0]);
	if (n - 1 < cmd->min || n - 1 > cmd->max)
		return bad_usage("wrong number of names for %s", cmd->name);
	if (!strcmp(cmd->name, "recover") && nothing_to_recover())
		return 0;

	opt.root = g_opt.root;
	opt.keys = g_opt.keys;
	opt.tools = g_opt.tools;
	opt.read_only = !cmd->writes;
	if (g_opt.root || geteuid() == 0) {
		backend_engine(&g_be);
		r = g_be.open(&g_be, &opt);
	} else {
		backend_service(&g_be);
		r = g_be.open(&g_be, &opt);
		if (r && opt.read_only) {
			/* Everybody may read the copy of the records. */
			g_be.close(&g_be);
			backend_engine(&g_be);
			r = g_be.open(&g_be, &opt);
		}
	}
	r = r ? failed(r) : run(cmd->name, argv + 1, (size_t)n - 1);
	g_be.close(&g_be);
	if (fflush(stdout) || ferror(stdout))
		r = r ? r : 1;
	return r;
}
