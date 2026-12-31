/*
 * setarch - run a program with another personality
 *
 *   setarch [ARCH] [OPTION]... [PROGRAM [ARGUMENT]...]
 *   x86_64 [OPTION]... [PROGRAM [ARGUMENT]...]
 *
 * ARCH is x86_64 or linux64, which is the machine, or linux32, i386 or i686
 * for the 32-bit personality.  It may be left out when an option switches a
 * flag on.  Without PROGRAM the shell is started.
 *
 *   -R, --addr-no-randomize  no random addresses: every start of PROGRAM, and
 *                            of what it starts, has the same address space
 *   -3 -B -F -I -L -S -T -X -Z --uname-2.6  the other flags, see options[]
 *       --4gb                accepted and ignored
 *   -v, --verbose            say what is switched on
 *       --show[=PERSONALITY] print the current (or the given, hexadecimal)
 *                            personality and exit
 *       --list               print the architectures and exit
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/personality.h>
#include <sys/utsname.h>
#include <unistd.h>

#define PROGRAM_NAME "setarch"
#define VERSION "1.0"

#define EXIT_CANNOT_EXEC 126
#define EXIT_NOT_FOUND 127

static const struct arch {
	const char *name;
	unsigned long pers;
	const char *machine; /* what uname() must say then; NULL: anything */
} archs[] = {
	{ "linux32", PER_LINUX32, NULL },
	{ "linux64", PER_LINUX, NULL },
	{ "i386", PER_LINUX32, "i386" },
	{ "i686", PER_LINUX32, "i386" },
	{ "x86_64", PER_LINUX, "x86_64" },
};
#define NARCHS (sizeof(archs) / sizeof(archs[0]))

struct name {
	unsigned long value;
	const char *name;
};

static const struct name types[] = {
	{ PER_LINUX, "PER_LINUX" },
	{ PER_LINUX_32BIT, "PER_LINUX_32BIT" },
	{ PER_LINUX_FDPIC, "PER_LINUX_FDPIC" },
	{ PER_SVR4, "PER_SVR4" },
	{ PER_SVR3, "PER_SVR3" },
	{ PER_SCOSVR3, "PER_SCOSVR3" },
	{ PER_OSR5, "PER_OSR5" },
	{ PER_WYSEV386, "PER_WYSEV386" },
	{ PER_ISCR4, "PER_ISCR4" },
	{ PER_BSD, "PER_BSD" },
	{ PER_SUNOS, "PER_SUNOS" },
	{ PER_XENIX, "PER_XENIX" },
	{ PER_LINUX32, "PER_LINUX32" },
	{ PER_LINUX32_3GB, "PER_LINUX32_3GB" },
	{ PER_IRIX32, "PER_IRIX32" },
	{ PER_IRIXN32, "PER_IRIXN32" },
	{ PER_IRIX64, "PER_IRIX64" },
	{ PER_RISCOS, "PER_RISCOS" },
	{ PER_SOLARIS, "PER_SOLARIS" },
	{ PER_UW7, "PER_UW7" },
	{ PER_OSF4, "PER_OSF4" },
	{ PER_HPUX, "PER_HPUX" },
};

static const struct name flags[] = {
	{ UNAME26, "UNAME26" },
	{ ADDR_NO_RANDOMIZE, "ADDR_NO_RANDOMIZE" },
	{ FDPIC_FUNCPTRS, "FDPIC_FUNCPTRS" },
	{ MMAP_PAGE_ZERO, "MMAP_PAGE_ZERO" },
	{ ADDR_COMPAT_LAYOUT, "ADDR_COMPAT_LAYOUT" },
	{ READ_IMPLIES_EXEC, "READ_IMPLIES_EXEC" },
	{ ADDR_LIMIT_32BIT, "ADDR_LIMIT_32BIT" },
	{ SHORT_INODE, "SHORT_INODE" },
	{ WHOLE_SECONDS, "WHOLE_SECONDS" },
	{ STICKY_TIMEOUTS, "STICKY_TIMEOUTS" },
	{ ADDR_LIMIT_3GB, "ADDR_LIMIT_3GB" },
};

