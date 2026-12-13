// LikeOS - threadtest: process-wide state and thread lifetimes
//
// Copyright (C) 2026 The LikeOS Project

/*
 * NAME
 *   threadtest - check what a process's threads share and how they end
 *
 * SYNOPSIS
 *   threadtest
 *
 * DESCRIPTION
 *   Every case runs in a child process (or several) and checks what can be
 *   seen from outside or reported back through a pipe.  Every check prints
 *   a PASS or FAIL line; the last line counts them, and the exit status is
 *   0 only when nothing failed.
 *
 *    a. /proc/<pid>/fd of processes whose threads open descriptors and
 *       exit, read while they go: every read ends, nothing hangs.
 *    c. a thread blocked in waitpid() while the main thread has gone
 *       (pthread_exit) is woken by its child's exit; the same after an
 *       exec from another thread made it the process.
 *    e. vfork(): the thread waiting for the child is killed by a fatal
 *       signal to its process, or by an exec in another thread, at once;
 *       the child runs on in the address space -- memory, mmap/munmap,
 *       a shared file mapping (seen in the file afterwards) -- until it
 *       execs or exits.
 *    f. pthread_exit() (and a raw exit system call) in the main thread
 *       ends only that thread: the process, its pid and /proc/<pid> stay
 *       until the last thread is gone; then the parent sees status 0, or
 *       the exit() status if a thread called exit().
 *    g. signal dispositions are the process's: sigaction() in one thread
 *       is seen by the others, running or made later, and a signal to the
 *       process runs the handler in a thread that does not block it; the
 *       signal mask stays per thread; a fork() child has a copy; an exec
 *       (from the main thread or another) resets handled signals and keeps
 *       ignored ones.
 *    h. the working directory and the umask are the process's: chdir()
 *       and umask() in one thread are seen by the others (relative names
 *       included); a fork() child's copy is its own.
 *    i. alarm() and setitimer() timers are the process's:
 *       set in a thread (even one that is gone), read and cancelled from
 *       another, delivered to a thread that does not block the signal;
 *       ITIMER_VIRTUAL and ITIMER_PROF count the time of every thread.
 *    j. processor time: times(), getrusage(RUSAGE_SELF) and
 *       /proc/<pid>/stat count every thread, live or gone;
 *       CLOCK_THREAD_CPUTIME_ID the caller only; RUSAGE_CHILDREN, times()
 *       and wait4() a waited-for
 *       child with its threads and its own waited-for children.
 *    k. a signal to the process (kill(), sigqueue()) that every thread
 *       blocks stays pending on the process: every thread's sigpending()
 *       shows it, sigwait(), sigtimedwait() and a signalfd (poll, epoll)
 *       in any thread take it, a thread that unblocks it handles it; an
 *       ordinary signal is pending once, a realtime one once per send in
 *       order; a fork() child has none; an exec keeps the process's and
 *       the exec'ing thread's; SIGCONT and the stop signals take each
 *       other away; a fatal one blocked in some threads ends the process;
 *       the main thread gone, the rest still get them.
 *    m. a stop signal stops the whole process: kill(SIGSTOP) (and a
 *       default SIGTSTP to one thread) stops every thread -- none makes
 *       progress, /proc shows each stopped -- reported once to
 *       waitpid(WUNTRACED) and by one SIGCHLD; SIGCONT resumes every
 *       thread, reported once (WCONTINUED, SIGCHLD); SIGKILL ends a stopped
 *       process, a default SIGTERM only once it is continued; SIGTSTP with
 *       a handler unblocked in one thread runs it there; a stop racing
 *       exit() ends with the exit.
 *    n. a parent whose main thread is gone still gets SIGCHLD for its
 *       child's exit and stop.
 *    o. the main thread gone, a thread makes another: exit() in it ends
 *       the process (the other thread too) and the parent's waitpid()
 *       returns; if it returns instead, the other runs on, makes threads,
 *       and kill(SIGKILL) ends the process; an exec from either works;
 *       a tgkill() naming the gone main thread is not taken by another.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#ifndef PTRACE_EVENT_SYSCALL_EXIT
#include <sys/user.h> /* struct user_regs_struct */
#endif

#ifndef SYS_exit
#define SYS_exit SYS_EXIT
#endif
#ifndef SYS_nanosleep
#define SYS_nanosleep SYS_NANOSLEEP
#endif
#ifndef ELIBBAD
#define ELIBBAD 80
#endif
#ifndef SYS_rt_sigreturn
#define SYS_rt_sigreturn SYS_RT_SIGRETURN
#endif
#ifndef SYS_getpid
#define SYS_getpid SYS_GETPID
#endif

static int g_pass, g_fail;
static const char *g_argv0;
static char g_tmp[256];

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

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* waitpid() with a time limit: 0 and the status, or -1 (the child is then
 * killed and reaped). */
static int wait_limited(pid_t pid, int *st, int ms)
{
	long end = now_ms() + ms;

	for (;;) {
		pid_t w = waitpid(pid, st, WNOHANG);

		if (w == pid)
			return 0;
		if (w < 0)
			return -1;
		if (now_ms() >= end) {
			kill(pid, SIGKILL);
			waitpid(pid, st, 0);
			return -1;
		}
		msleep(5);
	}
}

/* Read from `fd' until `want' bytes, EOF, or `ms' milliseconds; `buf' holds
 * want + 1 bytes and is terminated. */
static int read_limited(int fd, char *buf, int want, int ms)
{
	long end = now_ms() + ms;
	int got = 0;

	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	while (got < want && now_ms() < end) {
		ssize_t n = read(fd, buf + got, (size_t)(want - got));

		if (n > 0) {
			got += (int)n;
			continue;
		}
		if (n == 0)
			break;
		if (errno != EAGAIN && errno != EINTR)
			break;
		msleep(5);
	}
	buf[got] = '\0';
	return got;
}

static int proc_exists(void)
{
	struct stat st;

	return stat("/proc/self", &st) == 0;
}

/* ------------------------------------------------------------------ */
/* a. /proc/<pid>/fd read while the process's threads come and go.     */

static void *th_opener(void *p)
{
	int fds[6];

	(void)p;
	for (int i = 0; i < 6; i++)
		fds[i] = open("/dev/null", O_RDONLY);
	msleep(rand() % 3);
	for (int i = 0; i < 6; i++)
		if (fds[i] >= 0)
			close(fds[i]);
	return NULL;
}

static void churn_child(void)
{
	pthread_t t[4];

	srand((unsigned)getpid());
	for (int round = 0; round < 3; round++) {
		for (int i = 0; i < 4; i++)
			pthread_create(&t[i], NULL, th_opener, NULL);
		for (int i = 0; i < 4; i++)
			pthread_join(t[i], NULL);
	}
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, th_opener, NULL);
	_exit(0); /* the threads die with the process */
}

static void t_proc_fd_race(void)
{
	long end;
	int rounds = 0, reads = 0, bad = 0;

	printf("-- a. /proc/<pid>/fd while threads exit\n");
	if (!proc_exists()) {
		printf("SKIP no /proc\n");
		return;
	}
	end = now_ms() + 3000;
	while (now_ms() < end) {
		char path[64], lnk[128], target[256];
		pid_t pid = fork();
		int st;

		if (pid == 0)
			churn_child();
		if (pid < 0)
			break;
		snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
		for (int i = 0; i < 40; i++) {
			DIR *d = opendir(path);
			struct dirent *e;

			if (!d)
				break;
			while ((e = readdir(d)) != NULL) {
				ssize_t n;

				if (e->d_name[0] == '.')
					continue;
				snprintf(lnk, sizeof(lnk), "%s/%.20s", path,
					 e->d_name);
				n = readlink(lnk, target, sizeof(target) - 1);
				if (n == 0)
					bad++;
				reads++;
			}
			closedir(d);
		}
		if (wait_limited(pid, &st, 5000) != 0 || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0)
			bad++;
		rounds++;
	}
	CHECK(rounds > 10 && bad == 0,
	      "%d processes, %d descriptor reads while their threads exited"
	      " (%d bad)", rounds, reads, bad);
}

/* ------------------------------------------------------------------ */
/* c. waitpid() in a thread while the main thread is gone.             */

static int g_c_pipe;

static void *th_waiter(void *p)
{
	pid_t g = fork();
	char msg[32];
	int st = 0;
	pid_t w;

	(void)p;
	if (g == 0) {
		msleep(300);
		_exit(42);
	}
	w = waitpid(g, &st, 0);
	snprintf(msg, sizeof(msg), "%d", (w == g && WIFEXITED(st)) ?
					    WEXITSTATUS(st) : -1);
	if (write(g_c_pipe, msg, strlen(msg)) < 0)
		_exit(3);
	return NULL; /* last thread: the process ends, status 0 */
}

static void t_wait_after_leader_exit(void)
{
	char buf[32];
	int pfd[2], st = 0, w;
	pid_t pid;

	printf("-- c. waitpid() in a thread after the main thread exited\n");
	if (pipe(pfd) != 0)
		return;
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		g_c_pipe = pfd[1];
		pthread_create(&t, NULL, th_waiter, NULL);
		msleep(100);
		pthread_exit(NULL);
	}
	close(pfd[1]);
	read_limited(pfd[0], buf, (int)sizeof(buf) - 1, 5000);
	close(pfd[0]);
	w = wait_limited(pid, &st, 5000);
	CHECK(strcmp(buf, "42") == 0, "the waiting thread saw its child's"
	      " status 42 (got \"%s\")", buf);
	CHECK(w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "the process then ended with status 0 (wait %d, 0x%x)", w, st);
}

/* After an exec from a thread other than the main one, the process (the
 * probe) waits for a child of its own. */
static int probe_wait(int rfd)
{
	pid_t g = fork();
	char msg[32];
	int st = 0;
	pid_t w;

	if (g == 0) {
		msleep(200);
		_exit(9);
	}
	w = waitpid(g, &st, 0);
	snprintf(msg, sizeof(msg), "%d", (w == g && WIFEXITED(st)) ?
					    WEXITSTATUS(st) : -1);
	if (write(rfd, msg, strlen(msg)) < 0)
		return 3;
	return 0;
}

static int g_c2_pipe;

static void *th_exec_wait(void *p)
{
	char fd[16];

	(void)p;
	msleep(50);
	snprintf(fd, sizeof(fd), "%d", g_c2_pipe);
	execl(g_argv0, g_argv0, "--probe-wait", fd, (char *)NULL);
	_exit(120);
}

static void t_wait_after_exec_takeover(void)
{
	char buf[32];
	int pfd[2], st = 0, w;
	pid_t pid;

	if (pipe(pfd) != 0)
		return;
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		g_c2_pipe = pfd[1];
		pthread_create(&t, NULL, th_exec_wait, NULL);
		for (;;)
			pause();
	}
	close(pfd[1]);
	read_limited(pfd[0], buf, (int)sizeof(buf) - 1, 5000);
	close(pfd[0]);
	w = wait_limited(pid, &st, 5000);
	CHECK(strcmp(buf, "9") == 0 && w == 0 && WIFEXITED(st) &&
	      WEXITSTATUS(st) == 0,
	      "after an exec from another thread, waitpid() in the process"
	      " works (got \"%s\", wait %d, 0x%x)", buf, w, st);
}

/* ------------------------------------------------------------------ */
/* e. vfork(): the waiting thread can be killed; the child runs on.     */

