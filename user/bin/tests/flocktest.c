// LikeOS - flocktest: advisory whole-file locks, flock(2)
//
// Copyright (C) 2026 The LikeOS Project

/*
 * NAME
 *   flocktest - check flock(2) between descriptors and processes
 *
 * SYNOPSIS
 *   flocktest [DIR]
 *
 * DESCRIPTION
 *   Works in a directory flocktest.<pid> made inside DIR (default /tmp) and
 *   removes it again.  Every check prints a PASS or FAIL line; the last line
 *   counts them, and the exit status is 0 only when nothing failed.
 *
 *    1. the operation word: EINVAL for 0, LOCK_NB alone, LOCK_SH|LOCK_EX;
 *       EBADF for -1 and a closed descriptor; LOCK_MAND requests ignored.
 *    2. two open()s of one file in one process are two owners: shared with
 *       shared, exclusive against both (EWOULDBLOCK with LOCK_NB), the same
 *       mode again is success, LOCK_UN of nothing is success.
 *    3. dup(): closing one of two descriptors keeps the lock, closing the
 *       last releases it; dup2() over the last one releases it too.
 *    4. fork(): the child's inherited descriptor holds the same lock (it can
 *       lock again without waiting, and its LOCK_UN releases the parent's);
 *       the child exiting does not release what the parent still holds.
 *    5. two processes: a blocking LOCK_EX waits for the holder and gets the
 *       lock when it is released; a downgrade to LOCK_SH lets every waiting
 *       shared request in at once.
 *    6. conversion: an upgrade against another shared holder fails with
 *       LOCK_NB and loses the shared lock; a downgrade lets others share.
 *    7. signals: a blocked flock() returns EINTR for a handler without
 *       SA_RESTART and is restarted (and then succeeds) with SA_RESTART.
 *    8. independence from fcntl() record locks, in both directions.
 *    9. release when the description goes away elsewhere: close-on-exec, a
 *       descriptor passed with SCM_RIGHTS (the lock follows it).
 *   10. directories, a hard link to the same file, /dev/null.
 *   11. 400 files locked at once (no small table, no ENOLCK).
 *   12. the open/lock/unlink/re-check pattern of lock-file users (lvm): a
 *       waiter that gets the lock on a file unlinked meanwhile notices and
 *       takes the new one.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_pass, g_fail;
static char g_dir[512];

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

/* flock() as an errno: 0 on success. */
static int fl(int fd, int op)
{
	return flock(fd, op) == 0 ? 0 : errno;
}

static void path_of(char *buf, size_t n, const char *name)
{
	snprintf(buf, n, "%s/%s", g_dir, name);
}

static int open_file(const char *name)
{
	char p[600];

	path_of(p, sizeof(p), name);
	return open(p, O_RDWR | O_CREAT, 0644);
}

static void msleep(int ms)
{
	usleep((unsigned)ms * 1000u);
}

/* Is there a byte to read on `fd' within `ms'? */
static int readable(int fd, int ms)
{
	struct pollfd p = { fd, POLLIN, 0 };

	return poll(&p, 1, ms) == 1;
}

