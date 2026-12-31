// LikeOS - exectest: execve() in a process with more than one thread
//
// Copyright (C) 2026 The LikeOS Project

/*
 * NAME
 *   exectest - check execve() from a multi-threaded process
 *
 * SYNOPSIS
 *   exectest
 *
 * DESCRIPTION
 *   Every case forks a child that starts threads and then execs this
 *   program again as "exectest --probe ...".  The probe looks at the
 *   process it finds itself in and writes one report line into a pipe;
 *   the test reads it, checks what it can see from outside, and checks
 *   the exit status.  Every check prints a PASS or FAIL line; the last
 *   line counts them, and the exit status is 0 only when nothing failed.
 *
 *    1. exec from the main thread while six threads are blocked (futex,
 *       pipe read, sleep), loop in a system call or in user code: the
 *       probe is the only thread, keeps pid and parent, keeps a plain
 *       descriptor and loses a close-on-exec one, keeps its flock(2) and
 *       fcntl(2) locks (seen from the test), handlers become default but
 *       ignored signals stay ignored, the alternate signal stack is off,
 *       a signal sent to a dead thread is gone, one sent to the process
 *       is still pending, and the dead threads' clear_child_tid was not
 *       written into the new image.
 *    2. exec from a thread other than the main one: the same, and the
 *       pid is the old process id, the parent gets no SIGCHLD and no
 *       wait status until the probe ends, then exactly one; kill() on
 *       the pid reaches the probe.  Also with the main thread already
 *       gone (a thread exit of its own, the process living on).
 *    3. three threads and the main thread exec at the same moment:
 *       exactly one probe runs.
 *    4. exec racing exit_group(): either the probe runs and exits 0, or
 *       the process exits with the exit_group() status; nothing else.
 *    5. exec while other threads fork() and create threads in a loop:
 *       no thread is left behind in the probe.
 *    6. a fatal signal during the exec: from outside while the exec
 *       waits for a thread held in vfork(), from outside at random
 *       moments, and raised by a thread of the process itself.  The
 *       process ends with that signal, or the probe runs; never a hang.
 *    8. exec from a thread of a traced process (PTRACE_O_TRACECLONE and
 *       PTRACE_O_TRACEEXEC), every thread stopping at each system call:
 *       the exec completes, the tracer sees PTRACE_EVENT_EXEC for the
 *       process and the program it ran exits 0, never a hang.  Also with
 *       one thread left in its trace stop when the exec kills it.
 *
 *   /proc/self/task is counted only where it exists.  The clear_child_tid
 *   check needs the new image at the old addresses, so the program first
 *   turns address space randomisation off for itself and starts over; the
 *   check is reported as skipped where that is not possible.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_pass, g_fail;
static const char *g_argv0;
static char g_lockpath[512];

#define CHECK(c, ...)                                               \
	do {                                                        \
		if (c) {                                            \
			g_pass++;                                   \
			printf("PASS ");                            \
		} else {                                            \
			g_fail++;                                   \
			printf("FAIL (line %d) ", __LINE__);        \
		}                                                   \
		printf(__VA_ARGS__);                                \
		printf("\n");                                       \
		fflush(stdout);                                     \
	} while (0)

/* Written by the kernel only if a dead thread's clear_child_tid reaches
 * the new image: they live in .data and start non-zero. */
#define CANARY 0x5a5a5a5a
static volatile int g_canary = CANARY;
static volatile int g_canary2 = CANARY;

/* Probe report bits. */
#define R_PID       0x0001 /* getpid() is not the expected pid */
#define R_TID       0x0002 /* gettid() != getpid() */
#define R_PPID      0x0004 /* getppid() is not the expected parent */
#define R_TASKS     0x0008 /* more than one entry in /proc/self/task */
#define R_KEEPFD    0x0010 /* the plain descriptor is gone */
#define R_CLOEXEC   0x0020 /* the close-on-exec descriptor survived */
#define R_CANARY    0x0040 /* clear_child_tid written into the new image */
#define R_DISP      0x0080 /* SIGUSR2 not ignored or SIGHUP not default */
#define R_ALTSTACK  0x0100 /* alternate signal stack still on */
#define R_THRSIG    0x0200 /* signal to a dead thread still pending */
#define R_PROCSIG   0x0400 /* signal to the process lost */
#define R_GO        0x0800 /* SIGUSR1 never came */

/* Probe flags (what the case set up for it to check). */
#define F_WAIT      0x01 /* wait for SIGUSR1 before exiting */
#define F_SIGS      0x02 /* check dispositions, alt stack, pending sigs */
#define F_REAP      0x04 /* reap children it inherited */