/* Shared with the vfork child (same memory). */
static int g_e_pipe = -1;
static volatile int g_e_word;
static char *g_e_map;            /* MAP_SHARED view of g_e_file */
static char g_e_file[300];
static pthread_barrier_t g_e_bar;
static int g_e_exec;             /* the child execs the probe at the end */

/* What the vfork child does after its parent is gone.  Only system calls
 * and memory: it runs on the stack of the thread that called vfork. */
static void vfork_child_body(void)
{
	struct timespec ts = { 0, 600 * 1000000L };
	char *m;

	while (syscall(SYS_nanosleep, &ts, &ts) != 0 && errno == EINTR)
		;
	g_e_word = 0x1234;
	m = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m != MAP_FAILED) {
		m[0] = 1;
		m[65535] = 2;
		munmap(m, 65536);
	}
	if (g_e_map)
		memcpy(g_e_map, "CHILDWROTE", 10);
	if (g_e_word == 0x1234 && m != MAP_FAILED) {
		if (write(g_e_pipe, "alive", 5) < 0)
			_exit(3);
	}
	if (g_e_exec) {
		char fd[16];
		char *argv[4];

		snprintf(fd, sizeof(fd), "%d", g_e_pipe);
		argv[0] = (char *)g_argv0;
		argv[1] = (char *)"--probe-mark";
		argv[2] = fd;
		argv[3] = NULL;
		execv(g_argv0, argv);
	}
	_exit(0);
}

static void *th_e_vforker(void *p)
{
	(void)p;
	pthread_barrier_wait(&g_e_bar);
	if (vfork() == 0)
		vfork_child_body();
	/* Never reached while the process is being killed. */
	for (;;)
		pause();
	return NULL;
}

static void *th_e_exec(void *p)
{
	char fd[16];

	(void)p;
	pthread_barrier_wait(&g_e_bar);
	msleep(100);
	snprintf(fd, sizeof(fd), "%d", g_e_pipe);
	execl(g_argv0, g_argv0, "--probe-mark", fd, (char *)NULL);
	_exit(120);
}

enum e_mode {
	E_KILL_THREAD,   /* a non-main thread vforks; SIGKILL to the process */
	E_KILL_MAIN,     /* the main thread vforks; SIGKILL to the process */
	E_EXEC_MAIN,     /* a thread vforks; the main thread execs */
	E_EXEC_THREAD,   /* the main thread vforks; another thread execs */
};

static const char *e_names[] = {
	"SIGKILL, a thread in vfork", "SIGKILL, the main thread in vfork",
	"exec by the main thread, a thread in vfork",
	"exec by a thread, the main thread in vfork",
};

static void e_case(enum e_mode mode, int child_execs)
{
	char buf[64], fbuf[16];
	int pfd[2], st = 0, w, fd;
	long t0, dt;
	pid_t pid;

	if (pipe(pfd) != 0)
		return;
	snprintf(g_e_file, sizeof(g_e_file), "%s/vfmap", g_tmp);
	fd = open(g_e_file, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, 4096) != 0) {
		printf("SKIP %s: no file to map\n", e_names[mode]);
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	t0 = now_ms();
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		g_e_pipe = pfd[1];
		g_e_exec = child_execs;
		g_e_map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
			       fd, 0);
		if (g_e_map == MAP_FAILED)
			g_e_map = NULL;
		close(fd);
		pthread_barrier_init(&g_e_bar, NULL, 2);
		switch (mode) {
		case E_KILL_THREAD:
			pthread_create(&t, NULL, th_e_vforker, NULL);
			pthread_barrier_wait(&g_e_bar);
			for (;;)
				pause();
		case E_KILL_MAIN:
			if (vfork() == 0)
				vfork_child_body();
			for (;;)
				pause();
		case E_EXEC_MAIN: {
			char fdn[16];

			pthread_create(&t, NULL, th_e_vforker, NULL);
			pthread_barrier_wait(&g_e_bar);
			msleep(100);
			snprintf(fdn, sizeof(fdn), "%d", g_e_pipe);
			execl(g_argv0, g_argv0, "--probe-mark", fdn,
			      (char *)NULL);
			_exit(120);
		}
		case E_EXEC_THREAD:
			pthread_create(&t, NULL, th_e_exec, NULL);
			pthread_barrier_wait(&g_e_bar);
			if (vfork() == 0)
				vfork_child_body();
			for (;;)
				pause();
		}
		_exit(121);
	}
	close(pfd[1]);
	close(fd);
	if (mode == E_KILL_THREAD || mode == E_KILL_MAIN) {
		msleep(150);
		kill(pid, SIGKILL);
		w = wait_limited(pid, &st, 5000);
		dt = now_ms() - t0;
		CHECK(w == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
		      dt < 550,
		      "%s: the process dies at once (%ld ms, 0x%x)",
		      e_names[mode], dt, st);
		read_limited(pfd[0], buf, 5 + (child_execs ? 4 : 0), 5000);
	} else {
		/* The probe writes "mark" as soon as it runs; the vfork child
		 * writes "alive" 600 ms in (then "mark" again if it execs). */
		read_limited(pfd[0], buf, 4, 5000);
		dt = now_ms() - t0;
		CHECK(strcmp(buf, "mark") == 0 && dt < 550,
		      "%s: the exec does not wait for the child (\"%s\","
		      " %ld ms)", e_names[mode], buf, dt);
		w = wait_limited(pid, &st, 5000);
		CHECK(w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0,
		      "%s: the new image ends normally (0x%x)", e_names[mode],
		      st);
		read_limited(pfd[0], buf, 5 + (child_execs ? 4 : 0), 5000);
	}
	close(pfd[0]);
	CHECK(strncmp(buf, "alive", 5) == 0 &&
	      (!child_execs || strcmp(buf + 5, "mark") == 0),
	      "%s: the vfork child ran on in the address space%s (\"%s\")",
	      e_names[mode], child_execs ? " and exec'd" : "", buf);
	/* The child is gone once the pipe has said all it will. */
	msleep(50);
	fd = open(g_e_file, O_RDONLY);
	memset(fbuf, 0, sizeof(fbuf));
	if (fd >= 0) {
		if (read(fd, fbuf, 10) < 0)
			fbuf[0] = '\0';
		close(fd);
	}
	CHECK(memcmp(fbuf, "CHILDWROTE", 10) == 0,
	      "%s: its store into a shared file mapping reached the file",
	      e_names[mode]);
	unlink(g_e_file);
}

static void t_vfork(void)
{
	printf("-- e. vfork() with the waiting thread killed\n");
	for (int m = E_KILL_THREAD; m <= E_EXEC_THREAD; m++) {
		e_case((enum e_mode)m, 0);
		e_case((enum e_mode)m, 1);
	}
}

/* ------------------------------------------------------------------ */
/* f. The main thread ends; the process lives on.                      */

enum f_how { F_PTHREAD_EXIT, F_RAW_EXIT };

static int g_f_code;    /* what the last thread does: -1 return, else exit() */

static void *th_f_last(void *p)
{
	(void)p;
	msleep(400);
	if (g_f_code >= 0)
		exit(g_f_code);
	return NULL;
}

static void f_case(enum f_how how, int code)
{
	char path[64];
	struct stat sb;
	int st = 0, w;
	pid_t pid, r;

	pid = fork();
	if (pid == 0) {
		pthread_t t;

		g_f_code = code;
		pthread_create(&t, NULL, th_f_last, NULL);
		if (how == F_PTHREAD_EXIT)
			pthread_exit(NULL);
		syscall(SYS_exit, 0);
		_exit(99);
	}
	msleep(150);
	r = waitpid(pid, &st, WNOHANG);
	CHECK(r == 0, "%s: the process is not reported while a thread runs"
	      " (%d)", how == F_PTHREAD_EXIT ? "pthread_exit" : "raw exit",
	      (int)r);
	CHECK(kill(pid, 0) == 0, "%s: its pid is still valid",
	      how == F_PTHREAD_EXIT ? "pthread_exit" : "raw exit");
	if (proc_exists()) {
		snprintf(path, sizeof(path), "/proc/%d", (int)pid);
		CHECK(stat(path, &sb) == 0, "%s: /proc/<pid> stays",
		      how == F_PTHREAD_EXIT ? "pthread_exit" : "raw exit");
	}
	w = wait_limited(pid, &st, 5000);
	CHECK(w == 0 && WIFEXITED(st) &&
	      WEXITSTATUS(st) == (code >= 0 ? code : 0),
	      "%s: reported when the last thread ends, status %d (0x%x)",
	      how == F_PTHREAD_EXIT ? "pthread_exit" : "raw exit",
	      code >= 0 ? code : 0, st);
}

static void t_main_exit(void)
{
	printf("-- f. the main thread exits, the process lives on\n");
	f_case(F_PTHREAD_EXIT, -1);
	f_case(F_PTHREAD_EXIT, 3);
	f_case(F_RAW_EXIT, -1);
	f_case(F_RAW_EXIT, 5);
}

/* ------------------------------------------------------------------ */
/* Shared by g-j: a case runs in a child process, which hands back what */
/* it saw as an array of numbers.                                      */

#define RC_MAX 16

/* Run `fn' in a child process with a time limit; what it put in out[0..n)
 * comes back through a pipe (-1 where nothing came).  0 when all of it came
 * and the child ended with status 0 in time. */
static int run_child(void (*fn)(long *), long *out, int n, int ms)
{
	char buf[sizeof(long) * RC_MAX + 1];
	int pfd[2], st, got;
	pid_t pid;

	for (int i = 0; i < n; i++)
		out[i] = -1;
	if (n > RC_MAX || pipe(pfd) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		long r[RC_MAX];

		close(pfd[0]);
		for (int i = 0; i < RC_MAX; i++)
			r[i] = -1;
		fn(r);
		if (write(pfd[1], r, sizeof(long) * (size_t)n) < 0)
			_exit(3);
		_exit(0);
	}
	close(pfd[1]);
	got = read_limited(pfd[0], buf, (int)sizeof(long) * n, ms);
	close(pfd[0]);
	if (got == (int)sizeof(long) * n)
		memcpy(out, buf, (size_t)got);
	if (wait_limited(pid, &st, ms) != 0)
		return -1;
	return got == (int)sizeof(long) * n && WIFEXITED(st) &&
			       WEXITSTATUS(st) == 0 ?
		       0 :
		       -1;
}

/* Wait (a time limit of `ms') until *flag reaches `v'. */
static int wait_flag(volatile int *flag, int v, int ms)
{
	long end = now_ms() + ms;

	while (*flag < v) {
		if (now_ms() >= end)
			return -1;
		msleep(2);
	}
	return 0;
}

typedef void (*handler_fn)(int);

static handler_fn handler_of(int sig)
{
	struct sigaction sa;

	if (sigaction(sig, NULL, &sa) != 0)
		return (handler_fn)0;
	return sa.sa_handler;
}

static int set_handler(int sig, handler_fn h)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = h;
	sigemptyset(&sa.sa_mask);
	return sigaction(sig, &sa, NULL);
}

static void block_sig(int how, int sig)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, sig);
	pthread_sigmask(how, &set, NULL);
}

static int blocks_sig(int sig)
{
	sigset_t set;

	sigemptyset(&set);
	if (pthread_sigmask(SIG_BLOCK, NULL, &set) != 0)
		return -1;
	return sigismember(&set, sig);
}

/* Where (which thread) and how often a signal was handled. */
static volatile pthread_t g_hit_thread;
static volatile int g_hits;

static void h_record(int s)
{
	(void)s;
	g_hit_thread = pthread_self();
	__sync_fetch_and_add(&g_hits, 1);
}

