/*
 * kbench - how long the kernel's everyday operations take.
 *
 *   kbench                print a table
 *   kbench -o FILE        also save the numbers
 *   kbench -c FILE        compare with numbers saved earlier
 *   kbench NAME...        only these tests
 *
 * Every test runs in many short batches.  The number printed is the lower
 * quartile of the batches: the fastest one can be luck (a frequency boost), and
 * the average is spoilt by whatever else the machine did meanwhile.  The
 * spread column says how far the median lies above it; with a large spread,
 * run it again on a quiet machine before believing a difference.
 *
 * The first line says how fast the processor really runs, measured with
 * additions that each take one cycle.  A notebook on battery, or one that got
 * warm, is slower in every test, and that is not the kernel's doing.  When it
 * ran at another speed before, processor cycles are compared as well, and they
 * decide what counts as slower.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PGSZ 4096UL
#define BATCHES 40
#define BATCH_NS 10000000ULL /* how long one batch should take */
#define MANY_MAPS 2000
#define FILE_BYTES (1024 * 1024)

static char self_path[512];
static char file_path[64];
static char *file_buf;
static int file_fd = -1;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void die(const char *what)
{
	fprintf(stderr, "kbench: %s: %s\n", what, strerror(errno));
	exit(1);
}

/* ---- the tests: do the operation n times ---- */

static void t_syscall(unsigned long n)
{
	while (n--)
		(void)getppid();
}

static void t_clock(unsigned long n)
{
	struct timespec ts;

	while (n--)
		clock_gettime(CLOCK_MONOTONIC, &ts);
}

static void t_openclose(unsigned long n)
{
	while (n--) {
		int fd = open(file_path, O_RDONLY);

		if (fd < 0)
			die("open");
		close(fd);
	}
}

static void t_read4k(unsigned long n)
{
	while (n--)
		if (pread(file_fd, file_buf, PGSZ, 0) != (ssize_t)PGSZ)
			die("pread");
}

static void t_read1m(unsigned long n)
{
	while (n--)
		if (pread(file_fd, file_buf, FILE_BYTES, 0) != FILE_BYTES)
			die("pread");
}