static void msleep(int ms)
{
	usleep((unsigned)ms * 1000u);
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int gettid_(void)
{
	return (int)syscall(SYS_gettid);
}

/* Number of entries in /proc/self/task, -1 if it does not exist. */
static int count_tasks(void)
{
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	int n = 0;

	if (!d)
		return -1;
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	closedir(d);
	return n;
}

/* ------------------------------------------------------------------ */
/* The probe: what the exec'd image checks about itself.              */

static int probe_main(int argc, char **argv)
{
	/* --probe TAG FLAGS PID PPID REPORTFD KEEPFD CLOEXECFD CANARYADDR */
	sigset_t go, pend;
	struct sigaction sa;
	stack_t ss;
	const char *tag;
	int flags, pid, ppid, rfd, keepfd, cxfd, bits = 0, tasks, tasks2;
	int canary_checked = 0;
	unsigned long addr;
	char line[256];

	if (argc < 10)
		return 100;
	tag = argv[2];
	flags = atoi(argv[3]);
	pid = atoi(argv[4]);
	ppid = atoi(argv[5]);
	rfd = atoi(argv[6]);
	keepfd = atoi(argv[7]);
	cxfd = atoi(argv[8]);
	addr = strtoul(argv[9], NULL, 16);

	sigemptyset(&go);
	sigaddset(&go, SIGUSR1);
	sigprocmask(SIG_BLOCK, &go, NULL);
	alarm(30);

	if (pid > 0 && getpid() != pid)
		bits |= R_PID;
	if (gettid_() != getpid())
		bits |= R_TID;
	if (ppid > 0 && getppid() != ppid)
		bits |= R_PPID;
	if (keepfd >= 0 && fcntl(keepfd, F_GETFD) < 0)
		bits |= R_KEEPFD;
	if (cxfd >= 0 && (fcntl(cxfd, F_GETFD) >= 0 || errno != EBADF))
		bits |= R_CLOEXEC;
	if (addr == (unsigned long)(uintptr_t)&g_canary) {
		canary_checked = 1;
		if (g_canary != CANARY || g_canary2 != CANARY)
			bits |= R_CANARY;
	}
	if (flags & F_SIGS) {
		if (sigaction(SIGUSR2, NULL, &sa) != 0 ||
		    sa.sa_handler != SIG_IGN)
			bits |= R_DISP;
		if (sigaction(SIGHUP, NULL, &sa) != 0 ||
		    sa.sa_handler != SIG_DFL)
			bits |= R_DISP;
		if (sigaltstack(NULL, &ss) != 0 || !(ss.ss_flags & SS_DISABLE))
			bits |= R_ALTSTACK;
		sigemptyset(&pend);
		sigpending(&pend);
		if (sigismember(&pend, SIGURG))
			bits |= R_THRSIG;
		if (!sigismember(&pend, SIGWINCH))
			bits |= R_PROCSIG;
	}
	tasks = count_tasks();
	msleep(30);
	tasks2 = count_tasks();
	if (tasks > 1 || tasks2 > 1)
		bits |= R_TASKS;

	snprintf(line, sizeof(line), "P %s %d %d %d %d\n", tag, bits,
		 canary_checked, tasks, tasks2);
	if (write(rfd, line, strlen(line)) < 0)
		return 101;

	if (flags & F_WAIT) {
		struct timespec to = { 20, 0 };
		siginfo_t si;

		if (sigtimedwait(&go, &si, &to) != SIGUSR1)
			return 102;
	}
	if (flags & F_REAP)
		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
	return bits ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* The exec'ing side.                                                 */

struct exec_args {
	const char *tag;
	int flags;
	int pid, ppid, rfd, keepfd, cxfd;
};

static void do_exec(const struct exec_args *a)
{
	char f[16], pid[16], ppid[16], rfd[16], kfd[16], cfd[16], ad[32];
	char *argv[12];

	snprintf(f, sizeof(f), "%d", a->flags);
	snprintf(pid, sizeof(pid), "%d", a->pid);
	snprintf(ppid, sizeof(ppid), "%d", a->ppid);
	snprintf(rfd, sizeof(rfd), "%d", a->rfd);
	snprintf(kfd, sizeof(kfd), "%d", a->keepfd);
	snprintf(cfd, sizeof(cfd), "%d", a->cxfd);
	snprintf(ad, sizeof(ad), "%lx", (unsigned long)(uintptr_t)&g_canary);
	argv[0] = (char *)g_argv0;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)a->tag;
	argv[3] = f;
	argv[4] = pid;
	argv[5] = ppid;
	argv[6] = rfd;
	argv[7] = kfd;
	argv[8] = cfd;
	argv[9] = ad;
	argv[10] = NULL;
	execv(g_argv0, argv);
	_exit(120);
}

/* Threads that sit somewhere until the exec kills them. */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_never;
static int g_idle_pipe[2] = { -1, -1 };
static volatile int g_stop;

static void *th_futex(void *p)
{
	(void)p;
	pthread_mutex_lock(&g_mx);
	while (!g_never)
		pthread_cond_wait(&g_cv, &g_mx);
	pthread_mutex_unlock(&g_mx);
	return NULL;
}

static void *th_pipe(void *p)
{
	char c;

	(void)p;
	while (read(g_idle_pipe[0], &c, 1) != 0)
		;
	return NULL;
}

static void *th_sleep(void *p)
{
	(void)p;
	for (;;)
		sleep(100);
	return NULL;
}

static void *th_sysloop(void *p)
{
	(void)p;
	while (!g_stop)
		(void)getppid();
	return NULL;
}

static void *th_spin(void *p)
{
	volatile unsigned long n = 0;

	(void)p;
	while (!g_stop)
		n++;
	return NULL;
}

/* Points its clear_child_tid at g_canary2, takes a signal it blocks
 * (pending on this thread only), then sleeps. */
static volatile int g_marked_tid;

static void *th_marked(void *p)
{
	(void)p;
	syscall(SYS_set_tid_address, &g_canary2);
	g_marked_tid = gettid_();
	for (;;)
		pause();
	return NULL;
}

static void hup_handler(int s)
{
	(void)s;
}

/* Things the probe checks with F_SIGS, set up from the main thread before
 * any thread starts (the mask is inherited by the threads). */
static void setup_signals(void)
{
	static char altstk[65536];
	stack_t ss;
	sigset_t m;

	signal(SIGUSR2, SIG_IGN);
	signal(SIGHUP, hup_handler);
	ss.ss_sp = altstk;
	ss.ss_size = sizeof(altstk);
	ss.ss_flags = 0;
	sigaltstack(&ss, NULL);
	sigemptyset(&m);
	sigaddset(&m, SIGURG);
	sigaddset(&m, SIGWINCH);
	sigprocmask(SIG_BLOCK, &m, NULL);
}

/* The thread-directed and the process-directed pending signal, once the
 * marked thread runs. */
static void send_pending_signals(void)
{
	long t0 = now_ms();

	while (!g_marked_tid && now_ms() - t0 < 5000)
		msleep(1);
	syscall(SYS_tgkill, getpid(), g_marked_tid, SIGURG);
	kill(getpid(), SIGWINCH);
}

static void start_idle_threads(void)
{
	void *(*fn[])(void *) = { th_futex, th_pipe, th_sleep, th_sysloop,
				  th_spin, th_marked };
	pthread_t t;

	if (pipe(g_idle_pipe) != 0)
		_exit(121);
	for (unsigned i = 0; i < sizeof(fn) / sizeof(fn[0]); i++)
		if (pthread_create(&t, NULL, fn[i], NULL) != 0)
			_exit(122);
}

/* Lock file: an flock(2) lock on the whole file and an fcntl(2) lock on
 * bytes 0-9, both taken by the child before the exec. */
static int take_locks(void)
{
	struct flock fl;
	int fd = open(g_lockpath, O_RDWR | O_CREAT, 0644);

	if (fd < 0)
		_exit(123);
	if (flock(fd, LOCK_EX | LOCK_NB) != 0)
		_exit(124);
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	fl.l_len = 10;
	if (fcntl(fd, F_SETLK, &fl) != 0)
		_exit(125);
	return fd;
}

/* From the test: who holds the locks on the lock file (0 if nobody), and
 * whether flock() is taken. */
static int fcntl_holder(void)
{
	struct flock fl;
	int fd = open(g_lockpath, O_RDWR);
	int r;

	if (fd < 0)
		return -1;
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	fl.l_len = 10;
	r = fcntl(fd, F_GETLK, &fl);
	close(fd);
	if (r != 0)
		return -1;
	return fl.l_type == F_UNLCK ? 0 : (int)fl.l_pid;
}

static int flock_taken(void)
{
	int fd = open(g_lockpath, O_RDWR);
	int r;

	if (fd < 0)
		return -1;
	r = flock(fd, LOCK_EX | LOCK_NB);
	r = (r != 0 && errno == EWOULDBLOCK) ? 1 : 0;
	close(fd);
	return r;
}

/* ------------------------------------------------------------------ */
/* The test side.                                                     */

/* Reads the report pipe until a newline (want_eof 0) or end of file
 * (want_eof 1), at most `ms' milliseconds.  Returns the bytes read. */
static int read_report(int fd, char *buf, int cap, int ms, int want_eof)
{
	long end = now_ms() + ms;
	int n = 0;

	buf[0] = 0;
	while (n < cap - 1) {
		struct pollfd p = { fd, POLLIN, 0 };
		long left = end - now_ms();
		ssize_t r;

		if (left <= 0)
			break;
		if (poll(&p, 1, (int)left) <= 0)
			break;
		r = read(fd, buf + n, (size_t)(cap - 1 - n));
		if (r <= 0)
			break;
		n += (int)r;
		buf[n] = 0;
		if (!want_eof && strchr(buf, '\n'))
			break;
	}
	return n;
}

/* waitpid() with a limit; on timeout the child is killed and -2 is
 * returned (a hang). */
static int wait_limited(pid_t pid, int *st, int ms)
{
	long end = now_ms() + ms;

	for (;;) {
		pid_t r = waitpid(pid, st, WNOHANG);

		if (r == pid)
			return 0;
		if (r < 0)
			return -1;
		if (now_ms() > end) {
			kill(pid, SIGKILL);
			waitpid(pid, st, 0);
			return -2;
		}
		msleep(2);
	}
}

static int count_lines(const char *buf, char tags[8])
{
	int n = 0;

	for (const char *p = buf; (p = strstr(p, "P ")) != NULL; p += 2) {
		if (n < 8)
			tags[n] = p[2];
		n++;
	}
	return n;
}

struct report {
	char tag[8];
	int bits, canary, tasks, tasks2;
};

static int parse_report(const char *buf, struct report *r)
{
	memset(r, 0, sizeof(*r));
	return sscanf(buf, "P %7s %d %d %d %d", r->tag, &r->bits, &r->canary,
		      &r->tasks, &r->tasks2) == 5;
}

static void print_bits(int bits)
{
	static const char *names[] = { "pid", "tid", "ppid", "tasks", "keepfd",
				       "cloexec", "canary", "disposition",
				       "altstack", "thread-signal",
				       "process-signal", "go" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (bits & (1 << i))
			printf(" %s", names[i]);
}

/* ---- case 1 and 2: one exec, everything checked ---- */

static volatile sig_atomic_t g_sigchld;

static void on_sigchld(int s)
{
	(void)s;
	g_sigchld++;
}

struct full_case {
	const char *name;
	int from_thread;  /* exec from a thread, not the main one */
	int leader_gone;  /* the main thread pthread_exit()s first */
};

static int g_full_rfd;
static int g_full_pid, g_full_ppid, g_full_keep, g_full_cx;

static void *th_exec_full(void *p)
{
	struct exec_args a = { "T", F_WAIT | F_SIGS, 0, 0, 0, 0, 0 };

	(void)p;
	msleep(50); /* the main thread is parked or gone by now */
	syscall(SYS_set_tid_address, &g_canary);
	a.pid = g_full_pid;
	a.ppid = g_full_ppid;
	a.rfd = g_full_rfd;
	a.keepfd = g_full_keep;
	a.cxfd = g_full_cx;
	do_exec(&a);
	return NULL;
}

static void full_child(const struct full_case *c, int rfd)
{
	pthread_t t;

	setup_signals();
	start_idle_threads();
	send_pending_signals();
	g_full_rfd = rfd;
	g_full_pid = getpid();
	g_full_ppid = getppid();
	g_full_keep = take_locks();
	g_full_cx = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (!c->from_thread) {
		struct exec_args a = { "M", F_WAIT | F_SIGS, g_full_pid,
				       g_full_ppid, rfd, g_full_keep,
				       g_full_cx };

		msleep(20); /* the threads are where they block */
		do_exec(&a);
	}
	if (pthread_create(&t, NULL, th_exec_full, NULL) != 0)
		_exit(126);
	/* Only this thread ends (pthread_exit() in the main thread may end
	 * the whole process). */
	if (c->leader_gone)
		syscall(SYS_exit, 0);
	for (;;)
		pause();
}

static void t_full(const struct full_case *c)
{
	struct sigaction sa, old;
	struct report r;
	char buf[512];
	int pfd[2], st = 0, w, chld_before_go, holder, taken;
	pid_t pid;

	printf("-- %s\n", c->name);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigchld;
	sigaction(SIGCHLD, &sa, &old);
	g_sigchld = 0;

	if (pipe(pfd) != 0) {
		CHECK(0, "pipe: %s", strerror(errno));
		return;
	}
	pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		full_child(c, pfd[1]);
		_exit(127);
	}
	close(pfd[1]);
	read_report(pfd[0], buf, sizeof(buf), 10000, 0);
	CHECK(parse_report(buf, &r), "%s: probe report (\"%.*s\")", c->name,
	      (int)strcspn(buf, "\n"), buf);
	if (r.tag[0]) {
		printf("     probe: tag %s, tasks %d/%d, clear_child_tid %s,"
		       " bits %d", r.tag, r.tasks, r.tasks2,
		       r.canary ? "checked" : "skipped (layout differs)",
		       r.bits);
		print_bits(r.bits);
		printf("\n");
	}
	CHECK(r.tag[0] && r.bits == 0, "%s: the probe's checks", c->name);
	CHECK(r.tag[0] == (c->from_thread ? 'T' : 'M'),
	      "%s: the exec'ing thread is the one that runs", c->name);

	/* While the probe waits: nothing reported to the parent yet. */
	msleep(20);
	w = waitpid(-1, &st, WNOHANG);
	chld_before_go = g_sigchld;
	CHECK(w == 0, "%s: no wait status before the probe ends (%d)",
	      c->name, w);
	CHECK(chld_before_go == 0, "%s: no SIGCHLD before the probe ends (%d)",
	      c->name, (int)chld_before_go);
	holder = fcntl_holder();
	taken = flock_taken();
	CHECK(holder == pid, "%s: fcntl lock kept by pid %d (holder %d)",
	      c->name, (int)pid, holder);
	CHECK(taken == 1, "%s: flock lock kept", c->name);

	CHECK(kill(pid, SIGUSR1) == 0, "%s: kill() reaches pid %d", c->name,
	      (int)pid);
	w = wait_limited(pid, &st, 10000);
	CHECK(w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "%s: probe exit status 0 (wait %d, status 0x%x)", c->name, w, st);
	msleep(20);
	CHECK(g_sigchld == 1, "%s: exactly one SIGCHLD (%d)", c->name,
	      (int)g_sigchld);
	CHECK(waitpid(-1, &st, WNOHANG) < 0 && errno == ECHILD,
	      "%s: no other child to wait for", c->name);
	CHECK(fcntl_holder() == 0 && flock_taken() == 0,
	      "%s: locks released at the probe's exit", c->name);
	close(pfd[0]);
	sigaction(SIGCHLD, &old, NULL);
}

/* ---- case 3: several threads exec at once ---- */

static pthread_barrier_t g_bar;
static int g_race_rfd;

static void *th_exec_race(void *p)
{
	struct exec_args a = { (const char *)p, F_REAP, 0, 0, 0, -1, -1 };

	a.rfd = g_race_rfd;
	pthread_barrier_wait(&g_bar);
	do_exec(&a);
	return NULL;
}

static void t_concurrent(void)
{
	int ok = 0, bad = 0, hangs = 0;

	printf("-- concurrent execs\n");
	for (int it = 0; it < 25; it++) {
		char buf[256], tags[8];
		int pfd[2], st = 0, n, w;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			static const char *tg[] = { "A", "B", "C" };
			struct exec_args a = { "M", F_REAP, 0, 0, 0, -1, -1 };
			pthread_t t;

			close(pfd[0]);
			g_race_rfd = pfd[1];
			a.rfd = pfd[1];
			pthread_barrier_init(&g_bar, NULL, 4);
			for (int i = 0; i < 3; i++)
				pthread_create(&t, NULL, th_exec_race,
					       (void *)tg[i]);
			start_idle_threads();
			pthread_barrier_wait(&g_bar);
			do_exec(&a);
		}
		close(pfd[1]);
		w = wait_limited(pid, &st, 10000);
		read_report(pfd[0], buf, sizeof(buf), 2000, 1);
		close(pfd[0]);
		n = count_lines(buf, tags);
		if (w == -2)
			hangs++;
		if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && n == 1)
			ok++;
		else {
			bad++;
			printf("     iteration %d: wait %d status 0x%x, %d probe"
			       " lines\n", it, w, st, n);
		}
	}
	CHECK(bad == 0 && hangs == 0,
	      "4 simultaneous execs: exactly one probe each time (%d ok, %d bad,"
	      " %d hung)", ok, bad, hangs);
}