static void h_count(int s)
{
	(void)s;
	__sync_fetch_and_add(&g_hits, 1);
}

static void h_nop(int s)
{
	(void)s;
}

/* A thread that waits for `g_go' to reach 2, unblocking `g_waiter_sig' (if
 * any) first; it says it is ready by setting g_go to 1. */
static volatile int g_go;
static int g_waiter_sig;

static void *th_sig_waiter(void *p)
{
	(void)p;
	if (g_waiter_sig)
		block_sig(SIG_UNBLOCK, g_waiter_sig);
	g_go = 1;
	wait_flag(&g_go, 2, 8000);
	return NULL;
}

static int start_waiter(pthread_t *t, int unblock)
{
	g_go = 0;
	g_waiter_sig = unblock;
	if (pthread_create(t, NULL, th_sig_waiter, NULL) != 0)
		return -1;
	return wait_flag(&g_go, 1, 3000);
}

static void stop_waiter(pthread_t t)
{
	g_go = 2;
	pthread_join(t, NULL);
}

/* ------------------------------------------------------------------ */
/* g. Signal dispositions are the process's; signal masks the thread's. */

static void *th_g_set_usr1(void *p)
{
	(void)p;
	return (void *)(long)set_handler(SIGUSR1, h_nop);
}

static void *th_g_get_usr1(void *p)
{
	(void)p;
	return (void *)(long)(handler_of(SIGUSR1) == h_nop);
}

static volatile int g_g_phase;
static volatile long g_g_seen_ign, g_g_mask_own;

static void *th_g_observer(void *p)
{
	(void)p;
	/* Its own mask: SIGHUP blocked here, and only here. */
	block_sig(SIG_BLOCK, SIGHUP);
	g_g_phase = 1;
	wait_flag(&g_g_phase, 2, 5000);
	g_g_seen_ign = handler_of(SIGUSR2) == SIG_IGN;
	g_g_mask_own = blocks_sig(SIGHUP) == 1;
	g_g_phase = 3;
	return NULL;
}

static void g_share_child(long *out)
{
	pthread_t a, b, w;
	void *rv = NULL;

	/* Set by one thread: the main thread and a later one see it. */
	pthread_create(&a, NULL, th_g_set_usr1, NULL);
	pthread_join(a, &rv);
	out[0] = rv == NULL && handler_of(SIGUSR1) == h_nop;
	rv = NULL;
	pthread_create(&b, NULL, th_g_get_usr1, NULL);
	pthread_join(b, &rv);
	out[1] = rv != NULL;

	/* Set by the main thread: a thread that was already running sees
	 * it; that thread's own mask stays its own. */
	g_g_phase = 0;
	pthread_create(&w, NULL, th_g_observer, NULL);
	wait_flag(&g_g_phase, 1, 3000);
	set_handler(SIGUSR2, SIG_IGN);
	g_g_phase = 2;
	wait_flag(&g_g_phase, 3, 3000);
	pthread_join(w, NULL);
	out[2] = g_g_seen_ign;
	out[3] = g_g_mask_own && blocks_sig(SIGHUP) == 0;

	/* A signal to the process, blocked by the main thread, runs the
	 * shared handler in the thread that does not block it. */
	set_handler(SIGUSR1, h_record);
	block_sig(SIG_BLOCK, SIGUSR1);
	if (start_waiter(&w, SIGUSR1) == 0) {
		g_hits = 0;
		kill(getpid(), SIGUSR1);
		wait_flag(&g_hits, 1, 3000);
		out[4] = g_hits == 1 && pthread_equal(g_hit_thread, w);
		stop_waiter(w);
	}
}

static void *th_g_idle(void *p)
{
	(void)p;
	wait_flag(&g_go, 2, 8000);
	return NULL;
}

static void g_fork_child(long *out)
{
	pthread_t t;
	pid_t pid;
	int st;

	/* fork() from a process with two threads: the child has a copy. */
	set_handler(SIGUSR1, h_nop);
	g_go = 0;
	pthread_create(&t, NULL, th_g_idle, NULL);
	pid = fork();
	if (pid == 0) {
		int code = 0;

		if (handler_of(SIGUSR1) == h_nop)
			code |= 1;
		set_handler(SIGUSR1, SIG_IGN);
		msleep(200);
		/* The parent's change after the fork is not this copy's. */
		if (handler_of(SIGUSR2) == SIG_DFL)
			code |= 2;
		_exit(code);
	}
	set_handler(SIGUSR2, SIG_IGN);
	if (pid > 0 && wait_limited(pid, &st, 5000) == 0 && WIFEXITED(st))
		out[0] = WEXITSTATUS(st);
	out[1] = handler_of(SIGUSR1) == h_nop;
	g_go = 2;
	pthread_join(t, NULL);
}

/* Exec'd with handlers set: they are back to the default, an ignored
 * signal stays ignored. */
static int probe_sigdisp(int wfd)
{
	char r[2];

	r[0] = handler_of(SIGUSR1) == SIG_DFL ? 'D' : 'x';
	r[1] = handler_of(SIGUSR2) == SIG_IGN ? 'I' : 'x';
	return write(wfd, r, 2) == 2 ? 0 : 3;
}

static char g_g_fdarg[16];

static void *th_g_exec(void *p)
{
	(void)p;
	execl(g_argv0, g_argv0, "--probe-sigdisp", g_g_fdarg, (char *)NULL);
	_exit(4);
}

static void g_exec_case(int from_thread)
{
	char buf[4];
	int pfd[2], st, w;
	pid_t pid;

	if (pipe(pfd) != 0) {
		CHECK(0, "pipe for the exec case");
		return;
	}
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		snprintf(g_g_fdarg, sizeof(g_g_fdarg), "%d", pfd[1]);
		set_handler(SIGUSR1, h_nop);
		set_handler(SIGUSR2, SIG_IGN);
		g_go = 0;
		if (from_thread) {
			pthread_create(&t, NULL, th_g_exec, NULL);
			for (;;)
				pause();
		}
		pthread_create(&t, NULL, th_g_idle, NULL);
		th_g_exec(NULL);
	}
	close(pfd[1]);
	memset(buf, 0, sizeof(buf));
	read_limited(pfd[0], buf, 2, 5000);
	close(pfd[0]);
	w = pid > 0 ? wait_limited(pid, &st, 5000) : -1;
	CHECK(strcmp(buf, "DI") == 0 && w == 0 && WIFEXITED(st) &&
	      WEXITSTATUS(st) == 0,
	      "exec from the %s thread of two: a handled signal is back to"
	      " the default, an ignored one stays ignored (\"%s\")",
	      from_thread ? "second" : "main", buf);
}

static void t_sigactions(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- g. signal dispositions are the process's\n");
	ok = run_child(g_share_child, r, 5, 15000);
	CHECK(ok == 0 && r[0] == 1,
	      "sigaction() in a thread: the main thread sees it (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 1,
	      "sigaction() in a thread: a thread made later sees it (%ld)",
	      r[1]);
	CHECK(ok == 0 && r[2] == 1,
	      "sigaction() in the main thread: a running thread sees it"
	      " (%ld)", r[2]);
	CHECK(ok == 0 && r[3] == 1,
	      "the signal mask stays per thread (%ld)", r[3]);
	CHECK(ok == 0 && r[4] == 1,
	      "kill() of the process runs the shared handler in the thread"
	      " that does not block the signal (%ld)", r[4]);
	ok = run_child(g_fork_child, r, 2, 10000);
	CHECK(ok == 0 && r[0] == 3,
	      "fork(): the child has a copy, and the parent's later change"
	      " is not in it (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 1,
	      "fork(): the child's change is not the parent's (%ld)", r[1]);
	g_exec_case(0);
	g_exec_case(1);
}

/* ------------------------------------------------------------------ */
/* h. The working directory and the umask are the process's.           */

static char g_h_dir[300];
static char g_h_cwd[512];
static volatile int g_h_phase;
static volatile long g_h_sees_root, g_h_umask;

static void *th_h_chdir(void *p)
{
	(void)p;
	if (chdir(g_h_dir) != 0 || !getcwd(g_h_cwd, sizeof(g_h_cwd)))
		g_h_cwd[0] = '\0';
	return NULL;
}

static void *th_h_umask(void *p)
{
	(void)p;
	umask(077);
	return NULL;
}

static void *th_h_observer(void *p)
{
	char cwd[512];

	(void)p;
	g_h_phase = 1;
	wait_flag(&g_h_phase, 2, 5000);
	g_h_sees_root = getcwd(cwd, sizeof(cwd)) && strcmp(cwd, "/") == 0;
	g_h_umask = (long)umask(022);
	g_h_phase = 3;
	return NULL;
}

static void h_child(long *out)
{
	char cwd[512], path[400];
	struct stat sb;
	pthread_t t;
	mode_t m;
	pid_t pid;
	int fd, st;

	/* chdir() in a thread: the main thread is there too. */
	g_h_cwd[0] = '\0';
	pthread_create(&t, NULL, th_h_chdir, NULL);
	pthread_join(t, NULL);
	out[0] = g_h_cwd[0] && getcwd(cwd, sizeof(cwd)) &&
		 strcmp(cwd, g_h_cwd) == 0;
	/* And a relative name the main thread uses resolves from there. */
	fd = open("rel", O_CREAT | O_WRONLY, 0600);
	if (fd >= 0)
		close(fd);
	snprintf(path, sizeof(path), "%s/rel", g_h_dir);
	out[1] = fd >= 0 && stat(path, &sb) == 0;
	unlink(path);

	/* umask() in a thread: the main thread's is the same. */
	umask(022);
	pthread_create(&t, NULL, th_h_umask, NULL);
	pthread_join(t, NULL);
	m = umask(022);
	out[2] = m == 077;

	/* chdir() and umask() in the main thread: a thread already running
	 * sees both. */
	g_h_phase = 0;
	pthread_create(&t, NULL, th_h_observer, NULL);
	wait_flag(&g_h_phase, 1, 3000);
	if (chdir("/") != 0)
		out[3] = -2;
	umask(027);
	g_h_phase = 2;
	wait_flag(&g_h_phase, 3, 3000);
	pthread_join(t, NULL);
	if (out[3] != -2)
		out[3] = g_h_sees_root;
	out[4] = g_h_umask == 027;

	/* fork(): the child's copy is its own, both ways. */
	pid = fork();
	if (pid == 0) {
		int code = 0;

		msleep(200);
		if (getcwd(cwd, sizeof(cwd)) && strcmp(cwd, "/") == 0)
			code |= 1;
		if (umask(0) == 022)
			code |= 2;
		if (chdir(g_h_dir) != 0)
			code |= 8;
		_exit(code);
	}
	umask(077);
	umask(022);
	out[5] = -1;
	if (pid > 0 && wait_limited(pid, &st, 5000) == 0 && WIFEXITED(st))
		out[5] = WEXITSTATUS(st);
	m = umask(022);
	out[6] = getcwd(cwd, sizeof(cwd)) && strcmp(cwd, "/") == 0 &&
		 m == 022;
}