static void usage(FILE *f)
{
	fprintf(f,
		"Usage: " PROGRAM_NAME " [ARCH] [OPTION]... [PROGRAM [ARGUMENT]...]\n"
		"Run PROGRAM, the shell by default, with the personality of ARCH.\n"
		"\n"
		"  -B, --32bit              switch on ADDR_LIMIT_32BIT\n"
		"  -F, --fdpic-funcptrs     switch on FDPIC_FUNCPTRS\n"
		"  -I, --short-inode        switch on SHORT_INODE\n"
		"  -L, --addr-compat-layout switch on ADDR_COMPAT_LAYOUT\n"
		"  -R, --addr-no-randomize  give PROGRAM the same addresses at every start\n"
		"  -S, --whole-seconds      switch on WHOLE_SECONDS\n"
		"  -T, --sticky-timeouts    switch on STICKY_TIMEOUTS\n"
		"  -X, --read-implies-exec  switch on READ_IMPLIES_EXEC\n"
		"  -Z, --mmap-page-zero     switch on MMAP_PAGE_ZERO\n"
		"  -3, --3gb                switch on ADDR_LIMIT_3GB\n"
		"      --4gb                ignored\n"
		"      --uname-2.6          switch on UNAME26\n"
		"  -v, --verbose            say what the options after it switch on\n"
		"      --show[=PERSONALITY] print the current or the given personality and exit\n"
		"      --list               print the architectures and exit\n"
		"  -h, --help               display this help and exit\n"
		"  -V, --version            output version information and exit\n");
}

static int bad_usage(void)
{
	fprintf(stderr, "Try '" PROGRAM_NAME " --help' for more information.\n");
	return EXIT_FAILURE;
}

static void show(unsigned long pers)
{
	int n = 0;
	size_t i;

	/* A type that includes flags is named only as a whole. */
	for (i = 0; i < sizeof(types) / sizeof(types[0]); i++)
		if (pers == types[i].value) {
			printf("%s\n", types[i].name);
			return;
		}
	for (i = 0; i < sizeof(types) / sizeof(types[0]); i++)
		if ((pers & PER_MASK) == types[i].value)
			break;
	if (i < sizeof(types) / sizeof(types[0]))
		printf("%s", types[i].name);
	else
		printf("0x%02lx", pers & PER_MASK);
	pers &= ~(unsigned long)PER_MASK;
	for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
		if (pers & flags[i].value) {
			printf("%s%s", n++ ? " " : " (", flags[i].name);
			pers &= ~flags[i].value;
		}
	if (pers)
		printf("%s0x%08lx", n++ ? " " : " (", pers);
	printf("%s\n", n ? ")" : "");
}

static const struct arch *find_arch(const char *name)
{
	for (size_t i = 0; i < NARCHS; i++)
		if (strcmp(name, archs[i].name) == 0)
			return &archs[i];
	return NULL;
}

/* Is a program told by uname() that this is the machine `arch' stands for? */
static int is_machine(const struct arch *arch)
{
	struct utsname un;

	if (!arch->machine || uname(&un) != 0 ||
	    strcmp(un.machine, arch->machine) == 0)
		return 1;
	/* i386 to i686 are one. */
	return strcmp(arch->machine, "i386") == 0 && un.machine[0] == 'i' &&
	       un.machine[1] >= '3' && un.machine[1] <= '6' &&
	       strcmp(un.machine + 2, "86") == 0;
}