/* ---- case 4: exec against exit_group() ---- */

static int g_delay_us;

static void *th_exit_group(void *p)
{
	(void)p;
	pthread_barrier_wait(&g_bar);
	if (g_delay_us)
		usleep((unsigned)g_delay_us);
	syscall(SYS_exit_group, 7);
	return NULL;
}

static void t_exit_group(void)
{
	int execd = 0, exited = 0, bad = 0;

	printf("-- exec against exit_group\n");
	for (int it = 0; it < 60; it++) {
		char buf[256], tags[8];
		int pfd[2], st = 0, n, w;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			struct exec_args a = { "M", 0, 0, 0, 0, -1, -1 };
			pthread_t t;

			close(pfd[0]);
			a.rfd = pfd[1];
			g_delay_us = (it % 3) * 200;
			pthread_barrier_init(&g_bar, NULL, 2);
			start_idle_threads();
			pthread_create(&t, NULL, th_exit_group, NULL);
			pthread_barrier_wait(&g_bar);
			if (it % 2)
				usleep(300);
			do_exec(&a);
		}
		close(pfd[1]);
		w = wait_limited(pid, &st, 10000);
		read_report(pfd[0], buf, sizeof(buf), 2000, 1);
		close(pfd[0]);
		n = count_lines(buf, tags);
		if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && n == 1)
			execd++;
		else if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 7 &&
			 n == 0)
			exited++;
		else {
			bad++;
			printf("     iteration %d: wait %d status 0x%x, %d probe"
			       " lines\n", it, w, st, n);
		}
	}
	CHECK(bad == 0, "exec vs exit_group: probe ran %d times, exit_group"
	      " won %d times, %d other outcomes", execd, exited, bad);
}