static void t_fs_context(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- h. working directory and umask are the process's\n");
	snprintf(g_h_dir, sizeof(g_h_dir), "%s/h", g_tmp);
	if (mkdir(g_h_dir, 0700) != 0) {
		CHECK(0, "mkdir %s", g_h_dir);
		return;
	}
	ok = run_child(h_child, r, 7, 10000);
	CHECK(ok == 0 && r[0] == 1,
	      "chdir() in a thread: getcwd() in the main thread follows"
	      " (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 1,
	      "chdir() in a thread: the main thread's relative names resolve"
	      " from there (%ld)", r[1]);
	CHECK(ok == 0 && r[2] == 1,
	      "umask() in a thread: the main thread's is the same (%ld)", r[2]);
	CHECK(ok == 0 && r[3] == 1,
	      "chdir() in the main thread: a running thread follows (%ld)",
	      r[3]);
	CHECK(ok == 0 && r[4] == 1,
	      "umask() in the main thread: a running thread sees it (%ld)",
	      r[4]);
	CHECK(ok == 0 && r[5] == 3,
	      "fork(): the child keeps its copy while the parent changes"
	      " its own (%ld)", r[5]);
	CHECK(ok == 0 && r[6] == 1,
	      "fork(): the child's chdir()/umask() are not the parent's"
	      " (%ld)", r[6]);
	rmdir(g_h_dir);
}

/* ------------------------------------------------------------------ */
/* i. alarm() and the interval timers are the process's.               */

static void *th_i_alarm1(void *p)
{
	(void)p;
	alarm(1);
	return NULL;
}

static void *th_i_alarm5(void *p)
{
	(void)p;
	alarm(5);
	return NULL;
}

static void *th_i_real3(void *p)
{
	struct itimerval it;

	(void)p;
	memset(&it, 0, sizeof(it));
	it.it_value.tv_sec = 3;
	return (void *)(long)setitimer(ITIMER_REAL, &it, NULL);
}

static void *th_i_real_periodic(void *p)
{
	struct itimerval it;

	(void)p;
	memset(&it, 0, sizeof(it));
	it.it_value.tv_usec = 50000;
	it.it_interval.tv_usec = 50000;
	return (void *)(long)setitimer(ITIMER_REAL, &it, NULL);
}

static void i_real_child(long *out)
{
	struct itimerval it, zero;
	pthread_t a, w;
	unsigned left;

	memset(&zero, 0, sizeof(zero));
	set_handler(SIGALRM, h_record);
	/* The main thread and the setting threads (which inherit its mask)
	 * block SIGALRM; one waiting thread does not. */
	block_sig(SIG_BLOCK, SIGALRM);
	if (start_waiter(&w, SIGALRM) != 0)
		return;

	/* alarm() from a thread that is gone by the time it expires. */
	g_hits = 0;
	pthread_create(&a, NULL, th_i_alarm1, NULL);
	pthread_join(a, NULL);
	wait_flag(&g_hits, 1, 3000);
	out[0] = g_hits == 1 && pthread_equal(g_hit_thread, w);

	/* Set in one thread, cancelled and read in another. */
	pthread_create(&a, NULL, th_i_alarm5, NULL);
	pthread_join(a, NULL);
	left = alarm(0);
	out[1] = left;
	out[2] = getitimer(ITIMER_REAL, &it) == 0 && it.it_value.tv_sec == 0 &&
		 it.it_value.tv_usec == 0;
	pthread_create(&a, NULL, th_i_real3, NULL);
	pthread_join(a, NULL);
	out[3] = getitimer(ITIMER_REAL, &it) == 0 &&
		 it.it_value.tv_sec * 1000000L + it.it_value.tv_usec >
			 2000000L &&
		 it.it_value.tv_sec * 1000000L + it.it_value.tv_usec <=
			 3000000L;
	setitimer(ITIMER_REAL, &zero, NULL);

	/* A periodic one, set by a thread that is gone. */
	g_hits = 0;
	pthread_create(&a, NULL, th_i_real_periodic, NULL);
	pthread_join(a, NULL);
	msleep(520);
	setitimer(ITIMER_REAL, &zero, NULL);
	out[4] = g_hits;
	out[5] = pthread_equal(g_hit_thread, w);

	/* An invalid value is refused. */
	memset(&it, 0, sizeof(it));
	it.it_value.tv_usec = 1000000;
	out[6] = setitimer(ITIMER_REAL, &it, NULL) == -1 && errno == EINVAL;
	stop_waiter(w);
}

static long ts_ms(const struct timespec *ts)
{
	return (long)ts->tv_sec * 1000L + ts->tv_nsec / 1000000L;
}

static long cpu_ms(clockid_t c)
{
	struct timespec ts;

	if (clock_gettime(c, &ts) != 0)
		return -1;
	return ts_ms(&ts);
}

static volatile int g_spin_stop;

static void *th_spin(void *p)
{
	volatile unsigned long x = 0;
	int sig = (int)(long)p;

	if (sig)
		block_sig(SIG_UNBLOCK, sig);
	while (!g_spin_stop)
		x++;
	return NULL;
}

/* Two threads spinning, the main thread asleep: the processor-time timer
 * `which' counts the time of both. */
static int g_i_which;

static void i_cpu_child(long *out)
{
	int sig = g_i_which == ITIMER_PROF ? SIGPROF : SIGVTALRM;
	struct itimerval it, zero;
	pthread_t s1, s2;
	long c0, c1;

	memset(&zero, 0, sizeof(zero));
	set_handler(sig, h_count);
	block_sig(SIG_BLOCK, sig);
	g_spin_stop = 0;
	pthread_create(&s1, NULL, th_spin, (void *)(long)sig);
	pthread_create(&s2, NULL, th_spin, (void *)(long)sig);
	msleep(50);
	memset(&it, 0, sizeof(it));
	it.it_value.tv_usec = 20000;
	it.it_interval.tv_usec = 20000;
	g_hits = 0;
	c0 = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	setitimer(g_i_which, &it, NULL);
	msleep(800);
	setitimer(g_i_which, &zero, NULL);
	c1 = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	out[0] = g_hits;
	g_spin_stop = 1;
	pthread_join(s1, NULL);
	pthread_join(s2, NULL);
	out[1] = (c1 - c0) / 20; /* the expiries the process's time is worth */
}

static void t_timers(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- i. alarm() and interval timers are the process's\n");
	ok = run_child(i_real_child, r, 7, 15000);
	CHECK(ok == 0 && r[0] == 1,
	      "alarm() set by a thread that is gone reaches the thread that"
	      " does not block SIGALRM (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 5,
	      "alarm() set in a thread: alarm(0) in another cancels it and"
	      " says 5 s were left (%ld)", r[1]);
	CHECK(ok == 0 && r[2] == 1,
	      "after the cancel getitimer() in that thread says disarmed"
	      " (%ld)", r[2]);
	CHECK(ok == 0 && r[3] == 1,
	      "setitimer(ITIMER_REAL) in a thread: getitimer() in another"
	      " reads it (%ld)", r[3]);
	CHECK(ok == 0 && r[4] >= 7 && r[4] <= 12 && r[5] == 1,
	      "a periodic ITIMER_REAL (50 ms) set by a thread that is gone"
	      " fires about 10 times in 520 ms, in the unblocking thread"
	      " (%ld, %ld)", r[4], r[5]);
	CHECK(ok == 0 && r[6] == 1,
	      "setitimer() with tv_usec 1000000: EINVAL (%ld)", r[6]);

	g_i_which = ITIMER_PROF;
	ok = run_child(i_cpu_child, r, 2, 10000);
	CHECK(ok == 0 && r[1] >= 20 && r[0] >= r[1] / 2 &&
		      r[0] <= r[1] * 3 / 2 + 2,
	      "ITIMER_PROF (20 ms) with two spinning threads: %ld expiries"
	      " for the %ld the process's processor time is worth", r[0],
	      r[1]);
	g_i_which = ITIMER_VIRTUAL;
	ok = run_child(i_cpu_child, r, 2, 10000);
	CHECK(ok == 0 && r[1] >= 20 && r[0] >= r[1] / 2 &&
		      r[0] <= r[1] * 3 / 2 + 2,
	      "ITIMER_VIRTUAL (20 ms) with two spinning threads: %ld"
	      " expiries for the %ld the process's processor time is worth",
	      r[0], r[1]);
}

/* ------------------------------------------------------------------ */
/* j. Processor time: the process's is all its threads', live and dead. */

/* Burn `ms' of this thread's processor time (at most 4 s of wall time). */
static void burn_ms(long ms)
{
	long t0 = cpu_ms(CLOCK_THREAD_CPUTIME_ID), end = now_ms() + 4000;
	volatile unsigned long x = 0;

	while (cpu_ms(CLOCK_THREAD_CPUTIME_ID) - t0 < ms && now_ms() < end)
		for (int i = 0; i < 100000; i++)
			x++;
}

static void *th_burn(void *p)
{
	burn_ms((long)p);
	return NULL;
}

static long tv_ms(const struct timeval *tv)
{
	return (long)tv->tv_sec * 1000L + (long)tv->tv_usec / 1000L;
}

static long ru_ms(int who)
{
	struct rusage ru;

	if (getrusage(who, &ru) != 0)
		return -1;
	return tv_ms(&ru.ru_utime) + tv_ms(&ru.ru_stime);
}

static long clk_to_ms(clock_t c)
{
	long hz = sysconf(_SC_CLK_TCK);

	return hz > 0 ? (long)c * 1000L / hz : -1;
}

/* /proc/self/stat: utime + stime (own = 1) or cutime + cstime (own = 0), in
 * ms; -2 without /proc. */
static long proc_stat_ms(int own)
{
	char buf[1024], *p;
	unsigned long long f[4];
	int fd = open("/proc/self/stat", O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -2;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	p = strrchr(buf, ')');
	/* After the name: state and fields 4-13, then utime, stime, cutime
	 * and cstime (fields 14-17). */
	if (!p || sscanf(p + 2,
			 "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u"
			 " %llu %llu %llu %llu",
			 &f[0], &f[1], &f[2], &f[3]) != 4)
		return -1;
	return own ? clk_to_ms((clock_t)(f[0] + f[1])) :
		     clk_to_ms((clock_t)(f[2] + f[3]));
}

static void j_self_child(long *out)
{
	struct tms tm;
	pthread_t t;
	long p0, m0;

	/* A thread burns 300 ms and is gone. */
	pthread_create(&t, NULL, th_burn, (void *)300L);
	pthread_join(t, NULL);
	out[0] = ru_ms(RUSAGE_SELF);
	out[1] = times(&tm) == (clock_t)-1 ?
			 -1 :
			 clk_to_ms(tm.tms_utime + tm.tms_stime);
	out[2] = proc_stat_ms(1);
	/* The calling thread's own: not the dead thread's. */
	out[3] = cpu_ms(CLOCK_THREAD_CPUTIME_ID);

	/* A live thread spinning while the main thread sleeps. */
	g_spin_stop = 0;
	pthread_create(&t, NULL, th_spin, NULL);
	msleep(20);
	p0 = ru_ms(RUSAGE_SELF);
	m0 = cpu_ms(CLOCK_THREAD_CPUTIME_ID);
	msleep(300);
	out[4] = ru_ms(RUSAGE_SELF) - p0;
	out[5] = cpu_ms(CLOCK_THREAD_CPUTIME_ID) - m0;
	g_spin_stop = 1;
	pthread_join(t, NULL);
}

static void j_children_child(long *out)
{
	struct rusage ru;
	struct tms tm;
	long c0, c1;
	pid_t pid;
	int st, pfd[2];
	char b;

	/* A child whose thread burned 300 ms, waited for. */
	c0 = ru_ms(RUSAGE_CHILDREN);
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		pthread_create(&t, NULL, th_burn, (void *)300L);
		pthread_join(t, NULL);
		_exit(0);
	}
	memset(&ru, 0, sizeof(ru));
	if (pid > 0 && wait4(pid, &st, 0, &ru) == pid)
		out[0] = tv_ms(&ru.ru_utime) + tv_ms(&ru.ru_stime);
	out[1] = ru_ms(RUSAGE_CHILDREN) - c0;
	out[2] = times(&tm) == (clock_t)-1 ?
			 -1 :
			 clk_to_ms(tm.tms_cutime + tm.tms_cstime);
	out[3] = proc_stat_ms(0);

	/* A child that waited for a grandchild that burned 300 ms: the
	 * grandchild's time comes with the child's. */
	c0 = ru_ms(RUSAGE_CHILDREN);
	pid = fork();
	if (pid == 0) {
		pid_t g = fork();

		if (g == 0) {
			burn_ms(300);
			_exit(0);
		}
		if (g > 0)
			waitpid(g, NULL, 0);
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, &st, 0);
	out[4] = ru_ms(RUSAGE_CHILDREN) - c0;

	/* A child that burned 300 ms and exited is not counted until it is
	 * waited for. */
	if (pipe(pfd) != 0)
		return;
	c0 = ru_ms(RUSAGE_CHILDREN);
	pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		burn_ms(300);
		_exit(0); /* the pipe closes with the process */
	}
	close(pfd[1]);
	while (read(pfd[0], &b, 1) < 0 && errno == EINTR)
		;
	close(pfd[0]);
	msleep(100);
	c1 = ru_ms(RUSAGE_CHILDREN);
	out[5] = c1 - c0;
	if (pid > 0)
		waitpid(pid, &st, 0);
	out[6] = ru_ms(RUSAGE_CHILDREN) - c0;
}

