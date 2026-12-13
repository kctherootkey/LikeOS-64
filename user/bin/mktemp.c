/*
 * mktemp - create a temporary file or directory, safely, and print its name
 *
 *   mktemp [OPTION]... [TEMPLATE]
 *
 * TEMPLATE ends (before an optional --suffix) in at least three X's, which
 * are replaced by random letters and digits; the file is created with
 * O_EXCL (mode 0600), the directory with mkdir (mode 0700), and another
 * name is tried while one exists.  Without TEMPLATE: tmp.XXXXXXXXXX in
 * $TMPDIR, or /tmp.
 *
 *   -d, --directory     create a directory, not a file
 *   -u, --dry-run       create nothing, only print a name (unsafe)
 *   -q, --quiet         no message when it fails
 *   -p DIR, --tmpdir[=DIR]
 *                       TEMPLATE is relative to DIR if given, else to
 *                       $TMPDIR if set, else to /tmp; TEMPLATE may not
 *                       be absolute then
 *   -t                  TEMPLATE is a single file name relative to $TMPDIR,
 *                       else DIR of -p, else /tmp (deprecated)
 *       --suffix=SUFF   append SUFF to TEMPLATE (SUFF may not contain '/')
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PROGRAM_NAME "mktemp"
#define VERSION "1.0"

static const char letters[] =
	"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

static int opt_dir, opt_dry, opt_quiet;

static void usage(FILE *f)
{
	fprintf(f,
		"Usage: " PROGRAM_NAME " [OPTION]... [TEMPLATE]\n"
		"Create a temporary file or directory, safely, and print its name.\n"
		"TEMPLATE must contain at least 3 consecutive 'X's in last component.\n"
		"If TEMPLATE is not specified, use tmp.XXXXXXXXXX, and --tmpdir is implied.\n"
		"Files are created u+rw, and directories u+rwx, minus umask restrictions.\n"
		"\n"
		"  -d, --directory     create a directory, not a file\n"
		"  -u, --dry-run       do not create anything; merely print a name (unsafe)\n"
		"  -q, --quiet         suppress diagnostics about file/dir-creation failure\n"
		"      --suffix=SUFF   append SUFF to TEMPLATE; SUFF must not contain a slash\n"
		"  -p DIR, --tmpdir[=DIR]  interpret TEMPLATE relative to DIR; if DIR is not\n"
		"                      specified, use $TMPDIR if set, else /tmp.  With\n"
		"                      this option, TEMPLATE must not be an absolute name\n"
		"  -t                  interpret TEMPLATE as a single file name component,\n"
		"                      relative to a directory: $TMPDIR, if set; else the\n"
		"                      directory specified via -p; else /tmp [deprecated]\n"
		"      --help          display this help and exit\n"
		"      --version       output version information and exit\n");
}

static void fail(const char *fmt, const char *arg)
{
	if (!opt_quiet) {
		fprintf(stderr, PROGRAM_NAME ": ");
		fprintf(stderr, fmt, arg);
		fputc('\n', stderr);
	}
	exit(1);
}

/* Fill the n characters at p with random letters and digits. */
static void randomize(char *p, size_t n)
{
	unsigned char r[64];
	size_t got = 0;

	while (n) {
		size_t k = n < sizeof(r) ? n : sizeof(r);
		ssize_t g = getrandom(r, k, 0);

		if (g <= 0) {
			/* No entropy source: time and pid, still checked by
			 * O_EXCL / mkdir. */
			unsigned long x = (unsigned long)getpid() * 2654435761ul ^
					  (unsigned long)time(NULL) ^ got;
			for (size_t i = 0; i < k; i++) {
				x = x * 6364136223846793005ul + 1442695040888963407ul;
				r[i] = (unsigned char)(x >> 33);
			}
			g = (ssize_t)k;
		}
		for (ssize_t i = 0; i < g; i++)
			p[i] = letters[r[i] % (sizeof(letters) - 1)];
		p += g;
		n -= (size_t)g;
		got += (size_t)g;
	}
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{ "directory", no_argument, NULL, 'd' },
		{ "dry-run", no_argument, NULL, 'u' },
		{ "quiet", no_argument, NULL, 'q' },
		{ "tmpdir", optional_argument, NULL, 'p' },
		{ "suffix", required_argument, NULL, 'S' },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	const char *tmpdir = NULL, *suffix = NULL, *templ;
	int use_tmpdir = 0, opt_t = 0, c;
	char *name;
	size_t xs, slen, tlen;

	while ((c = getopt_long(argc, argv, "dqup:t", longopts, NULL)) != -1) {
		switch (c) {
		case 'd':
			opt_dir = 1;
			break;
		case 'u':
			opt_dry = 1;
			break;
		case 'q':
			opt_quiet = 1;
			break;
		case 'p':
			use_tmpdir = 1;
			tmpdir = optarg;
			break;
		case 't':
			opt_t = 1;
			use_tmpdir = 1;
			break;
		case 'S':
			suffix = optarg;
			break;
		case 'h':
			usage(stdout);
			return 0;
		case 'V':
			printf(PROGRAM_NAME " " VERSION "\n");
			return 0;
		default:
			fprintf(stderr, "Try '" PROGRAM_NAME
					" --help' for more information.\n");
			return 1;
		}
	}
	if (argc - optind > 1) {
		fprintf(stderr, PROGRAM_NAME ": too many templates\n");
		fprintf(stderr,
			"Try '" PROGRAM_NAME " --help' for more information.\n");
		return 1;
	}
	if (optind < argc) {
		templ = argv[optind];
	} else {
		templ = "tmp.XXXXXXXXXX";
		use_tmpdir = 1;
	}
	if (suffix && strchr(suffix, '/'))
		fail("invalid suffix '%s', contains directory separator",
		     suffix);

	/* Where it goes: with -t $TMPDIR, the -p directory, /tmp; else the
	 * -p directory, $TMPDIR, /tmp. */
	if (use_tmpdir) {
		const char *env = getenv("TMPDIR");

		if (opt_t) {
			if (env && *env)
				tmpdir = env;
			else if (!tmpdir || !*tmpdir)
				tmpdir = "/tmp";
			if (strchr(templ, '/'))
				fail("invalid template, '%s', contains "
				     "directory separator",
				     templ);
		} else {
			if (!tmpdir || !*tmpdir)
				tmpdir = (env && *env) ? env : "/tmp";
			if (templ[0] == '/')
				fail("invalid template, '%s'; with --tmpdir, "
				     "it may not be absolute",
				     templ);
		}
	}

	slen = suffix ? strlen(suffix) : 0;
	tlen = strlen(templ);
	/* Without --suffix, what follows the last X is the suffix. */
	if (!suffix) {
		const char *lx = strrchr(templ, 'X');

		suffix = lx ? lx + 1 : templ + tlen;
		slen = strlen(suffix);
		tlen -= slen;
		if (strchr(suffix, '/'))
			fail("invalid suffix '%s', contains directory separator",
			     suffix);
	}

	name = malloc((tmpdir ? strlen(tmpdir) + 1 : 0) + tlen + slen + 1);
	if (!name)
		fail("%s", strerror(errno));
	name[0] = 0;
	if (tmpdir) {
		strcpy(name, tmpdir);
		if (name[strlen(name) - 1] != '/')
			strcat(name, "/");
	}
	strncat(name, templ, tlen);
	{
		size_t base = strlen(name);
		char *end = name + base;
		char *x = end;

		while (x > name && x[-1] == 'X')
			x--;
		xs = (size_t)(end - x);
		if (xs < 3)
			fail("too few X's in template '%s'", templ);
		if (strchr(x, '/'))
			fail("invalid template '%s'", templ);
		strcpy(end, suffix);
		for (int tries = 0; tries < 100000; tries++) {
			struct stat st;
			int fd;

			randomize(x, xs);
			if (opt_dry) {
				if (lstat(name, &st) == 0)
					continue;
				if (errno != ENOENT)
					break;
				puts(name);
				return 0;
			}
			if (opt_dir) {
				if (mkdir(name, 0700) == 0) {
					puts(name);
					return 0;
				}
			} else {
				fd = open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
				if (fd >= 0) {
					close(fd);
					puts(name);
					return 0;
				}
			}
			if (errno != EEXIST)
				break;
		}
	}
	{
		int e = errno;

		if (!opt_quiet)
			fprintf(stderr,
				PROGRAM_NAME ": failed to create %s via template "
					     "'%s': %s\n",
				opt_dir ? "directory" : "file", templ,
				strerror(e));
	}
	return 1;
}