static void t_mmap(unsigned long n)
{
	while (n--) {
		void *p = mmap(NULL, PGSZ, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (p == MAP_FAILED)
			die("mmap");
		munmap(p, PGSZ);
	}
}

/* The same with many mappings about, as in a browser. */
static void *many[MANY_MAPS];

static void many_begin(void)
{
	for (int i = 0; i < MANY_MAPS; i++) {
		/* Alternating rights, so that neighbours do not merge. */
		many[i] = mmap(NULL, 2 * PGSZ,
			       (i & 1) ? PROT_READ : PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (many[i] == MAP_FAILED)
			die("mmap");
	}
}

static void many_end(void)
{
	for (int i = 0; i < MANY_MAPS; i++)
		munmap(many[i], 2 * PGSZ);
}

/* One operation is one page: fresh anonymous memory, touched. */
static void t_fault(unsigned long n)
{
	while (n) {
		unsigned long k = n > 1024 ? 1024 : n;
		volatile char *p = mmap(NULL, k * PGSZ, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (p == MAP_FAILED)
			die("mmap");
		for (unsigned long i = 0; i < k; i++)
			p[i * PGSZ] = 1;
		munmap((void *)p, k * PGSZ);
		n -= k;
	}
}

static void t_filefault(unsigned long n)
{
	const unsigned long pages = FILE_BYTES / PGSZ;
	unsigned long sum = 0;

	while (n) {
		unsigned long k = n > pages ? pages : n;
		volatile char *p =
			mmap(NULL, k * PGSZ, PROT_READ, MAP_PRIVATE, file_fd, 0);

		if (p == MAP_FAILED)
			die("mmap");
		for (unsigned long i = 0; i < k; i++)
			sum += (unsigned char)p[i * PGSZ];
		munmap((void *)p, k * PGSZ);
		n -= k;
	}
	__asm__ volatile("" : : "r"(sum));
}

static void reap(pid_t pid)
{
	int st;

	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			die("waitpid");
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		fprintf(stderr, "kbench: child failed (status %#x)\n", st);
		exit(1);
	}
}

static void t_fork(unsigned long n)
{
	while (n--) {
		pid_t pid = fork();

		if (pid < 0)
			die("fork");
		if (pid == 0)
			_exit(0);
		reap(pid);
	}
}

static void t_exec(unsigned long n)
{
	while (n--) {
		pid_t pid = fork();

		if (pid < 0)
			die("fork");
		if (pid == 0) {
			execl(self_path, self_path, "--exit", (char *)NULL);
			_exit(1);
		}
		reap(pid);
	}
}

static void *thread_nop(void *arg)
{
	return arg;
}

static void t_thread(unsigned long n)
{
	while (n--) {
		pthread_t t;

		if (pthread_create(&t, NULL, thread_nop, NULL))
			die("pthread_create");
		pthread_join(t, NULL);
	}
}

static volatile sig_atomic_t got_signal;

static void on_signal(int sig)
{
	(void)sig;
	got_signal = 1;
}

static void t_signal(unsigned long n)
{
	signal(SIGUSR1, on_signal);
	while (n--) {
		got_signal = 0;
		raise(SIGUSR1);
		while (!got_signal)
			;
	}
	signal(SIGUSR1, SIG_DFL);
}

/* One operation is one round trip between two processes. */
static int pp_out = -1, pp_in = -1;
static pid_t pp_pid;

static void echo_loop(int in, int out)
{
	char c;

	while (read(in, &c, 1) == 1)
		if (write(out, &c, 1) != 1)
			break;
	_exit(0);
}

static void pp_end(void)
{
	if (pp_out != pp_in)
		close(pp_in);
	close(pp_out);
	reap(pp_pid);
}

static void pipe_begin(void)
{
	int a[2], b[2];

	if (pipe(a) || pipe(b))
		die("pipe");
	pp_pid = fork();
	if (pp_pid < 0)
		die("fork");
	if (pp_pid == 0) {
		close(a[1]);
		close(b[0]);
		echo_loop(a[0], b[1]);
	}
	close(a[0]);
	close(b[1]);
	pp_out = a[1];
	pp_in = b[0];
}

static void tcp_begin(void)
{
	struct sockaddr_in sa = { .sin_family = AF_INET };
	socklen_t len = sizeof(sa);
	int l = socket(AF_INET, SOCK_STREAM, 0);
	int s;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) ||
	    listen(l, 1) || getsockname(l, (struct sockaddr *)&sa, &len))
		die("loopback socket");
	pp_pid = fork();
	if (pp_pid < 0)
		die("fork");
	if (pp_pid == 0) {
		s = accept(l, NULL, NULL);
		close(l);
		if (s < 0)
			_exit(1);
		echo_loop(s, s);
	}
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0 || connect(s, (struct sockaddr *)&sa, sizeof(sa)))
		die("connect");
	close(l);
	pp_in = pp_out = s;
}

static void t_pingpong(unsigned long n)
{
	char c = 'x';

	while (n--)
		if (write(pp_out, &c, 1) != 1 || read(pp_in, &c, 1) != 1)
			die("ping-pong");
}

/* Two threads taking turns: one operation is one switch each way. */
static pthread_mutex_t turn_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turn_cond = PTHREAD_COND_INITIALIZER;
static int turn;

static void *turn_thread(void *arg)
{
	pthread_mutex_lock(&turn_lock);
	for (;;) {
		while (turn == 0)
			pthread_cond_wait(&turn_cond, &turn_lock);
		if (turn == 2)
			break;
		turn = 0;
		pthread_cond_signal(&turn_cond);
	}
	pthread_mutex_unlock(&turn_lock);
	return arg;
}

