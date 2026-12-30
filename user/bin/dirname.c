/*
 * dirname - print the directory part of file names
 *
 * Full implementation per the dirname(1) manual page: every NAME without its
 * last component; "." when it has no directory.  Supports -z/--zero,
 * --help and --version.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <getopt.h>
#include <libgen.h>
#include <stdio.h>

#define VERSION "1.0"
#define PROGRAM_NAME "dirname"

static void usage(void)
{
	printf("Usage: " PROGRAM_NAME " [OPTION] NAME...\n"
	       "Print each NAME without its last component; '.' if NAME has no '/'\n"
	       "\n"
	       "  -z, --zero     end each output line with NUL, not newline\n"
	       "      --help     display this help and exit\n"
	       "      --version  output version information and exit\n");
}

int main(int argc, char **argv)
{
	static const struct option longs[] = {
		{ "zero", no_argument, 0, 'z' },
		{ "help", no_argument, 0, 'H' },
		{ "version", no_argument, 0, 'V' },
		{ 0, 0, 0, 0 },
	};
	int end = '\n';
	int c;

	while ((c = getopt_long(argc, argv, "+z", longs, NULL)) != -1) {
		switch (c) {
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
			fprintf(stderr, "Try '" PROGRAM_NAME " --help' for more information.\n");
			return 1;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, PROGRAM_NAME ": missing operand\n"
			"Try '" PROGRAM_NAME " --help' for more information.\n");
		return 1;
	}
	for (; optind < argc; optind++) {
		fputs(dirname(argv[optind]), stdout);
		putchar(end);
	}
	if (fflush(stdout) || ferror(stdout)) {
		fprintf(stderr, PROGRAM_NAME ": write error\n");
		return 1;
	}
	return 0;
}