/* ---- case 5: exec while threads fork and clone ---- */

static void *th_forker(void *p)
{
	(void)p;
	for (;;) {
		pid_t c = fork();

		if (c == 0)
			_exit(0);
		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
	}
	return NULL;
}

static void *th_noop(void *p)
{
	return p;
}

static void *th_cloner(void *p)
{
	(void)p;
	for (;;) {
		pthread_t t;

		if (pthread_create(&t, NULL, th_noop, NULL) == 0)
			pthread_join(t, NULL);
	}
	return NULL;
}

static void *th_cloner_detached(void *p)
{
	pthread_attr_t at;

	(void)p;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	for (;;) {
		pthread_t t;

		if (pthread_create(&t, &at, th_noop, NULL) != 0)
			usleep(100);
	}
	return NULL;
}

static void t_fork_clone(void)
{
	int ok = 0, bad = 0;

	printf("-- exec while threads fork and clone\n");
	for (int it = 0; it < 20; it++) {
		char buf[256];
		struct report r;
		int pfd[2], st = 0, w;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			struct exec_args a = { "M", F_REAP, 0, 0, 0, -1, -1 };
			pthread_t t;

			close(pfd[0]);
			a.rfd = pfd[1];
			a.pid = getpid();
			pthread_create(&t, NULL, th_forker, NULL);
			pthread_create(&t, NULL, th_forker, NULL);
			pthread_create(&t, NULL, th_cloner, NULL);
			pthread_create(&t, NULL, th_cloner_detached, NULL);
			msleep(10 + it % 5);
			do_exec(&a);
		}
		close(pfd[1]);
		w = wait_limited(pid, &st, 15000);
		read_report(pfd[0], buf, sizeof(buf), 3000, 1);
		close(pfd[0]);
		if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
		    parse_report(buf, &r) && r.bits == 0)
			ok++;
		else {
			bad++;
			printf("     iteration %d: wait %d status 0x%x, report"
			       " \"%.*s\"\n", it, w, st,
			       (int)strcspn(buf, "\n"), buf);
		}
	}
	CHECK(bad == 0, "exec during fork/clone loops: one thread left each"
	      " time (%d ok, %d bad)", ok, bad);
}