static void t_switch(unsigned long n)
{
	pthread_t t;

	turn = 0;
	if (pthread_create(&t, NULL, turn_thread, NULL))
		die("pthread_create");
	pthread_mutex_lock(&turn_lock);
	while (n--) {
		turn = 1;
		pthread_cond_signal(&turn_cond);
		while (turn != 0)
			pthread_cond_wait(&turn_cond, &turn_lock);
	}
	turn = 2;
	pthread_cond_signal(&turn_cond);
	pthread_mutex_unlock(&turn_lock);
	pthread_join(t, NULL);
}

static const struct test {
	const char *name;
	const char *what;
	void (*run)(unsigned long n);
	void (*begin)(void);
	void (*end)(void);
} tests[] = {
	{ "syscall", "shortest system call", t_syscall, NULL, NULL },
	{ "clock", "clock_gettime (vDSO)", t_clock, NULL, NULL },
	{ "openclose", "open + close a file", t_openclose, NULL, NULL },
	{ "read4k", "read 4 KB, cached", t_read4k, NULL, NULL },
	{ "read1m", "read 1 MB, cached", t_read1m, NULL, NULL },
	{ "mmap", "mmap + munmap a page", t_mmap, NULL, NULL },
	{ "mmap2000", "same among 2000 mappings", t_mmap, many_begin,
	  many_end },
	{ "fault", "page fault, new memory", t_fault, NULL, NULL },
	{ "filefault", "page of a mapped file", t_filefault, NULL, NULL },
	{ "fork", "fork + exit + wait", t_fork, NULL, NULL },
	{ "exec", "fork + exec + exit + wait", t_exec, NULL, NULL },
	{ "thread", "create + join a thread", t_thread, NULL, NULL },
	{ "signal", "send + handle a signal", t_signal, NULL, NULL },
	{ "switch", "two threads taking turns", t_switch, NULL, NULL },
	{ "pipe", "pipe round trip", t_pingpong, pipe_begin, pp_end },
	{ "tcp", "loopback TCP round trip", t_pingpong, tcp_begin, pp_end },
};
#define NTESTS (sizeof(tests) / sizeof(tests[0]))

static int by_value(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

/* Nanoseconds for one operation; the spread in percent goes to *spread. */
static double measure(const struct test *t, double *spread)
{
	double v[BATCHES];
	unsigned long n = 1;
	uint64_t t0, d;

	if (t->begin)
		t->begin();
	/* How many operations make a batch.  This also warms everything up. */
	for (;;) {
		t0 = now_ns();
		t->run(n);
		d = now_ns() - t0;
		if (d >= BATCH_NS / 2)
			break;
		n *= d < BATCH_NS / 20 ? 8 : 2;
	}
	for (int i = 0; i < BATCHES; i++) {
		t0 = now_ns();
		t->run(n);
		v[i] = (double)(now_ns() - t0) / (double)n;
	}
	if (t->end)
		t->end();
	qsort(v, BATCHES, sizeof(v[0]), by_value);
	*spread = 100.0 * (v[BATCHES / 2] - v[BATCHES / 4]) / v[BATCHES / 4];
	return v[BATCHES / 4];
}

/* The clock rate under load, in GHz: the best of some short runs, after a
 * while of work in which the processor can get up to speed. */
static double cpu_ghz(void)
{
	const unsigned long rounds = 200000;
	double best = 0;

	for (uint64_t start = now_ns(); now_ns() - start < 300000000ULL;) {
		uint64_t t0 = now_ns(), d;
		unsigned long v = 1, n = rounds;

		/* Each addition needs the result of the one before. */
		while (n--)
			__asm__ volatile("add %0, %0\n\tadd %0, %0\n\t"
					 "add %0, %0\n\tadd %0, %0\n\t"
					 "add %0, %0\n\tadd %0, %0\n\t"
					 "add %0, %0\n\tadd %0, %0\n\t"
					 "add %0, %0\n\tadd %0, %0"
					 : "+r"(v));
		d = now_ns() - t0;
		if (d && 10.0 * rounds / (double)d > best)
			best = 10.0 * rounds / (double)d;
	}
	return best;
}

static double saved[NTESTS];
static double saved_ghz;

static void load_saved(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[128], name[32];
	double v;

	if (!f)
		die(path);
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%31s %lf", name, &v) == 2) {
			if (!strcmp(name, "GHz"))
				saved_ghz = v;
			for (size_t i = 0; i < NTESTS; i++)
				if (!strcmp(name, tests[i].name))
					saved[i] = v;
		}
	fclose(f);
}