int main(int argc, char **argv)
{
	enum { OPT_SHOW = 256, OPT_LIST, OPT_UNAME26, OPT_4GB };
	static const struct {
		int opt;
		unsigned long flag;
	} options[] = {
		{ '3', ADDR_LIMIT_3GB },     { 'B', ADDR_LIMIT_32BIT },
		{ 'F', FDPIC_FUNCPTRS },     { 'I', SHORT_INODE },
		{ 'L', ADDR_COMPAT_LAYOUT }, { 'R', ADDR_NO_RANDOMIZE },
		{ 'S', WHOLE_SECONDS },	     { 'T', STICKY_TIMEOUTS },
		{ 'X', READ_IMPLIES_EXEC },  { 'Z', MMAP_PAGE_ZERO },
		{ OPT_UNAME26, UNAME26 },
	};
	static const struct option long_opts[] = {
		{ "3gb", no_argument, 0, '3' },
		{ "4gb", no_argument, 0, OPT_4GB },
		{ "32bit", no_argument, 0, 'B' },
		{ "fdpic-funcptrs", no_argument, 0, 'F' },
		{ "short-inode", no_argument, 0, 'I' },
		{ "addr-compat-layout", no_argument, 0, 'L' },
		{ "addr-no-randomize", no_argument, 0, 'R' },
		{ "whole-seconds", no_argument, 0, 'S' },
		{ "sticky-timeouts", no_argument, 0, 'T' },
		{ "read-implies-exec", no_argument, 0, 'X' },
		{ "mmap-page-zero", no_argument, 0, 'Z' },
		{ "uname-2.6", no_argument, 0, OPT_UNAME26 },
		{ "verbose", no_argument, 0, 'v' },
		{ "show", optional_argument, 0, OPT_SHOW },
		{ "list", no_argument, 0, OPT_LIST },
		{ "help", no_argument, 0, 'h' },
		{ "version", no_argument, 0, 'V' },
		{ 0, 0, 0, 0 }
	};
	unsigned long flags_on = 0, pers;
	const char *self = argc > 0 && argv[0] ? argv[0] : PROGRAM_NAME;
	const char *base = strrchr(self, '/');
	const struct arch *arch;
	int verbose = 0;
	int err, c;

	base = base ? base + 1 : self;
	/* Under an architecture's name that is the one meant; otherwise a
	 * first argument that is not an option names it. */
	arch = find_arch(base);
	if (!arch && argc > 1 && argv[1][0] != '-') {
		arch = find_arch(argv[1]);
		if (!arch) {
			fprintf(stderr,
				PROGRAM_NAME ": %s: Unrecognized architecture\n",
				argv[1]);
			return EXIT_FAILURE;
		}
		argv[1] = argv[0];
		argv++;
		argc--;
	}

	while ((c = getopt_long(argc, argv, "+3BFILRSTXZvhV", long_opts,
				NULL)) != -1) {
		size_t i;

		for (i = 0; i < sizeof(options) / sizeof(options[0]); i++)
			if (c == options[i].opt)
				break;
		if (i < sizeof(options) / sizeof(options[0])) {
			unsigned long flag = options[i].flag;

			flags_on |= flag;
			for (i = 0; flags[i].value != flag; i++)
				;
			if (verbose)
				printf("Switching on %s.\n", flags[i].name);
			continue;
		}
		switch (c) {
		case OPT_4GB:
			break;
		case 'v':
			verbose = 1;
			break;
		case OPT_SHOW:
			if (optarg) {
				char *end;
				long v = strtol(optarg, &end, 16);

				if (end == optarg || *end || v < INT_MIN ||
				    v > INT_MAX) {
					fprintf(stderr,
						PROGRAM_NAME ": could not parse personality: '%s'\n",
						optarg);
					return EXIT_FAILURE;
				}
				pers = (unsigned int)v;
			} else {
				int cur = personality(0xffffffffUL);

				if (cur < 0) {
					fprintf(stderr,
						PROGRAM_NAME ": cannot get the current personality: %s\n",
						strerror(errno));
					return EXIT_FAILURE;
				}
				pers = (unsigned long)cur;
			}
			show(pers);
			return EXIT_SUCCESS;
		case OPT_LIST:
			for (size_t i = 0; i < NARCHS; i++)
				printf("%s\n", archs[i].name);
			return EXIT_SUCCESS;
		case 'h':
			usage(stdout);
			return EXIT_SUCCESS;
		case 'V':
			printf(PROGRAM_NAME " (LikeOS) " VERSION "\n");
			return EXIT_SUCCESS;
		default:
			return bad_usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (!arch && !flags_on) {
		fprintf(stderr,
			PROGRAM_NAME ": no architecture argument or personality flags specified\n");
		return EXIT_FAILURE;
	}
	pers = (arch ? arch->pers : PER_LINUX) | flags_on;
	if (personality(pers) < 0) {
		fprintf(stderr,
			PROGRAM_NAME ": failed to set personality: %s\n",
			strerror(errno));
		return EXIT_FAILURE;
	}
	if (arch && !is_machine(arch)) {
		fprintf(stderr,
			PROGRAM_NAME ": Kernel cannot set architecture to %s\n",
			arch->name);
		return EXIT_FAILURE;
	}
	if (verbose) {
		printf("Execute command `%s'.\n", argc ? argv[0] : "/bin/sh");
		fflush(stdout);
	}
	if (!argc) {
		execl("/bin/sh", "-sh", (char *)NULL);
		err = errno;
		fprintf(stderr, PROGRAM_NAME ": failed to execute /bin/sh: %s\n",
			strerror(err));
	} else {
		execvp(argv[0], argv);
		err = errno;
		fprintf(stderr, PROGRAM_NAME ": failed to execute %s: %s\n",
			argv[0], strerror(err));
	}
	return err == ENOENT ? EXIT_NOT_FOUND : EXIT_CANNOT_EXEC;
}