static void t_cputime(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- j. processor time is the process's, live and dead"
	       " threads\n");
	ok = run_child(j_self_child, r, 6, 15000);
	CHECK(ok == 0 && r[0] >= 250,
	      "getrusage(RUSAGE_SELF) counts a thread that burned 300 ms and"
	      " exited (%ld ms)", r[0]);
	CHECK(ok == 0 && r[1] >= 250, "times() counts it (%ld ms)", r[1]);
	if (r[2] != -2)
		CHECK(ok == 0 && r[2] >= 250,
		      "/proc/<pid>/stat utime+stime count it (%ld ms)", r[2]);
	CHECK(ok == 0 && r[3] >= 0 && r[3] < 100,
	      "CLOCK_THREAD_CPUTIME_ID is the main thread's own (%ld ms)",
	      r[3]);
	CHECK(ok == 0 && r[4] >= 200 && r[5] >= 0 && r[5] < 50,
	      "a live thread spinning 300 ms: RUSAGE_SELF moves (%ld ms),"
	      " the sleeping main thread's clock does not (%ld ms)", r[4],
	      r[5]);

	ok = run_child(j_children_child, r, 7, 20000);
	CHECK(ok == 0 && r[0] >= 250,
	      "wait4() reports the child with the thread that burned 300 ms"
	      " (%ld ms)", r[0]);
	CHECK(ok == 0 && r[1] >= 250,
	      "getrusage(RUSAGE_CHILDREN) after the wait counts it (%ld ms)",
	      r[1]);
	CHECK(ok == 0 && r[2] >= 250,
	      "times() tms_cutime+tms_cstime count it (%ld ms)", r[2]);
	if (r[3] != -2)
		CHECK(ok == 0 && r[3] >= 250,
		      "/proc/<pid>/stat cutime+cstime count it (%ld ms)", r[3]);
	CHECK(ok == 0 && r[4] >= 250,
	      "a waited-for child's own waited-for child is counted with it"
	      " (%ld ms)", r[4]);
	CHECK(ok == 0 && r[5] >= 0 && r[5] < 50,
	      "a child that exited is not counted before it is waited for"
	      " (%ld ms)", r[5]);
	CHECK(ok == 0 && r[6] >= 250, "and is after (%ld ms)", r[6]);
}

/* ------------------------------------------------------------------ */
/* k. Signals pending on the process, not on one of its threads.        */

static int pending_has(int sig)
{
	sigset_t set;

	sigemptyset(&set);
	if (sigpending(&set) != 0)
		return -1;
	return sigismember(&set, sig);
}

static void block_two(int a, int b)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, a);
	if (b)
		sigaddset(&set, b);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
}

/* sigtimedwait() for `sig' without waiting: the signal, or -1. */
static int take_now(int sig, siginfo_t *si)
{
	struct timespec zero = { 0, 0 };
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, sig);
	return sigtimedwait(&set, si, &zero);
}

static volatile int g_k_ready;
static volatile int g_k_got1, g_k_got2;
static volatile long g_k_pid2;

static void *th_k_sigwait(void *p)
{
	sigset_t set;
	int s = 0;

	(void)p;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	__sync_fetch_and_add(&g_k_ready, 1);
	if (sigwait(&set, &s) == 0)
		g_k_got1 = s;
	return NULL;
}

static void *th_k_timedwait(void *p)
{
	struct timespec ts = { 5, 0 };
	siginfo_t si;
	sigset_t set;
	int r;

	(void)p;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	memset(&si, 0, sizeof(si));
	__sync_fetch_and_add(&g_k_ready, 1);
	r = sigtimedwait(&set, &si, &ts);
	g_k_got2 = r;
	g_k_pid2 = si.si_pid;
	return NULL;
}

/* Every thread blocks the two signals; one waits in sigwait(), one in
 * sigtimedwait(), the main thread sleeps; another process signals the
 * process. */
static void k_wait_child(long *out)
{
	pthread_t a, b;
	pid_t pid;
	int st;

	block_two(SIGUSR1, SIGUSR2);
	g_k_ready = 0;
	g_k_got1 = g_k_got2 = 0;
	pthread_create(&a, NULL, th_k_sigwait, NULL);
	pthread_create(&b, NULL, th_k_timedwait, NULL);
	if (wait_flag(&g_k_ready, 2, 3000) != 0)
		return;
	msleep(100);
	pid = fork();
	if (pid == 0) {
		kill(getppid(), SIGUSR1);
		kill(getppid(), SIGUSR2);
		_exit(0);
	}
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	if (pid > 0)
		wait_limited(pid, &st, 3000);
	out[0] = g_k_got1 == SIGUSR1;
	out[1] = g_k_got2 == SIGUSR2 && g_k_pid2 == pid;
	out[2] = pending_has(SIGUSR1) == 0 && pending_has(SIGUSR2) == 0;
}

static volatile int g_k_seen, g_k_took, g_k_again;

static void *th_k_take(void *p)
{
	siginfo_t si;

	(void)p;
	g_k_seen = pending_has(SIGUSR1) == 1;
	memset(&si, 0, sizeof(si));
	g_k_took = take_now(SIGUSR1, &si) == SIGUSR1 &&
		   si.si_code == SI_USER && si.si_pid == getpid();
	g_k_again = take_now(SIGUSR1, &si) == -1 && errno == EAGAIN;
	return NULL;
}

/* Every thread blocks the signal: it stays pending on the process, every
 * thread sees it, one takes it. */
static void k_blocked_child(long *out)
{
	siginfo_t s1, s2, s3;
	pthread_t t;
	int r1, r2, r3;

	block_two(SIGUSR1, SIGUSR2);
	kill(getpid(), SIGUSR1);
	out[0] = pending_has(SIGUSR1) == 1;
	g_k_seen = g_k_took = g_k_again = 0;
	pthread_create(&t, NULL, th_k_take, NULL);
	pthread_join(t, NULL);
	out[1] = g_k_seen;
	out[2] = g_k_took && g_k_again;
	out[3] = pending_has(SIGUSR1) == 0;

	/* An ordinary signal sent twice is pending once. */
	kill(getpid(), SIGUSR2);
	kill(getpid(), SIGUSR2);
	r1 = take_now(SIGUSR2, &s1);
	r2 = take_now(SIGUSR2, &s2);
	out[4] = r1 == SIGUSR2 && r2 == -1;

	/* ...but once to the thread and once to the process is twice. */
	kill(getpid(), SIGUSR2);
	pthread_kill(pthread_self(), SIGUSR2);
	r1 = take_now(SIGUSR2, &s1);
	r2 = take_now(SIGUSR2, &s2);
	r3 = take_now(SIGUSR2, &s3);
	out[5] = r1 == SIGUSR2 && r2 == SIGUSR2 && r3 == -1 && errno == EAGAIN;
}

/* Every thread blocks the signal, which is pending on the process; then
 * one thread unblocks it and runs the handler. */
static void k_unblock_child(long *out)
{
	pthread_t w;

	set_handler(SIGUSR1, h_record);
	block_sig(SIG_BLOCK, SIGUSR1);
	g_hits = 0;
	kill(getpid(), SIGUSR1);
	msleep(100);
	out[0] = g_hits == 0;
	if (start_waiter(&w, SIGUSR1) != 0)
		return;
	wait_flag(&g_hits, 1, 3000);
	msleep(50);
	out[1] = g_hits == 1 && pthread_equal(g_hit_thread, w);
	out[2] = pending_has(SIGUSR1) == 0;
	stop_waiter(w);
}

/* Realtime signals to the process: one each per send, with its value (the
 * pointer: the one both siginfo layouts carry from sigqueue()), in order;
 * the lower number first. */
static void *th_k_rt_take(void *p)
{
	long *out = p;
	int order = 1, codes = 1, n = 0;
	siginfo_t si;

	for (int i = 0; i < 8; i++) {
		memset(&si, 0, sizeof(si));
		if (take_now(SIGRTMIN + 1, &si) != SIGRTMIN + 1)
			break;
		n++;
		if ((long)si.si_ptr != 100 + i)
			order = 0;
		if (si.si_code != SI_QUEUE || si.si_pid != getpid())
			codes = 0;
	}
	out[0] = n;
	out[1] = order && codes;
	out[2] = take_now(SIGRTMIN + 1, &si) == -1 && errno == EAGAIN;
	return NULL;
}

static void k_rt_child(long *out)
{
	sigval_t v;
	sigset_t both;
	siginfo_t si;
	pthread_t t;

	block_two(SIGRTMIN + 1, SIGRTMIN + 2);
	for (int i = 0; i < 8; i++) {
		v.sival_ptr = (void *)(long)(100 + i);
		sigqueue(getpid(), SIGRTMIN + 1, v);
	}
	pthread_create(&t, NULL, th_k_rt_take, out);
	pthread_join(t, NULL);

	v.sival_ptr = (void *)1L;
	sigqueue(getpid(), SIGRTMIN + 2, v);
	v.sival_ptr = (void *)2L;
	sigqueue(getpid(), SIGRTMIN + 1, v);
	sigemptyset(&both);
	sigaddset(&both, SIGRTMIN + 1);
	sigaddset(&both, SIGRTMIN + 2);
	out[3] = sigwaitinfo(&both, &si) == SIGRTMIN + 1 &&
		 (long)si.si_ptr == 2 &&
		 sigwaitinfo(&both, &si) == SIGRTMIN + 2 &&
		 (long)si.si_ptr == 1;
}

/* A fork() child starts with nothing pending: not the process's, not the
 * thread's. */
static void k_fork_child(long *out)
{
	pid_t pid;
	int st;

	block_two(SIGUSR1, SIGUSR2);
	kill(getpid(), SIGUSR1);
	pthread_kill(pthread_self(), SIGUSR2);
	pid = fork();
	if (pid == 0)
		_exit(pending_has(SIGUSR1) == 0 && pending_has(SIGUSR2) == 0 ?
			      0 :
			      1);
	out[0] = pid > 0 && wait_limited(pid, &st, 3000) == 0 &&
		 WIFEXITED(st) && WEXITSTATUS(st) == 0;
	out[1] = pending_has(SIGUSR1) == 1 && pending_has(SIGUSR2) == 1;
}