static void make_file(void)
{
	snprintf(file_path, sizeof(file_path), "/tmp/kbench.%d", (int)getpid());
	file_buf = malloc(FILE_BYTES);
	file_fd = open(file_path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (!file_buf || file_fd < 0)
		die(file_path);
	memset(file_buf, 'k', FILE_BYTES);
	if (write(file_fd, file_buf, FILE_BYTES) != FILE_BYTES)
		die("write");
}

static pid_t main_pid;

static void remove_file(void)
{
	if (getpid() == main_pid && file_path[0])
		unlink(file_path);
}

int main(int argc, char **argv)
{
	const char *out = NULL, *cmp = NULL;
	FILE *f = NULL;
	ssize_t len;
	double ghz;
	int c, slower = 0, cycles;

	if (argc == 2 && !strcmp(argv[1], "--exit"))
		_exit(0);
	while ((c = getopt(argc, argv, "o:c:h")) != -1) {
		if (c == 'o') {
			out = optarg;
		} else if (c == 'c') {
			cmp = optarg;
		} else {
			fprintf(stderr,
				"usage: kbench [-o FILE] [-c FILE] [NAME...]\n");
			return 2;
		}
	}
	for (int k = optind; k < argc; k++) {
		size_t i = 0;

		while (i < NTESTS && strcmp(argv[k], tests[i].name))
			i++;
		if (i == NTESTS) {
			fprintf(stderr, "kbench: no test \"%s\"\n", argv[k]);
			return 2;
		}
	}
	len = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
	if (len <= 0)
		die("/proc/self/exe");
	self_path[len] = '\0';
	if (cmp)
		load_saved(cmp);
	if (out) {
		f = fopen(out, "w");
		if (!f)
			die(out);
	}
	signal(SIGPIPE, SIG_IGN);
	main_pid = getpid();
	atexit(remove_file);
	make_file();

	ghz = cpu_ghz();
	printf("processor at %.2f GHz", ghz);
	if (saved_ghz > 0)
		printf(" (%.2f GHz before)", saved_ghz);
	printf("\n");
	if (f)
		fprintf(f, "GHz %.3f\n", ghz);
	cycles = saved_ghz > 0 &&
		 (ghz > 1.03 * saved_ghz || ghz < 0.97 * saved_ghz);
	printf("%-10s %-27s %12s %7s%s%s\n", "test", "", "ns", "spread",
	       cmp ? "       before   change" : "", cycles ? "  in cycles" : "");
	for (size_t i = 0; i < NTESTS; i++) {
		double v, spread;
		int wanted = optind >= argc;

		for (int k = optind; k < argc; k++)
			wanted |= !strcmp(argv[k], tests[i].name);
		if (!wanted)
			continue;
		v = measure(&tests[i], &spread);
		printf("%-10s %-27s %12.1f %6.1f%%", tests[i].name,
		       tests[i].what, v, spread);
		if (cmp && saved[i] > 0) {
			double change = 100.0 * (v - saved[i]) / saved[i];
			int bad;

			printf(" %12.1f %+7.1f%%", saved[i], change);
			if (cycles) {
				change = 100.0 * (v * ghz / saved_ghz -
						  saved[i]) / saved[i];
				printf("   %+7.1f%%", change);
			}
			bad = change > 5.0 && change > 2 * spread;
			printf("%s", bad ? "  SLOWER" : "");
			slower += bad;
		}
		printf("\n");
		fflush(stdout);
		if (f)
			fprintf(f, "%s %.3f\n", tests[i].name, v);
	}
	if (f && fclose(f))
		die(out);
	if (cmp)
		printf("%d test%s slower than before\n", slower,
		       slower == 1 ? "" : "s");
	return 0;
}