/* ---- case 6: fatal signals during the exec ---- */

static void *th_vforker(void *p)
{
	(void)p;
	pthread_barrier_wait(&g_bar);
	if (vfork() == 0) {
		usleep(400000);
		_exit(0);
	}
	for (;;)
		pause();
	return NULL;
}

/* The exec has to wait for a thread held in vfork(); a SIGTERM from the
 * test lands in that wait (or, where the vfork parent can be killed at
 * once, in the probe that waits for SIGUSR1).  The process ends with
 * SIGTERM. */
static void t_signal_vfork(void)
{
	int bad = 0;

	printf("-- fatal signal while the exec waits\n");
	for (int it = 0; it < 3; it++) {
		char buf[256], tags[8];
		int pfd[2], st = 0, w;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			struct exec_args a = { "M", F_WAIT, 0, 0, 0, -1, -1 };
			pthread_t t;

			close(pfd[0]);
			a.rfd = pfd[1];
			pthread_barrier_init(&g_bar, NULL, 2);
			start_idle_threads();
			pthread_create(&t, NULL, th_vforker, NULL);
			pthread_barrier_wait(&g_bar);
			msleep(50);
			do_exec(&a);
		}
		close(pfd[1]);
		msleep(200);
		kill(pid, SIGTERM);
		w = wait_limited(pid, &st, 10000);
		read_report(pfd[0], buf, sizeof(buf), 2000, 1);
		close(pfd[0]);
		printf("     iteration %d: %d probe lines\n", it,
		       count_lines(buf, tags));
		if (!(w == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)) {
			bad++;
			printf("     iteration %d: wait %d status 0x%x\n", it, w,
			       st);
		}
	}
	CHECK(bad == 0, "SIGTERM during the exec wait ends the process with"
	      " SIGTERM (%d bad)", bad);
}