/* Exec'd with signals pending and blocked: say which still are. */
static int probe_sigpend(int wfd)
{
	siginfo_t si;
	char r[4];

	r[0] = pending_has(SIGUSR1) == 1 ? 'P' : 'x';
	r[1] = pending_has(SIGUSR2) == 1 ? 'Q' : 'x';
	r[2] = pending_has(SIGHUP) == 1 ? 'H' : 'x';
	memset(&si, 0, sizeof(si));
	r[3] = take_now(SIGUSR1, &si) == SIGUSR1 && si.si_pid == getpid() ?
		       'T' :
		       'x';
	return write(wfd, r, 4) == 4 ? 0 : 3;
}

static char g_k_fdarg[16];

static void *th_k_exec(void *p)
{
	(void)p;
	pthread_kill(pthread_self(), SIGUSR2);
	execl(g_argv0, g_argv0, "--probe-sigpend", g_k_fdarg, (char *)NULL);
	_exit(4);
}

/* SIGUSR1 pending on the process, SIGUSR2 on the thread that execs, SIGHUP
 * on the main thread; all blocked. */
static void k_exec_case(int from_thread, const char *want)
{
	char buf[8];
	int pfd[2], st, w;
	pid_t pid;

	if (pipe(pfd) != 0) {
		CHECK(0, "pipe for the exec case");
		return;
	}
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		snprintf(g_k_fdarg, sizeof(g_k_fdarg), "%d", pfd[1]);
		block_two(SIGUSR1, SIGUSR2);
		block_sig(SIG_BLOCK, SIGHUP);
		kill(getpid(), SIGUSR1);
		pthread_kill(pthread_self(), SIGHUP);
		g_go = 0;
		if (from_thread) {
			pthread_create(&t, NULL, th_k_exec, NULL);
			for (;;)
				pause();
		}
		pthread_create(&t, NULL, th_g_idle, NULL);
		th_k_exec(NULL);
	}
	close(pfd[1]);
	memset(buf, 0, sizeof(buf));
	read_limited(pfd[0], buf, 4, 5000);
	close(pfd[0]);
	w = pid > 0 ? wait_limited(pid, &st, 5000) : -1;
	CHECK(strcmp(buf, want) == 0 && w == 0 && WIFEXITED(st) &&
		      WEXITSTATUS(st) == 0,
	      "exec from the %s thread of two keeps the process's pending"
	      " signal and the exec'ing thread's%s (\"%s\")",
	      from_thread ? "second" : "main",
	      from_thread ? ", not the main thread's" : "", buf);
}

static volatile int g_k_poll, g_k_rec, g_k_eagain, g_k_epoll;

static void *th_k_sigfd(void *p)
{
	struct signalfd_siginfo ssi;
	struct pollfd pf;
	sigset_t set;
	int fd;

	(void)p;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	fd = signalfd(-1, &set, SFD_NONBLOCK);
	__sync_fetch_and_add(&g_k_ready, 1);
	if (fd < 0)
		return NULL;
	pf.fd = fd;
	pf.events = POLLIN;
	pf.revents = 0;
	g_k_poll = poll(&pf, 1, 5000) == 1 && (pf.revents & POLLIN);
	memset(&ssi, 0, sizeof(ssi));
	g_k_rec = read(fd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi) &&
		  ssi.ssi_signo == SIGUSR1 && ssi.ssi_code == SI_USER &&
		  ssi.ssi_pid == (uint32_t)getpid();
	g_k_eagain = read(fd, &ssi, sizeof(ssi)) == -1 && errno == EAGAIN;
	close(fd);
	return NULL;
}

static void *th_k_epoll(void *p)
{
	struct signalfd_siginfo ssi;
	struct epoll_event ev;
	sigset_t set;
	int fd, ep;

	(void)p;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	fd = signalfd(-1, &set, SFD_NONBLOCK);
	ep = epoll_create1(0);
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	if (fd >= 0 && ep >= 0)
		epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
	__sync_fetch_and_add(&g_k_ready, 1);
	if (fd < 0 || ep < 0)
		return NULL;
	memset(&ev, 0, sizeof(ev));
	g_k_epoll = epoll_wait(ep, &ev, 1, 5000) == 1 && ev.data.fd == fd &&
		    read(fd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi) &&
		    ssi.ssi_signo == SIGUSR2;
	close(ep);
	close(fd);
	return NULL;
}

/* A signalfd in a thread other than the one that is signalled: poll() and
 * epoll_wait() wake for a signal to the process. */
static void k_sigfd_child(long *out)
{
	pthread_t a, b;

	block_two(SIGUSR1, SIGUSR2);
	g_k_ready = 0;
	g_k_poll = g_k_rec = g_k_eagain = g_k_epoll = 0;
	pthread_create(&a, NULL, th_k_sigfd, NULL);
	pthread_create(&b, NULL, th_k_epoll, NULL);
	if (wait_flag(&g_k_ready, 2, 3000) != 0)
		return;
	msleep(100);
	kill(getpid(), SIGUSR1);
	kill(getpid(), SIGUSR2);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	out[0] = g_k_poll;
	out[1] = g_k_rec;
	out[2] = g_k_eagain;
	out[3] = g_k_epoll;
}

/* SIGCONT takes pending stop signals away, the process's and a thread's;
 * a stop signal takes a pending SIGCONT away. */
static void k_cont_child(long *out)
{
	block_two(SIGTSTP, SIGTTIN);
	kill(getpid(), SIGTSTP);
	pthread_kill(pthread_self(), SIGTTIN);
	out[0] = pending_has(SIGTSTP) == 1 && pending_has(SIGTTIN) == 1;
	kill(getpid(), SIGCONT);
	out[1] = pending_has(SIGTSTP) == 0 && pending_has(SIGTTIN) == 0;

	block_sig(SIG_BLOCK, SIGCONT);
	kill(getpid(), SIGCONT);
	out[2] = pending_has(SIGCONT) == 1;
	kill(getpid(), SIGTSTP);
	out[3] = pending_has(SIGCONT) == 0 && pending_has(SIGTSTP) == 1;
}

/* The main thread blocks SIGTERM, another does not (how == 0), or every
 * thread blocks it and one unblocks it later (how == 1): either way a
 * SIGTERM to the process ends it. */
static void *th_k_unblock_later(void *p)
{
	(void)p;
	msleep(200);
	block_sig(SIG_UNBLOCK, SIGTERM);
	for (;;)
		pause();
	return NULL;
}

static int k_fatal_case(int how)
{
	pthread_t t;
	pid_t pid;
	int st;

	pid = fork();
	if (pid == 0) {
		block_sig(SIG_BLOCK, SIGTERM);
		if (how == 0)
			start_waiter(&t, SIGTERM);
		else
			pthread_create(&t, NULL, th_k_unblock_later, NULL);
		kill(getpid(), SIGTERM);
		msleep(3000);
		_exit(5);
	}
	if (pid < 0 || wait_limited(pid, &st, 6000) != 0)
		return -1;
	return WIFSIGNALED(st) ? WTERMSIG(st) : 100 + WEXITSTATUS(st);
}

/* The main thread is gone (pthread_exit()); the process's pending signals
 * stay for the thread left. */
static void *th_k_last(void *p)
{
	int wfd = (int)(long)p;
	siginfo_t si;
	char r[3];

	msleep(150);
	r[0] = pending_has(SIGUSR1) == 1 ? 'P' : 'x';
	r[1] = take_now(SIGUSR1, &si) == SIGUSR1 ? 'T' : 'x';
	kill(getpid(), SIGUSR2);
	r[2] = take_now(SIGUSR2, &si) == SIGUSR2 ? 'U' : 'x';
	if (write(wfd, r, 3) != 3)
		exit(3);
	exit(0);
	return NULL;
}

static void k_leader_gone_case(void)
{
	char buf[4];
	int pfd[2], st, w;
	pid_t pid;

	if (pipe(pfd) != 0) {
		CHECK(0, "pipe for the leader case");
		return;
	}
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		block_two(SIGUSR1, SIGUSR2);
		kill(getpid(), SIGUSR1);
		pthread_create(&t, NULL, th_k_last, (void *)(long)pfd[1]);
		pthread_exit(NULL);
	}
	close(pfd[1]);
	memset(buf, 0, sizeof(buf));
	read_limited(pfd[0], buf, 3, 5000);
	close(pfd[0]);
	w = pid > 0 ? wait_limited(pid, &st, 5000) : -1;
	CHECK(strcmp(buf, "PTU") == 0 && w == 0 && WIFEXITED(st) &&
		      WEXITSTATUS(st) == 0,
	      "the main thread gone (pthread_exit()): the process's pending"
	      " signal stays for the thread left, and a new one reaches it"
	      " (\"%s\")", buf);
}

static void t_proc_pending(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- k. signals pending on the process\n");
	ok = run_child(k_wait_child, r, 3, 10000);
	CHECK(ok == 0 && r[0] == 1,
	      "every thread blocks it: a signal from another process reaches"
	      " the thread in sigwait() (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 1,
	      "and the thread in sigtimedwait(), with the sender's pid"
	      " (%ld)", r[1]);
	CHECK(ok == 0 && r[2] == 1, "neither is left pending (%ld)", r[2]);

	ok = run_child(k_blocked_child, r, 6, 10000);
	CHECK(ok == 0 && r[0] == 1 && r[1] == 1,
	      "every thread blocks it: sigpending() shows it in the sender"
	      " and in another thread (%ld, %ld)", r[0], r[1]);
	CHECK(ok == 0 && r[2] == 1 && r[3] == 1,
	      "one thread takes it (SI_USER, the pid), once; then it is"
	      " pending nowhere (%ld, %ld)", r[2], r[3]);
	CHECK(ok == 0 && r[4] == 1,
	      "an ordinary signal sent twice is pending once (%ld)", r[4]);
	CHECK(ok == 0 && r[5] == 1,
	      "sent to the thread and to the process it is pending twice"
	      " (%ld)", r[5]);

	ok = run_child(k_unblock_child, r, 3, 10000);
	CHECK(ok == 0 && r[0] == 1 && r[1] == 1 && r[2] == 1,
	      "pending on the process while every thread blocks it, handled"
	      " by the thread that unblocks it (%ld, %ld, %ld)", r[0], r[1],
	      r[2]);

	ok = run_child(k_rt_child, r, 4, 10000);
	CHECK(ok == 0 && r[0] == 8 && r[1] == 1 && r[2] == 1,
	      "a realtime signal queued 8 times to the process: taken 8 times"
	      " in order, SI_QUEUE and each value, then EAGAIN (%ld, %ld,"
	      " %ld)", r[0], r[1], r[2]);
	CHECK(ok == 0 && r[3] == 1,
	      "two realtime signals: the lower number is taken first (%ld)",
	      r[3]);

	ok = run_child(k_fork_child, r, 2, 10000);
	CHECK(ok == 0 && r[0] == 1 && r[1] == 1,
	      "a fork() child has nothing pending; the parent keeps its own"
	      " and its process's (%ld, %ld)", r[0], r[1]);

	k_exec_case(0, "PQHT");
	k_exec_case(1, "PQxT");

	ok = run_child(k_sigfd_child, r, 4, 10000);
	CHECK(ok == 0 && r[0] == 1 && r[1] == 1 && r[2] == 1,
	      "a signalfd in another thread: poll() wakes for a signal to the"
	      " process, read() gives its record, then EAGAIN (%ld, %ld, %ld)",
	      r[0], r[1], r[2]);
	CHECK(ok == 0 && r[3] == 1,
	      "and epoll_wait() on a signalfd wakes for one (%ld)", r[3]);

	ok = run_child(k_cont_child, r, 4, 10000);
	CHECK(ok == 0 && r[0] == 1 && r[1] == 1,
	      "SIGCONT takes away the pending stop signals of the process and"
	      " of the thread (%ld, %ld)", r[0], r[1]);
	CHECK(ok == 0 && r[2] == 1 && r[3] == 1,
	      "a stop signal takes away a pending SIGCONT (%ld, %ld)", r[2],
	      r[3]);

	ok = k_fatal_case(0);
	CHECK(ok == SIGTERM,
	      "SIGTERM to a process whose main thread blocks it ends the"
	      " process (%d)", ok);
	ok = k_fatal_case(1);
	CHECK(ok == SIGTERM,
	      "SIGTERM pending on a process whose threads all block it ends it"
	      " once one unblocks it (%d)", ok);

	k_leader_gone_case();
}

