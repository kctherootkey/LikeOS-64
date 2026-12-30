/*
 * basename - print file names without their directory and ending
 *
 * Full implementation per the basename(1) manual page: NAME [SUFFIX], and
 * with -a/--multiple or -s/--suffix=SUFFIX any number of names.  Also
 * supports -z/--zero, --help and --version.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <getopt.h>
#include <libgen.h>
#include <stdio.h>
#include <string.h>

#define VERSION "1.0"
#define PROGRAM_NAME "basename"

static void usage(void)
{
	printf("Usage: " PROGRAM_NAME " NAME [SUFFIX]\n"
	       "  or:  " PROGRAM_NAME " OPTION... NAME...\n"
	       "Print NAME without any directory, and without SUFFIX at its end\n"
	       "\n"
	       "  -a, --multiple       every argument is a NAME\n"
	       "  -s, --suffix=SUFFIX  remove SUFFIX at the end; implies -a\n"
	       "  -z, --zero           end each output line with NUL, not newline\n"
	       "      --help     display this help and exit\n"
	       "      --version  output version information and exit\n");
}

static int fail(const char *what, const char *arg)
{
	fprintf(stderr, PROGRAM_NAME ": %s", what);
	if (arg)
		fprintf(stderr, " '%s'", arg);
	fprintf(stderr, "\nTry '" PROGRAM_NAME " --help' for more information.\n");
	return 1;
}

static void print(char *name, const char *suffix, int end)
{
	/* basename() says "." for an empty name; the command prints nothing. */
	char *base = *name ? basename(name) : name;
	size_t len = strlen(base);
	size_t cut = suffix ? strlen(suffix) : 0;

	/* A name that is nothing but the suffix stays, and so does "/". */
	if (cut && cut < len && *base != '/' && !strcmp(base + len - cut, suffix))
		base[len - cut] = '\0';
	fputs(base, stdout);
	putchar(end);
}

int main(int argc, char **argv)
{
	static const struct option longs[] = {
		{ "multiple", no_argument, 0, 'a' },
		{ "suffix", required_argument, 0, 's' },
		{ "zero", no_argument, 0, 'z' },
		{ "help", no_argument, 0, 'H' },
		{ "version", no_argument, 0, 'V' },
		{ 0, 0, 0, 0 },
	};
	const char *suffix = NULL;
	int multiple = 0;
	int end = '\n';
	int c;

	while ((c = getopt_long(argc, argv, "+as:z", longs, NULL)) != -1) {
		switch (c) {
		case 'a':
			multiple = 1;
			break;
		case 's':
			suffix = optarg;
			multiple = 1;
			break;
		case 'z':
			end = '\0';
			break;
		case 'H':
			usage();
			return 0;
		case 'V':
			printf(PROGRAM_NAME " (LikeOS coreutils) " VERSION "\n");
			return 0;
		default:
			return fail("invalid usage", NULL);
		}
	}
	if (optind >= argc)
		return fail("missing operand", NULL);
	if (!multiple) {
		if (argc - optind > 2)
			return fail("extra operand", argv[optind + 2]);
		if (argc - optind == 2)
			suffix = argv[--argc];
	}
	for (; optind < argc; optind++)
		print(argv[optind], suffix, end);
	if (fflush(stdout) || ferror(stdout)) {
		fprintf(stderr, PROGRAM_NAME ": write error\n");
		return 1;
	}
	return 0;
}