/* SIGKILL or SIGTERM from outside at a random moment around the exec. */
static void t_signal_random(void)
{
	int killed = 0, execd = 0, bad = 0;

	printf("-- fatal signal from outside at random moments\n");
	srand(12345);
	for (int it = 0; it < 40; it++) {
		char buf[256], tags[8];
		int pfd[2], st = 0, n, w, sig = (it & 1) ? SIGTERM : SIGKILL;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			struct exec_args a = { "M", 0, 0, 0, 0, -1, -1 };

			close(pfd[0]);
			a.rfd = pfd[1];
			start_idle_threads();
			msleep(5);
			do_exec(&a);
		}
		close(pfd[1]);
		usleep(2000 + (unsigned)(rand() % 40000));
		kill(pid, sig);
		w = wait_limited(pid, &st, 10000);
		read_report(pfd[0], buf, sizeof(buf), 2000, 1);
		close(pfd[0]);
		n = count_lines(buf, tags);
		if (w == 0 && WIFSIGNALED(st) && WTERMSIG(st) == sig)
			killed++;
		else if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
			 n == 1)
			execd++;
		else {
			bad++;
			printf("     iteration %d: signal %d, wait %d status"
			       " 0x%x, %d probe lines\n", it, sig, w, st, n);
		}
	}
	CHECK(bad == 0, "outside signal vs exec: killed %d, probe ran %d,"
	      " %d other outcomes", killed, execd, bad);
}

/* A thread of the process raises SIGTERM (default action) while the main
 * thread execs. */
static void *th_raise(void *p)
{
	(void)p;
	pthread_barrier_wait(&g_bar);
	if (g_delay_us)
		usleep((unsigned)g_delay_us);
	syscall(SYS_tgkill, getpid(), gettid_(), SIGTERM);
	for (;;)
		pause();
	return NULL;
}