/* ------------------------------------------------------------------ */
/* m. Group stop: a stop signal stops every thread of the process.     */

#ifndef SYS_tgkill
#define SYS_tgkill SYS_TGKILL
#endif

/* Shared with the target process (MAP_SHARED, made before the fork):
 * [0] a spinning thread's count, [1] a napping thread's count, [2..4] the
 * three thread ids, [5] how many threads are going. */
static volatile long *g_m_sh;
static volatile int g_m_cld_stopped, g_m_cld_continued;

static void h_m_chld(int s, siginfo_t *si, void *uc)
{
	(void)s;
	(void)uc;
	if (si->si_code == CLD_STOPPED)
		__sync_fetch_and_add(&g_m_cld_stopped, 1);
	else if (si->si_code == CLD_CONTINUED)
		__sync_fetch_and_add(&g_m_cld_continued, 1);
}

static long m_tid(void)
{
	return (long)syscall(SYS_gettid);
}

static void *th_m_spin(void *p)
{
	(void)p;
	g_m_sh[3] = m_tid();
	__sync_fetch_and_add(&g_m_sh[5], 1);
	for (;;)
		__sync_fetch_and_add(&g_m_sh[0], 1);
	return NULL;
}

static void *th_m_nap(void *p)
{
	(void)p;
	g_m_sh[4] = m_tid();
	__sync_fetch_and_add(&g_m_sh[5], 1);
	for (;;) {
		msleep(1);
		__sync_fetch_and_add(&g_m_sh[1], 1);
	}
	return NULL;
}

/* The process to stop: a spinning thread, a thread napping 1 ms at a
 * time, and the main thread asleep in pause(). */
static pid_t m_target(void)
{
	pid_t pid;

	for (int i = 0; i < 6; i++)
		g_m_sh[i] = 0;
	pid = fork();
	if (pid == 0) {
		pthread_t a, b;

		g_m_sh[2] = m_tid();
		pthread_create(&a, NULL, th_m_spin, NULL);
		pthread_create(&b, NULL, th_m_nap, NULL);
		for (;;)
			pause();
	}
	if (pid > 0) {
		long end = now_ms() + 3000;

		while ((g_m_sh[5] < 2 || g_m_sh[0] == 0 || g_m_sh[1] == 0) &&
		       now_ms() < end)
			msleep(2);
	}
	return pid;
}

/* waitpid(pid, st, opts) with a time limit: the pid, or 0 when nothing
 * came in time (nothing is killed). */
static pid_t m_wait(pid_t pid, int *st, int opts, int ms)
{
	long end = now_ms() + ms;

	for (;;) {
		pid_t w = waitpid(pid, st, opts | WNOHANG);

		if (w != 0)
			return w;
		if (now_ms() >= end)
			return 0;
		msleep(2);
	}
}

/* How many of the target's three threads /proc shows stopped ('T');
 * 3 where there is no /proc. */
static long m_stopped_threads(void)
{
	long n = 0;

	if (!proc_exists())
		return 3;
	for (int i = 2; i <= 4; i++) {
		char path[64], buf[512], *rp;
		int fd, len;

		snprintf(path, sizeof(path), "/proc/%ld/stat", g_m_sh[i]);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		len = (int)read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (len <= 0)
			continue;
		buf[len] = '\0';
		rp = strrchr(buf, ')');
		if (rp && rp[1] == ' ' && rp[2] == 'T')
			n++;
	}
	return n;
}

/* Stopped -- no thread makes progress -- or going on: both counts move. */
static long m_frozen(void)
{
	long a = g_m_sh[0], b = g_m_sh[1];

	msleep(150);
	return g_m_sh[0] == a && g_m_sh[1] == b;
}

static void m_stop_child(long *out)
{
	struct sigaction sa;
	pid_t pid;
	int st;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = h_m_chld;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGCHLD, &sa, NULL);
	pid = m_target();
	if (pid <= 0)
		return;

	/* kill(SIGSTOP): every thread stops, reported once. */
	kill(pid, SIGSTOP);
	out[0] = m_wait(pid, &st, WUNTRACED, 3000) == pid && WIFSTOPPED(st) &&
		 WSTOPSIG(st) == SIGSTOP;
	out[1] = m_frozen();
	out[2] = m_stopped_threads();
	out[3] = waitpid(pid, &st, WUNTRACED | WNOHANG) == 0;
	msleep(50);
	out[4] = g_m_cld_stopped;

	/* SIGCONT: every thread goes on, reported once. */
	kill(pid, SIGCONT);
	out[5] = m_wait(pid, &st, WCONTINUED, 3000) == pid &&
		 WIFCONTINUED(st);
	out[6] = waitpid(pid, &st, WCONTINUED | WNOHANG) == 0;
	out[7] = !m_frozen();
	msleep(50);
	out[8] = g_m_cld_continued;

	/* SIGTSTP (default action) sent to one thread stops them all. */
	syscall(SYS_tgkill, (long)pid, g_m_sh[4], SIGTSTP);
	out[9] = m_wait(pid, &st, WUNTRACED, 3000) == pid && WIFSTOPPED(st) &&
		 WSTOPSIG(st) == SIGTSTP && m_frozen() &&
		 m_stopped_threads() == 3;

	/* SIGKILL ends it stopped. */
	kill(pid, SIGKILL);
	out[10] = m_wait(pid, &st, 0, 3000) == pid && WIFSIGNALED(st) &&
		  WTERMSIG(st) == SIGKILL;
	if (out[10] != 1)
		waitpid(pid, &st, 0);

	/* Any other signal whose default action ends it waits for the
	 * continue: stopped, the process takes nothing. */
	pid = m_target();
	if (pid <= 0)
		return;
	kill(pid, SIGSTOP);
	out[11] = m_wait(pid, &st, WUNTRACED, 3000) == pid && WIFSTOPPED(st);
	kill(pid, SIGTERM);
	out[11] = out[11] && m_frozen() && waitpid(pid, &st, WNOHANG) == 0;
	kill(pid, SIGCONT);
	out[12] = m_wait(pid, &st, 0, 3000) == pid && WIFSIGNALED(st) &&
		  WTERMSIG(st) == SIGTERM;
	if (out[12] != 1) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
	}
}

/* SIGTSTP with a handler, unblocked in one thread only: that thread runs
 * the handler and nothing stops. */
static void *th_m_tstp(void *p)
{
	(void)p;
	block_sig(SIG_UNBLOCK, SIGTSTP);
	g_m_sh[5] = 1;
	while (!g_hits)
		msleep(1);
	_exit(pthread_equal(g_hit_thread, pthread_self()) ? 0 : 1);
	return NULL;
}

static void m_tstp_child(long *out)
{
	pid_t pid, w;
	int st;

	g_m_sh[5] = 0;
	pid = fork();
	if (pid == 0) {
		pthread_t h, s;

		g_hits = 0;
		set_handler(SIGTSTP, h_record);
		block_sig(SIG_BLOCK, SIGTSTP);
		g_spin_stop = 0;
		pthread_create(&s, NULL, th_spin, NULL);
		pthread_create(&h, NULL, th_m_tstp, NULL);
		for (;;)
			pause();
	}
	if (pid <= 0)
		return;
	{
		long end = now_ms() + 3000;

		while (!g_m_sh[5] && now_ms() < end)
			msleep(2);
	}
	kill(pid, SIGTSTP);
	st = 0;
	w = m_wait(pid, &st, WUNTRACED, 3000);
	out[0] = w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	if (w != pid || WIFSTOPPED(st)) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
	}
}

/* One thread stops the process while another calls exit(): whichever
 * comes first, the process ends with the exit() status (continued first
 * when it stopped), and nothing hangs. */
static void *th_m_race_stop(void *p)
{
	(void)p;
	while (!g_m_sh[5])
		;
	kill(getpid(), SIGSTOP);
	for (;;)
		pause();
	return NULL;
}

static void *th_m_race_exit(void *p)
{
	(void)p;
	while (!g_m_sh[5])
		;
	exit(5);
	return NULL;
}

static void m_race_child(long *out)
{
	long ended = 0, stops = 0;

	for (int i = 0; i < 20; i++) {
		pid_t pid;
		int st, n = 0;

		g_m_sh[5] = 0;
		pid = fork();
		if (pid == 0) {
			pthread_t a, b;

			pthread_create(&a, NULL, th_m_race_stop, NULL);
			pthread_create(&b, NULL, th_m_race_exit, NULL);
			g_m_sh[5] = 1;
			for (;;)
				pause();
		}
		if (pid <= 0)
			break;
		for (;;) {
			pid_t w = m_wait(pid, &st, WUNTRACED, 3000);

			if (w == pid && WIFSTOPPED(st) && n++ < 3) {
				stops++;
				kill(pid, SIGCONT);
				continue;
			}
			if (w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 5)
				ended++;
			else if (w != pid || WIFSTOPPED(st)) {
				kill(pid, SIGKILL);
				waitpid(pid, &st, 0);
			}
			break;
		}
	}
	out[0] = ended;
	out[1] = stops;
}

static void t_group_stop(void)
{
	long r[RC_MAX];
	void *sh;
	int ok;

	printf("-- m. group stop\n");
	sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		CHECK(0, "mmap(MAP_SHARED | MAP_ANONYMOUS) for the counters");
		return;
	}
	g_m_sh = sh;

	ok = run_child(m_stop_child, r, 13, 30000);
	CHECK(ok == 0 && r[0] == 1,
	      "kill(SIGSTOP) to a process of three threads: waitpid(WUNTRACED)"
	      " reports it stopped by SIGSTOP (%ld)", r[0]);
	CHECK(ok == 0 && r[1] == 1,
	      "no thread makes progress: the spinning one and the napping one"
	      " stand still (%ld)", r[1]);
	CHECK(ok == 0 && r[2] == 3,
	      "/proc/<tid>/stat shows all three threads stopped (%ld)", r[2]);
	CHECK(ok == 0 && r[3] == 1 && r[4] == 1,
	      "the stop is reported once: waitpid(WUNTRACED) again finds"
	      " nothing (%ld), one SIGCHLD with CLD_STOPPED (%ld)", r[3], r[4]);
	CHECK(ok == 0 && r[5] == 1 && r[6] == 1,
	      "SIGCONT: waitpid(WCONTINUED) reports it once (%ld, %ld)", r[5],
	      r[6]);
	CHECK(ok == 0 && r[7] == 1 && r[8] == 1,
	      "every thread goes on (%ld); one SIGCHLD with CLD_CONTINUED"
	      " (%ld)", r[7], r[8]);
	CHECK(ok == 0 && r[9] == 1,
	      "SIGTSTP (default action) sent to one thread stops all three"
	      " (%ld)", r[9]);
	CHECK(ok == 0 && r[10] == 1,
	      "SIGKILL ends the stopped process (%ld)", r[10]);
	CHECK(ok == 0 && r[11] == 1 && r[12] == 1,
	      "SIGTERM (default action) to the stopped process waits: it stays"
	      " stopped (%ld) and ends by SIGTERM once continued (%ld)", r[11],
	      r[12]);

	ok = run_child(m_tstp_child, r, 1, 10000);
	CHECK(ok == 0 && r[0] == 1,
	      "SIGTSTP with a handler, unblocked in one thread: that thread"
	      " runs it and nothing stops (%ld)", r[0]);

	ok = run_child(m_race_child, r, 2, 60000);
	CHECK(ok == 0 && r[0] == 20,
	      "one thread stops the process as another calls exit(5): it ends"
	      " with status 5 every time (%ld of 20, %ld stopped first)", r[0],
	      r[1]);

	munmap(sh, 4096);
	g_m_sh = NULL;
}