static int child_status(pid_t pid)
{
	int st = 0;

	if (waitpid(pid, &st, 0) != pid)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* ---- 1 ------------------------------------------------------------------- */

static void t_args(void)
{
	int fd = open_file("args");
	int closed;

	CHECK(fd >= 0, "open work file");
	CHECK(fl(fd, 0) == EINVAL, "flock(fd, 0) -> EINVAL");
	CHECK(fl(fd, LOCK_NB) == EINVAL, "flock(fd, LOCK_NB) -> EINVAL");
	CHECK(fl(fd, LOCK_SH | LOCK_EX) == EINVAL,
	      "flock(fd, LOCK_SH|LOCK_EX) -> EINVAL");
	CHECK(fl(fd, LOCK_EX | LOCK_UN) == EINVAL,
	      "flock(fd, LOCK_EX|LOCK_UN) -> EINVAL");
	CHECK(fl(-1, LOCK_SH) == EBADF, "flock(-1) -> EBADF");
	CHECK(fl(-1, 0) == EINVAL, "flock(-1, 0) -> EINVAL (op checked first)");
	closed = dup(fd);
	close(closed);
	CHECK(fl(closed, LOCK_EX) == EBADF, "flock(closed fd) -> EBADF");
	CHECK(fl(fd, 32 | 64) == 0, "LOCK_MAND|LOCK_READ accepted, ignored");
	CHECK(fl(fd, LOCK_UN) == 0, "LOCK_UN with nothing held");
	CHECK(fl(fd, LOCK_SH | LOCK_NB) == 0, "LOCK_SH|LOCK_NB");
	CHECK(fl(fd, LOCK_UN | LOCK_NB) == 0, "LOCK_UN|LOCK_NB");
	close(fd);
}

/* ---- 2 ------------------------------------------------------------------- */

static void t_two_opens(void)
{
	int a = open_file("two"), b = open_file("two");

	CHECK(fl(a, LOCK_SH) == 0 && fl(b, LOCK_SH | LOCK_NB) == 0,
	      "two descriptions share LOCK_SH");
	CHECK(fl(b, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
	      "LOCK_EX|LOCK_NB against a shared lock -> EWOULDBLOCK");
	CHECK(fl(a, LOCK_UN) == 0 && fl(b, LOCK_EX | LOCK_NB) == 0,
	      "LOCK_EX once the other shared lock is gone");
	CHECK(fl(a, LOCK_SH | LOCK_NB) == EWOULDBLOCK,
	      "LOCK_SH|LOCK_NB against an exclusive lock -> EWOULDBLOCK");
	CHECK(fl(a, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
	      "LOCK_EX|LOCK_NB against an exclusive lock -> EWOULDBLOCK");
	CHECK(fl(b, LOCK_EX) == 0 && fl(b, LOCK_EX | LOCK_NB) == 0,
	      "the mode already held, again: success");
	CHECK(fl(b, LOCK_UN) == 0 && fl(a, LOCK_EX | LOCK_NB) == 0,
	      "LOCK_UN releases");
	close(a);
	close(b);
}

/* ---- 3 ------------------------------------------------------------------- */

static void t_dup(void)
{
	int a = open_file("dup"), probe = open_file("dup");
	int d = dup(a);

	CHECK(fl(a, LOCK_EX) == 0, "LOCK_EX");
	CHECK(fl(d, LOCK_EX | LOCK_NB) == 0,
	      "the dup locks again without waiting (same description)");
	close(a);
	CHECK(fl(probe, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
	      "closing one of two descriptors keeps the lock");
	close(d);
	CHECK(fl(probe, LOCK_EX | LOCK_NB) == 0,
	      "closing the last descriptor releases it");
	fl(probe, LOCK_UN);

	a = open_file("dup");
	CHECK(fl(a, LOCK_EX) == 0, "LOCK_EX again");
	CHECK(dup2(probe, a) == a, "dup2 over the holder's descriptor");
	CHECK(fl(probe, LOCK_EX | LOCK_NB) == 0,
	      "dup2 over the last descriptor released the lock");
	close(a);
	close(probe);
}

/* ---- 4 ------------------------------------------------------------------- */

static void t_fork(void)
{
	int a = open_file("fork"), probe = open_file("fork");
	pid_t pid;

	CHECK(fl(a, LOCK_EX) == 0, "parent LOCK_EX");
	pid = fork();
	if (pid == 0) {
		int other = open_file("fork");

		if (fl(a, LOCK_EX | LOCK_NB) != 0)
			_exit(1); /* inherited description: no conflict */
		if (fl(other, LOCK_EX | LOCK_NB) != EWOULDBLOCK)
			_exit(2); /* a new open in the child conflicts */
		_exit(0); /* exiting closes the child's copy only */
	}
	CHECK(child_status(pid) == 0,
	      "child: inherited descriptor holds the lock, a new open does not");
	CHECK(fl(probe, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
	      "child exit did not release the parent's lock");

	pid = fork();
	if (pid == 0)
		_exit(fl(a, LOCK_UN) == 0 ? 0 : 1);
	CHECK(child_status(pid) == 0, "child LOCK_UN on the inherited fd");
	CHECK(fl(probe, LOCK_EX | LOCK_NB) == 0,
	      "the child's LOCK_UN released the shared description's lock");
	close(a);
	close(probe);
}

/* ---- 5 ------------------------------------------------------------------- */

/* A child that takes `op' on its own open of `name' (blocking) and then
 * writes one byte to `wfd'; exits 0 on success. */
static pid_t locker(const char *name, int op, int wfd, int rfd_close)
{
	pid_t pid = fork();

	if (pid == 0) {
		int fd = open_file(name);
		char c = 'x';

		if (rfd_close >= 0)
			close(rfd_close);
		if (fd < 0 || flock(fd, op) != 0)
			_exit(1);
		if (write(wfd, &c, 1) != 1)
			_exit(2);
		msleep(300); /* hold it a moment */
		_exit(0);
	}
	return pid;
}

static void t_contend(void)
{
	int a = open_file("contend");
	int p[2];
	pid_t pid, kids[3];
	char c;
	int n = 0;

	CHECK(pipe(p) == 0, "pipe");
	CHECK(fl(a, LOCK_EX) == 0, "parent LOCK_EX");
	pid = locker("contend", LOCK_EX, p[1], p[0]);
	CHECK(!readable(p[0], 400), "the child's blocking LOCK_EX waits");
	CHECK(fl(a, LOCK_UN) == 0, "parent LOCK_UN");
	CHECK(readable(p[0], 5000) && read(p[0], &c, 1) == 1,
	      "the child gets the lock once it is released");
	CHECK(child_status(pid) == 0, "child done");

	CHECK(fl(a, LOCK_EX) == 0, "parent LOCK_EX again");
	for (int i = 0; i < 3; i++)
		kids[i] = locker("contend", LOCK_SH, p[1], p[0]);
	CHECK(!readable(p[0], 400), "three blocking LOCK_SH wait");
	CHECK(fl(a, LOCK_SH) == 0, "parent downgrades to LOCK_SH");
	for (int i = 0; i < 3; i++)
		if (readable(p[0], 5000) && read(p[0], &c, 1) == 1)
			n++;
	CHECK(n == 3, "all three shared waiters got the lock (%d)", n);
	for (int i = 0; i < 3; i++)
		child_status(kids[i]);
	close(p[0]);
	close(p[1]);
	close(a);
}

/* ---- 6 ------------------------------------------------------------------- */

static void t_convert(void)
{
	int a = open_file("conv"), b = open_file("conv");

	CHECK(fl(a, LOCK_SH) == 0 && fl(b, LOCK_SH) == 0, "two LOCK_SH");
	CHECK(fl(a, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
	      "upgrade against another shared holder -> EWOULDBLOCK");
	CHECK(fl(b, LOCK_EX | LOCK_NB) == 0,
	      "the failed upgrade dropped the shared lock (other upgrades)");
	CHECK(fl(b, LOCK_SH) == 0 && fl(a, LOCK_SH | LOCK_NB) == 0,
	      "downgrade lets another shared holder in");
	close(a);
	close(b);
}

/* ---- 7 ------------------------------------------------------------------- */

static volatile sig_atomic_t g_alarms;

static void on_alarm(int sig)
{
	(void)sig;
	g_alarms++;
}

static void t_signals(void)
{
	int a = open_file("sig");
	int p[2];
	pid_t pid;

	CHECK(fl(a, LOCK_EX) == 0, "parent LOCK_EX");
	pid = fork();
	if (pid == 0) {
		struct sigaction sa;
		int fd = open_file("sig");
		int r;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_alarm;
		sigaction(SIGALRM, &sa, NULL); /* no SA_RESTART */
		alarm(1);
		r = flock(fd, LOCK_EX);
		_exit(r == -1 && errno == EINTR && g_alarms == 1 ? 0 : 1);
	}
	CHECK(child_status(pid) == 0,
	      "blocked flock() -> EINTR for a handler without SA_RESTART");

	CHECK(pipe(p) == 0, "pipe");
	pid = fork();
	if (pid == 0) {
		struct sigaction sa;
		int fd = open_file("sig");
		char c = 'r';
		int r;

		close(p[0]);
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_alarm;
		sa.sa_flags = SA_RESTART;
		sigaction(SIGALRM, &sa, NULL);
		alarm(1);
		r = flock(fd, LOCK_EX);
		if (write(p[1], &c, 1) != 1)
			_exit(3);
		_exit(r == 0 && g_alarms == 1 ? 0 : 1);
	}
	close(p[1]);
	CHECK(!readable(p[0], 2000),
	      "with SA_RESTART the wait goes on after the handler");
	fl(a, LOCK_UN);
	CHECK(readable(p[0], 5000), "the restarted flock() returns");
	CHECK(child_status(pid) == 0,
	      "the restarted flock() succeeded after the handler ran");
	close(p[0]);
	close(a);
}

/* ---- 8 ------------------------------------------------------------------- */

static int rec_lock(int fd, int type)
{
	struct flock l;

	memset(&l, 0, sizeof(l));
	l.l_type = (short)type;
	l.l_whence = SEEK_SET;
	return fcntl(fd, F_SETLK, &l) == 0 ? 0 : errno;
}

static void t_fcntl(void)
{
	int a = open_file("fcntl");
	pid_t pid;

	CHECK(fl(a, LOCK_EX) == 0, "parent flock LOCK_EX");
	pid = fork();
	if (pid == 0) {
		int fd = open_file("fcntl");

		if (rec_lock(fd, F_WRLCK) != 0)
			_exit(1); /* record lock: not blocked by flock */
		if (fl(fd, LOCK_EX | LOCK_NB) != EWOULDBLOCK)
			_exit(2); /* the flock lock is still there */
		_exit(0);
	}
	CHECK(child_status(pid) == 0,
	      "fcntl write lock granted over a flock lock (other process)");
	fl(a, LOCK_UN);

	CHECK(rec_lock(a, F_WRLCK) == 0, "parent fcntl F_WRLCK");
	pid = fork();
	if (pid == 0) {
		int fd = open_file("fcntl");
		int r = rec_lock(fd, F_WRLCK);

		if (r != EAGAIN && r != EACCES)
			_exit(1); /* the record lock conflicts as such */
		if (fl(fd, LOCK_EX | LOCK_NB) != 0)
			_exit(2); /* but not with flock */
		_exit(0);
	}
	CHECK(child_status(pid) == 0,
	      "flock LOCK_EX granted over an fcntl write lock (other process)");
	rec_lock(a, F_UNLCK);
	close(a);
}

/* ---- 9 ------------------------------------------------------------------- */

static void t_exec_and_scm(void)
{
	int probe = open_file("exec");
	int p[2], sv[2];
	pid_t pid;
	char c;
	int ok;

	/* Close-on-exec: the lock goes with the descriptor at exec time. */
	CHECK(pipe(p) == 0, "pipe");
	pid = fork();
	if (pid == 0) {
		char path[600];
		int fd;

		close(p[0]);
		path_of(path, sizeof(path), "exec");
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0 || flock(fd, LOCK_EX) != 0)
			_exit(1);
		fcntl(p[1], F_SETFD, FD_CLOEXEC);
		c = 'L';
		if (write(p[1], &c, 1) != 1)
			_exit(2);
		execlp("sleep", "sleep", "3", (char *)NULL);
		_exit(3);
	}
	close(p[1]);
	ok = readable(p[0], 5000) && read(p[0], &c, 1) == 1;
	CHECK(ok, "child locked an O_CLOEXEC descriptor");
	ok = 0;
	/* EOF on the pipe: the exec closed its close-on-exec descriptors. */
	if (readable(p[0], 5000) && read(p[0], &c, 1) == 0)
		for (int i = 0; i < 100 && !ok; i++) {
			ok = fl(probe, LOCK_EX | LOCK_NB) == 0;
			if (!ok)
				msleep(10);
		}
	CHECK(ok, "exec released the lock of the close-on-exec descriptor");
	CHECK(waitpid(pid, NULL, WNOHANG) == 0,
	      "the child is running the exec'd program (sleep)");
	fl(probe, LOCK_UN);
	close(p[0]);
	kill(pid, SIGKILL);
	child_status(pid);

	/* SCM_RIGHTS: the description travels, and so does its lock. */
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	pid = fork();
	if (pid == 0) {
		struct msghdr m;
		struct iovec iov;
		char buf[1];
		union {
			struct cmsghdr h;
			char b[CMSG_SPACE(sizeof(int))];
		} u;
		int fd = -1;

		close(sv[0]);
		memset(&m, 0, sizeof(m));
		iov.iov_base = buf;
		iov.iov_len = 1;
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = u.b;
		m.msg_controllen = sizeof(u.b);
		if (recvmsg(sv[1], &m, 0) != 1)
			_exit(1);
		if (CMSG_FIRSTHDR(&m) &&
		    CMSG_FIRSTHDR(&m)->cmsg_type == SCM_RIGHTS)
			memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(int));
		if (fd < 0)
			_exit(2);
		if (fl(fd, LOCK_EX | LOCK_NB) != 0)
			_exit(3); /* the passed description holds it */
		buf[0] = 'k';
		if (write(sv[1], buf, 1) != 1)
			_exit(4);
		if (read(sv[1], buf, 1) != 1) /* parent has checked */
			_exit(5);
		close(fd);
		buf[0] = 'c';
		if (write(sv[1], buf, 1) != 1)
			_exit(6);
		_exit(0);
	}
	close(sv[1]);
	{
		int a = open_file("exec");
		struct msghdr m;
		struct iovec iov;
		char buf[1] = { 'f' };
		union {
			struct cmsghdr h;
			char b[CMSG_SPACE(sizeof(int))];
		} u;
		struct cmsghdr *h;

		CHECK(fl(a, LOCK_EX) == 0, "parent LOCK_EX");
		memset(&m, 0, sizeof(m));
		memset(&u, 0, sizeof(u));
		iov.iov_base = buf;
		iov.iov_len = 1;
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = u.b;
		m.msg_controllen = sizeof(u.b);
		h = CMSG_FIRSTHDR(&m);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &a, sizeof(int));
		CHECK(sendmsg(sv[0], &m, 0) == 1, "send the descriptor");
		close(a);
		ok = readable(sv[0], 5000) && read(sv[0], buf, 1) == 1;
		CHECK(ok, "the receiver locks through the passed descriptor");
		CHECK(fl(probe, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
		      "the parent's close did not release (receiver holds it)");
		buf[0] = 'g';
		CHECK(write(sv[0], buf, 1) == 1, "tell the receiver");
		ok = readable(sv[0], 5000) && read(sv[0], buf, 1) == 1;
		CHECK(ok && fl(probe, LOCK_EX | LOCK_NB) == 0,
		      "the receiver's close released it");
		CHECK(child_status(pid) == 0, "receiver done");
	}
	close(sv[0]);
	close(probe);
}

/* ---- 10 ------------------------------------------------------------------ */

static void t_kinds(void)
{
	char p1[600], p2[600];
	int d1, d2, f1, f2, n1, n2;

	path_of(p1, sizeof(p1), "subdir");
	mkdir(p1, 0755);
	d1 = open(p1, O_RDONLY | O_DIRECTORY);
	d2 = open(p1, O_RDONLY | O_DIRECTORY);
	CHECK(d1 >= 0 && d2 >= 0 && fl(d1, LOCK_EX) == 0 &&
		      fl(d2, LOCK_SH | LOCK_NB) == EWOULDBLOCK,
	      "directories lock like files");
	close(d1);
	close(d2);
	rmdir(p1);

	f1 = open_file("linked");
	path_of(p1, sizeof(p1), "linked");
	path_of(p2, sizeof(p2), "linked2");
	if (link(p1, p2) == 0) {
		f2 = open(p2, O_RDWR);
		CHECK(f2 >= 0 && fl(f1, LOCK_EX) == 0 &&
			      fl(f2, LOCK_EX | LOCK_NB) == EWOULDBLOCK,
		      "a hard link names the same locked file");
		close(f2);
		unlink(p2);
	} else {
		printf("INFO no hard links here (%s), skipped\n",
		       strerror(errno));
	}
	close(f1);

	n1 = open("/dev/null", O_RDWR);
	n2 = open("/dev/null", O_RDWR);
	CHECK(n1 >= 0 && n2 >= 0 && fl(n1, LOCK_EX) == 0 &&
		      fl(n2, LOCK_EX | LOCK_NB) == EWOULDBLOCK &&
		      fl(n1, LOCK_UN) == 0 && fl(n2, LOCK_EX | LOCK_NB) == 0,
	      "device node: two opens of /dev/null conflict");
	close(n1);
	close(n2);
}

/* ---- 11 ------------------------------------------------------------------ */

static void t_many(void)
{
	enum { N = 400 };
	static int fds[N];
	char name[32];
	int bad = 0, enolck = 0, opened = 0;

	for (int i = 0; i < N; i++) {
		snprintf(name, sizeof(name), "many.%d", i);
		fds[i] = open_file(name);
		if (fds[i] < 0)
			continue;
		opened++;
		if (flock(fds[i], (i & 1 ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
			bad++;
			if (errno == ENOLCK)
				enolck++;
		}
	}
	CHECK(opened == N && bad == 0,
	      "%d files locked at once (%d failed, %d ENOLCK)", opened, bad,
	      enolck);
	for (int i = 0; i < N; i++) {
		if (fds[i] >= 0)
			close(fds[i]);
		snprintf(name, sizeof(name), "many.%d", i);
		{
			char p[600];

			path_of(p, sizeof(p), name);
			unlink(p);
		}
	}
}

/* ---- 12 ------------------------------------------------------------------ */

static void t_lockfile_pattern(void)
{
	char path[600];
	int a, p[2];
	pid_t pid;
	char c;

	path_of(path, sizeof(path), "P_vg");
	a = open(path, O_CREAT | O_APPEND | O_RDWR, 0777);
	CHECK(a >= 0 && fl(a, LOCK_EX) == 0, "holder takes the lock file");
	CHECK(pipe(p) == 0, "pipe");
	pid = fork();
	if (pid == 0) {
		struct stat s1, s2;
		int fd = -1, rounds = 0;

		/* The inherited copy of the holder's description holds its
		 * lock too: a separate user has no such copy. */
		close(a);
		close(p[0]);
		for (;;) {
			if (fd >= 0)
				close(fd);
			fd = open(path, O_CREAT | O_APPEND | O_RDWR, 0777);
			if (fd < 0 || flock(fd, LOCK_EX) != 0)
				_exit(1);
			rounds++;
			if (!stat(path, &s1) && !fstat(fd, &s2) &&
			    s1.st_ino == s2.st_ino && s1.st_dev == s2.st_dev)
				break;
			if (rounds > 5)
				_exit(2);
		}
		c = (char)('0' + rounds);
		if (write(p[1], &c, 1) != 1)
			_exit(3);
		_exit(0);
	}
	close(p[1]);
	CHECK(!readable(p[0], 400), "the second user waits");
	/* The holder is done: unlink, then close (which releases). */
	unlink(path);
	close(a);
	CHECK(readable(p[0], 5000) && read(p[0], &c, 1) == 1 && c == '2',
	      "the waiter noticed the unlinked file and locked the new one");
	CHECK(child_status(pid) == 0, "waiter done");
	close(p[0]);
	unlink(path);
}

static void watchdog(int sig)
{
	static const char msg[] = "FAIL flocktest hung (180 s), giving up\n";

	(void)sig;
	if (write(1, msg, sizeof(msg) - 1) < 0)
		_exit(2);
	_exit(2);
}

int main(int argc, char **argv)
{
	const char *base = argc > 1 ? argv[1] : "/tmp";
	char p[600];
	static const char *names[] = { "args", "two", "dup", "fork",
				       "contend", "conv", "sig", "fcntl",
				       "exec", "linked" };

	snprintf(g_dir, sizeof(g_dir), "%s/flocktest.%d", base, (int)getpid());
	if (mkdir(g_dir, 0755) != 0) {
		printf("FAIL cannot make %s: %s\n", g_dir, strerror(errno));
		return 1;
	}
	/* A hang is a failure too, not a test that never ends. */
	signal(SIGALRM, watchdog);
	alarm(180);
	t_args();
	t_two_opens();
	t_dup();
	t_fork();
	t_contend();
	t_convert();
	t_signals();
	t_fcntl();
	t_exec_and_scm();
	t_kinds();
	t_many();
	t_lockfile_pattern();

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		path_of(p, sizeof(p), names[i]);
		unlink(p);
	}
	CHECK(rmdir(g_dir) == 0, "work directory removed (%s)", g_dir);
	printf("flocktest: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