static void t_signal_inside(void)
{
	int killed = 0, execd = 0, bad = 0;

	printf("-- fatal signal raised by a thread during the exec\n");
	for (int it = 0; it < 40; it++) {
		char buf[256], tags[8];
		int pfd[2], st = 0, n, w;
		pid_t pid;

		if (pipe(pfd) != 0)
			break;
		pid = fork();
		if (pid == 0) {
			struct exec_args a = { "M", 0, 0, 0, 0, -1, -1 };
			pthread_t t;

			close(pfd[0]);
			a.rfd = pfd[1];
			g_delay_us = (it % 4) * 150;
			pthread_barrier_init(&g_bar, NULL, 2);
			start_idle_threads();
			pthread_create(&t, NULL, th_raise, NULL);
			pthread_barrier_wait(&g_bar);
			do_exec(&a);
		}
		close(pfd[1]);
		w = wait_limited(pid, &st, 10000);
		read_report(pfd[0], buf, sizeof(buf), 2000, 1);
		close(pfd[0]);
		n = count_lines(buf, tags);
		if (w == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM &&
		    n == 0)
			killed++;
		else if (w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
			 n == 1)
			execd++;
		else {
			bad++;
			printf("     iteration %d: wait %d status 0x%x, %d probe"
			       " lines\n", it, w, st, n);
		}
	}
	CHECK(bad == 0, "thread's own SIGTERM vs exec: killed %d, probe ran"
	      " %d, %d other outcomes", killed, execd, bad);
}

/* ---- case 8: exec under a tracer ---- */

/* Shared with the tracer: the thread to hold in a trace stop (0: none
 * yet), and whether it is held. */
struct trace_shared {
	volatile int hold_tid;
	volatile int held;
};

static struct trace_shared *g_tsh;
static int g_trace_hold, g_held_killed;

static long pt(int req, pid_t pid, long data)
{
	return ptrace(req, pid, NULL, data);
}

static void *th_trace_spin(void *p)
{
	if (p)
		g_tsh->hold_tid = gettid_();
	for (;;)
		(void)getppid();
	return NULL;
}

/* Makes system calls (each a trace stop or two), then execs.  With a
 * thread to hold, it waits (at most 2 s) until the tracer holds it. */
static void *th_trace_exec(void *p)
{
	long until = now_ms() + 2000;
	int n = (int)(intptr_t)p;

	for (int i = 0; i < n; i++)
		(void)getppid();
	while (g_trace_hold && !g_tsh->held && now_ms() < until)
		(void)getppid();
	char *argv[] = { (char *)g_argv0, (char *)"--probe-exit", NULL };
	execv(g_argv0, argv);
	_exit(120);
}

static void trace_child(int it)
{
	pthread_t t;

	if (pt(PTRACE_TRACEME, 0, 0) != 0)
		_exit(121);
	raise(SIGSTOP);
	/* The thread to hold first, so that it is running when the exec
	 * starts; then more threads making system calls, and the exec. */
	pthread_create(&t, NULL, th_trace_spin, g_trace_hold ? &t : NULL);
	for (int i = 0; i < 3; i++)
		pthread_create(&t, NULL, th_trace_spin, NULL);
	pthread_create(&t, NULL, th_trace_exec,
		       (void *)(intptr_t)((it * 37) % 200));
	th_trace_spin(NULL);
}

#ifndef __WALL
#define __WALL 0
#endif

/* Kills a traced child and collects it, with every thread of it a tracee
 * that may have to be collected first. */
static void trace_kill(pid_t pid)
{
	int st;
	pid_t w;

	kill(pid, SIGKILL);
	while ((w = waitpid(-1, &st, __WALL)) > 0)
		if (w == pid && (WIFEXITED(st) || WIFSIGNALED(st)))
			break;
}

/* Traces one child through its exec.  Every stop is resumed with
 * PTRACE_SYSCALL (so every thread keeps stopping at each system call)
 * until the exec event; with `hold', the thread named in g_tsh is left in
 * its first stop for up to 200 ms or until another stop comes.  Returns 0
 * when the exec event was seen and the program it ran exited 0, else a
 * description of what happened instead. */
static const char *trace_one(int it, int hold, int *events)
{
	long end, held_since = 0;
	int held_tid = 0, saw_exec = 0, st;
	pid_t pid, w;

	g_tsh->hold_tid = 0;
	g_tsh->held = 0;
	g_trace_hold = hold;
	pid = fork();
	if (pid < 0)
		return "fork failed";
	if (pid == 0)
		trace_child(it);
	if (waitpid(pid, &st, 0) != pid || !WIFSTOPPED(st) ||
	    WSTOPSIG(st) != SIGSTOP) {
		trace_kill(pid);
		return "no first stop";
	}
	if (pt(PTRACE_SETOPTIONS, pid,
	       PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC) != 0 ||
	    pt(PTRACE_SYSCALL, pid, 0) != 0) {
		trace_kill(pid);
		return "PTRACE_SETOPTIONS / PTRACE_SYSCALL failed";
	}
	end = now_ms() + 15000;
	for (;;) {
		int sig, ev;

		w = waitpid(-1, &st, WNOHANG | __WALL);
		if (w < 0) {
			trace_kill(pid);
			return "waitpid failed";
		}
		if (w == 0) {
			if (held_tid && now_ms() - held_since > 200) {
				/* Nothing else came: let it go. */
				(void)pt(PTRACE_SYSCALL, held_tid, 0);
				held_tid = -1;
			}
			if (now_ms() > end) {
				trace_kill(pid);
				return "hang";
			}
			msleep(1);
			continue;
		}
		if (w == pid && (WIFEXITED(st) || WIFSIGNALED(st))) {
			if (!saw_exec)
				return "process ended without the exec event";
			if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
				return "exec'd program did not exit 0";
			return NULL;
		}
		if (!WIFSTOPPED(st))
			continue; /* a thread's own end */
		(*events)++;
		sig = WSTOPSIG(st);
		ev = (st >> 16) & 0xff;
		if (ev == PTRACE_EVENT_EXEC && w == pid) {
			saw_exec = 1;
			if (held_tid > 0) {
				held_tid = -1; /* killed by the exec */
				g_held_killed++;
			}
			(void)pt(PTRACE_CONT, w, 0);
			continue;
		}
		if (hold && held_tid == 0 && g_tsh->hold_tid == w) {
			/* Left in this stop: the exec kills it there. */
			held_tid = w;
			held_since = now_ms();
			g_tsh->held = 1;
			continue;
		}
		if (held_tid > 0 && w != held_tid) {
			/* Another stop came: the held thread is no longer
			 * the only one the process waits on. */
			held_since = now_ms();
		}
		/* Stops for system calls, new threads and their first stop
		 * are resumed as they are; any other signal is passed on.
		 * A thread the exec killed meanwhile is gone (ESRCH). */
		if (sig == SIGTRAP || sig == SIGSTOP)
			sig = 0;
		if (saw_exec)
			(void)pt(PTRACE_CONT, w, sig);
		else
			(void)pt(PTRACE_SYSCALL, w, sig);
	}
}