/* ------------------------------------------------------------------ */
/* n. The parent process whose main thread is gone.                   */

/* The parent's main thread is gone (pthread_exit); another of its threads
 * is told of its child's exit and stop by SIGCHLD and reaps the child.
 * The exit status is a mask of what went wrong. */
static void *th_n_parent(void *p)
{
	struct timespec lim = { 3, 0 };
	sigset_t set;
	siginfo_t si;
	pid_t g;
	int st, bad = 0;

	(void)p;
	msleep(50); /* the main thread has gone */
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	g = fork();
	if (g == 0)
		_exit(9);
	memset(&si, 0, sizeof(si));
	if (sigtimedwait(&set, &si, &lim) != SIGCHLD || si.si_pid != g ||
	    si.si_code != CLD_EXITED || si.si_status != 9)
		bad |= 1;
	if (waitpid(g, &st, 0) != g || !WIFEXITED(st) || WEXITSTATUS(st) != 9)
		bad |= 2;

	g = fork();
	if (g == 0) {
		raise(SIGSTOP);
		_exit(0);
	}
	memset(&si, 0, sizeof(si));
	if (sigtimedwait(&set, &si, &lim) != SIGCHLD || si.si_pid != g ||
	    si.si_code != CLD_STOPPED || si.si_status != SIGSTOP)
		bad |= 4;
	kill(g, SIGKILL);
	if (waitpid(g, &st, 0) != g || !WIFSIGNALED(st))
		bad |= 8;
	exit(bad);
	return NULL;
}

static void n_parent_child(long *out)
{
	pid_t pid = fork();
	int st;

	if (pid == 0) {
		pthread_t t;

		block_sig(SIG_BLOCK, SIGCHLD);
		pthread_create(&t, NULL, th_n_parent, NULL);
		pthread_exit(NULL);
	}
	if (pid <= 0)
		return;
	out[0] = wait_limited(pid, &st, 10000) == 0 && WIFEXITED(st) ?
			 WEXITSTATUS(st) :
			 -1;
}

static void t_proc_clocks(void)
{
	long r[RC_MAX];
	int ok;

	printf("-- n. the parent process whose main thread is gone\n");
	ok = run_child(n_parent_child, r, 1, 15000);
	CHECK(ok == 0 && r[0] == 0,
	      "the main thread gone, another thread is sent SIGCHLD for its"
	      " child's exit (CLD_EXITED) and stop (CLD_STOPPED) and reaps it"
	      " (what failed: %ld)", r[0]);
}

/* ------------------------------------------------------------------ */
/* o. Threads made after the main thread is gone.                      */

enum o_how { O_EXIT, O_RETURN, O_EXEC_A, O_EXEC_B };

static enum o_how g_o_how;
static int g_o_wfd = -1; /* to the parent */
static volatile int g_o_a_gone;

static void o_exec_probe(void)
{
	char fd[16];

	snprintf(fd, sizeof(fd), "%d", g_o_wfd);
	execl(g_argv0, g_argv0, "--probe-mark", fd, (char *)NULL);
	_exit(97);
}

static void *th_o_c(void *p)
{
	(void)p;
	if (write(g_o_wfd, "c", 1) != 1)
		_exit(96);
	return NULL;
}

/* B: made by A after the main thread had gone. */
static void *th_o_b(void *p)
{
	pthread_t c;

	(void)p;
	if (write(g_o_wfd, "b", 1) != 1)
		_exit(96);
	if (g_o_how == O_EXEC_B) {
		msleep(100);
		o_exec_probe();
	}
	if (g_o_how == O_RETURN) {
		/* A gone as well: a thread made now, then on until killed. */
		while (!g_o_a_gone)
			msleep(5);
		msleep(50);
		if (pthread_create(&c, NULL, th_o_c, NULL) != 0 ||
		    pthread_join(c, NULL) != 0)
			_exit(95);
		if (write(g_o_wfd, "d", 1) != 1)
			_exit(96);
	}
	for (;;)
		msleep(1000);
	return NULL;
}

/* A: made by the main thread, which is gone when it makes B. */
static void *th_o_a(void *p)
{
	pthread_t b;

	(void)p;
	msleep(100);
	if (pthread_create(&b, NULL, th_o_b, NULL) != 0)
		_exit(94);
	msleep(100);
	switch (g_o_how) {
	case O_EXIT:
		exit(7);
	case O_EXEC_A:
		o_exec_probe();
		break;
	case O_EXEC_B:
		for (;;)
			msleep(1000);
	case O_RETURN:
		break;
	}
	g_o_a_gone = 1;
	return NULL;
}

static void o_case(enum o_how how)
{
	static const char *const name[] = { "exit() in A", "A returns",
					    "exec in A", "exec in B" };
	static const char *const want[] = { "b", "bcd", "bmark", "bmark" };
	char buf[16];
	int pfd[2], st = 0, w, got;
	pid_t pid;

	if (pipe(pfd) != 0) {
		CHECK(0, "%s: pipe", name[how]);
		return;
	}
	pid = fork();
	if (pid == 0) {
		pthread_t a;

		close(pfd[0]);
		g_o_how = how;
		g_o_wfd = pfd[1];
		if (pthread_create(&a, NULL, th_o_a, NULL) != 0)
			_exit(93);
		pthread_exit(NULL);
	}
	close(pfd[1]);
	got = read_limited(pfd[0], buf, (int)strlen(want[how]), 5000);
	CHECK(got == (int)strlen(want[how]) && strcmp(buf, want[how]) == 0,
	      "main thread gone, A makes B: %s: %s (got \"%s\")", name[how],
	      how == O_EXIT     ? "B ran" :
	      how == O_RETURN   ? "B runs on and makes a thread after A has"
				  " gone too" :
				  "the program ran",
	      buf);
	if (how == O_RETURN) {
		CHECK(kill(pid, SIGKILL) == 0, "%s: kill(SIGKILL)", name[how]);
		w = wait_limited(pid, &st, 5000);
		CHECK(w == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
		      "%s: SIGKILL ends the process and the parent's waitpid()"
		      " returns (0x%x)", name[how], st);
	} else {
		w = wait_limited(pid, &st, 5000);
		CHECK(w == 0 && WIFEXITED(st) &&
			      WEXITSTATUS(st) == (how == O_EXIT ? 7 : 0),
		      "%s: %s, the parent's waitpid() returns status %d"
		      " (0x%x)", name[how],
		      how == O_EXIT ? "B is killed with the process" :
				      "the other thread is gone with the exec",
		      how == O_EXIT ? 7 : 0, st);
	}
	close(pfd[0]);
}

/* A tgkill() naming the main thread, which is gone: queued on it and never
 * acted on -- not handled by a thread that is still there. */
static void *th_o_tg(void *p)
{
	long r[2];

	(void)p;
	msleep(100);
	r[0] = syscall(SYS_tgkill, (long)getpid(), (long)getpid(), SIGUSR1);
	msleep(200);
	r[1] = g_hits;
	if (write(g_o_wfd, r, sizeof(r)) != (ssize_t)sizeof(r))
		_exit(96);
	exit(0);
}

static void o_tgkill(void)
{
	char buf[2 * sizeof(long) + 1];
	long r[2] = { -1, -1 };
	int pfd[2], st = 0, w, got;
	pid_t pid;

	if (pipe(pfd) != 0) {
		CHECK(0, "tgkill: pipe");
		return;
	}
	pid = fork();
	if (pid == 0) {
		pthread_t t;

		close(pfd[0]);
		g_o_wfd = pfd[1];
		g_hits = 0;
		set_handler(SIGUSR1, h_count);
		if (pthread_create(&t, NULL, th_o_tg, NULL) != 0)
			_exit(93);
		pthread_exit(NULL);
	}
	close(pfd[1]);
	got = read_limited(pfd[0], buf, (int)sizeof(r), 5000);
	if (got == (int)sizeof(r))
		memcpy(r, buf, sizeof(r));
	close(pfd[0]);
	w = wait_limited(pid, &st, 5000);
	CHECK(w == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && r[0] == 0 &&
		      r[1] == 0,
	      "tgkill() naming the main thread that is gone: succeeds, and the"
	      " thread still there does not take the signal (%ld, %ld handled,"
	      " 0x%x)", r[0], r[1], st);
}

static void t_more(void)
{
	printf("-- o. threads made after the main thread is gone\n");
	o_case(O_EXIT);
	o_case(O_RETURN);
	o_case(O_EXEC_A);
	o_case(O_EXEC_B);
	o_tgkill();
}

/* ------------------------------------------------------------------ */

static void watchdog(int s)
{
	static const char m[] = "FAIL threadtest hung (watchdog)\n";

	(void)s;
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

int main(int argc, char **argv)
{
	static char self[4096];
	const char *tmp;

	if (argc > 2 && strcmp(argv[1], "--probe-wait") == 0)
		return probe_wait(atoi(argv[2]));
	if (argc > 2 && strcmp(argv[1], "--probe-sigdisp") == 0)
		return probe_sigdisp(atoi(argv[2]));
	if (argc > 2 && strcmp(argv[1], "--probe-sigpend") == 0)
		return probe_sigpend(atoi(argv[2]));
	if (argc > 2 && strcmp(argv[1], "--probe-mark") == 0) {
		if (write(atoi(argv[2]), "mark", 4) < 0)
			return 3;
		return 0;
	}

	g_argv0 = find_self(argv[0], self, sizeof(self));
	if (!g_argv0) {
		printf("FAIL cannot find myself as %s (run with a path)\n",
		       argv[0]);
		return 1;
	}
	tmp = getenv("TMPDIR");
	snprintf(g_tmp, sizeof(g_tmp), "%s/threadtest.%d",
		 tmp && *tmp ? tmp : "/tmp", (int)getpid());
	if (mkdir(g_tmp, 0700) != 0) {
		printf("FAIL cannot make %s\n", g_tmp);
		return 1;
	}
	signal(SIGALRM, watchdog);
	alarm(600);
	setvbuf(stdout, NULL, _IOLBF, 0);

	t_proc_fd_race();
	t_wait_after_leader_exit();
	t_wait_after_exec_takeover();
	t_vfork();
	t_main_exit();
	t_sigactions();
	t_fs_context();
	t_timers();
	t_cputime();
	t_proc_pending();
	t_group_stop();
	t_proc_clocks();
	t_more();

	rmdir(g_tmp);
	printf("threadtest: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