static void t_traced(void)
{
	static const struct {
		const char *what;
		int hold, iters;
	} v[] = {
		{ "threads in system-call stops", 0, 30 },
		{ "a thread held in its trace stop", 1, 15 },
	};

	printf("-- exec from a thread of a traced process\n");
	g_tsh = mmap(NULL, sizeof(*g_tsh), PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_tsh == MAP_FAILED) {
		CHECK(0, "mmap shared page");
		return;
	}
	for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		int bad = 0, events = 0;

		g_held_killed = 0;
		for (int it = 0; it < v[i].iters; it++) {
			const char *why = trace_one(it, v[i].hold, &events);

			if (why) {
				bad++;
				printf("     iteration %d: %s\n", it, why);
			}
		}
		CHECK(bad == 0, "traced exec, %s: exec event seen and the"
		      " program ran in %d of %d runs (%d stops, %d with the"
		      " held thread killed in its stop)", v[i].what,
		      v[i].iters - bad, v[i].iters, events, g_held_killed);
	}
	munmap(g_tsh, sizeof(*g_tsh));
	g_tsh = NULL;
}

static void watchdog(int s)
{
	(void)s;
	static const char m[] = "FAIL exectest hung (watchdog)\n";

	if (write(1, m, sizeof(m) - 1) < 0)
		_exit(2);
	_exit(2);
}

/* The program to exec: argv[0] if it names a path, else the first match
 * in PATH (as the shell found it). */
static const char *find_self(const char *a0, char *buf, size_t n)
{
	const char *path = getenv("PATH");

	if (strchr(a0, '/')) {
		if (realpath(a0, buf))
			return buf;
		return access(a0, X_OK) == 0 ? a0 : NULL;
	}
	if (!path)
		path = "/bin:/usr/bin:/usr/local/bin";
	while (*path) {
		size_t len = strcspn(path, ":");

		if (len)
			snprintf(buf, n, "%.*s/%s", (int)len, path, a0);
		else
			snprintf(buf, n, "./%s", a0);
		if (access(buf, X_OK) == 0)
			return buf;
		path += len;
		if (*path == ':')
			path++;
	}
	return NULL;
}

/* Start over without address space randomisation, unless it is off already
 * or cannot be turned off. */
static void fixed_layout(char **argv)
{
	int p = personality(0xffffffffUL);

	if (p < 0 || (p & ADDR_NO_RANDOMIZE))
		return;
	if (personality((unsigned long)p | ADDR_NO_RANDOMIZE) < 0 ||
	    !(personality(0xffffffffUL) & ADDR_NO_RANDOMIZE))
		return;
	execv(g_argv0, argv);
	(void)personality((unsigned long)p);
}

int main(int argc, char **argv)
{
	static char self[4096];
	static const struct full_case cases[] = {
		{ "exec from the main thread", 0, 0 },
		{ "exec from another thread", 1, 0 },
		{ "exec from another thread, main thread gone", 1, 1 },
	};

	if (argc > 1 && strcmp(argv[1], "--probe") == 0)
		return probe_main(argc, argv);
	if (argc > 1 && strcmp(argv[1], "--probe-exit") == 0)
		return 0;

	g_argv0 = find_self(argv[0], self, sizeof(self));
	if (!g_argv0) {
		printf("FAIL cannot find myself as %s (run with a path)\n",
		       argv[0]);
		return 1;
	}
	fixed_layout(argv);
	snprintf(g_lockpath, sizeof(g_lockpath), "/tmp/exectest.%d",
		 (int)getpid());
	signal(SIGALRM, watchdog);
	alarm(600);
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		t_full(&cases[i]);
	t_concurrent();
	t_exit_group();
	t_fork_clone();
	t_signal_vfork();
	t_signal_random();
	t_signal_inside();
	t_traced();

	unlink(g_lockpath);
	printf("exectest: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
