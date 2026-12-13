// devd: activating LVM's volume groups.
//
// When a block device that holds an LVM physical volume appears, devd runs
//   lvm pvscan --cache --listvg --checkcomplete --vgonline
//       --autoactivation event --udevoutput --journal=output /dev/<name>
// which records the physical volume as online and prints
// "LVM_VG_NAME_COMPLETE='<vg>'" once every physical volume of its volume
// group is; for that group devd then runs
//   lvm vgchange -aay --autoactivation event <vg>
// which activates the logical volumes meant to come up by themselves.  When
// devd starts, one
//   lvm pvscan --cache --activate ay
// looks at every device present (and forgets the online records of a
// previous boot, which /run keeps on LikeOS) instead of a pvscan for each.
// Nothing is ever deactivated: a logical volume whose drive went stays
// until someone removes it, and its I/O fails.
//
// One command at a time, in the order they were asked for (the LikeOS C
// library has no file locks for lvm's own serialisation); each in a child
// process of its own session, with stdin from /dev/null and its output on
// a pipe devd reads in its poll loop -- never waiting for it.  A command
// that runs longer than the time limit gets SIGTERM, then SIGKILL.  The
// exit status and the last line of output are logged.  When devd stops,
// the running command's process group is killed and reaped.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "devd.h"

#define LVM_PV_TYPE "LVM2_member"
#define LVM_VG_MAX DEVD_DM_NAME_MAX
#define LVM_ARG_MAX (5 + DEVD_NAME_MAX) /* "/dev/" + a device name */
#define LVM_LINE_MAX 512
#define LVM_EXIT_EXEC 127

enum lvm_kind { LVM_ALL = 0, LVM_PVSCAN, LVM_VGCHANGE };

struct lvm_cmd {
	int kind;
	char arg[LVM_VG_MAX]; /* /dev/<name>, or the volume group */
};

static char g_lvm_path[DEVD_PATH_MAX];
static int g_timeout_ms = DEVD_LVM_TIMEOUT_MS;
static int g_grace_ms = DEVD_LVM_GRACE_MS;

static struct lvm_cmd g_queue[DEVD_LVM_QUEUE];
static int g_qhead, g_qlen;

static struct {
	int on;
	struct lvm_cmd cmd;
	pid_t pid;
	int fd;                  /* its output; -1 at the end of it */
	int exited, status;
	uint64_t started, kill_at;
	int termed;              /* SIGTERM sent (it ran too long) */
	int killed;              /* SIGKILL sent: only its end is awaited */
	char line[LVM_LINE_MAX];
	size_t len;
	int skip;                /* the rest of an over-long line */
	char last[LVM_LINE_MAX]; /* the last line, for the log */
} g_run = { .fd = -1 };

/* ---- the pure parts -------------------------------------------------------- */

int lvm_should_scan(const struct dev *old, const struct dev *cur)
{
	if (strcmp(cur->pr.fstype, LVM_PV_TYPE) != 0)
		return 0;
	/* a physical volume inside a logical volume is left alone */
	if (cur->dm && cur->dm_lvm)
		return 0;
	if (!old)
		return 1;
	/* a mapped device becomes one when its table goes live */
	if (cur->dm)
		return strcmp(old->pr.fstype, LVM_PV_TYPE) != 0;
	/* another medium under the same name (a card in a reader) */
	return old->diskseq != cur->diskseq;
}

int lvm_vgname_ok(const char *s)
{
	size_t n = strlen(s);

	/* LVM's rule: letters, digits and + _ . -, not starting with '-',
	 * not "." or "..", at most 127 bytes */
	if (n == 0 || n >= LVM_VG_MAX || s[0] == '-' || !strcmp(s, ".") ||
	    !strcmp(s, ".."))
		return 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '+' || c == '_' ||
		      c == '.' || c == '-'))
			return 0;
	}
	return 1;
}

int lvm_parse_complete(const char *line, char *vg, size_t cap)
{
	static const char key[] = "LVM_VG_NAME_COMPLETE='";
	const char *s, *e;
	size_t n;

	if (strncmp(line, key, sizeof(key) - 1) != 0)
		return 0;
	s = line + sizeof(key) - 1;
	e = strchr(s, '\'');
	if (!e || e[1] != '\0')
		return 0;
	n = (size_t)(e - s);
	if (n == 0 || n >= cap || n >= LVM_VG_MAX)
		return 0;
	memcpy(vg, s, n);
	vg[n] = '\0';
	return lvm_vgname_ok(vg);
}

/* ---- the queue ---------------------------------------------------------------- */

static const char *kind_name(int kind)
{
	return kind == LVM_ALL ? "pvscan --cache --activate ay" :
	       kind == LVM_PVSCAN ? "pvscan" : "vgchange";
}

static int queued_all(void)
{
	for (int i = 0; i < g_qlen; i++)
		if (g_queue[(g_qhead + i) % DEVD_LVM_QUEUE].kind == LVM_ALL)
			return 1;
	return 0;
}

static void enqueue(int kind, const char *arg)
{
	struct lvm_cmd *c;

	if (!g_lvm_path[0])
		return;
	for (int i = 0; i < g_qlen; i++) {
		c = &g_queue[(g_qhead + i) % DEVD_LVM_QUEUE];
		if (c->kind == kind && strcmp(c->arg, arg) == 0)
			return;
	}
	if (g_qlen >= DEVD_LVM_QUEUE) {
		log_warn("lvm: too many commands waiting; %s %s left out",
			 kind_name(kind), arg);
		return;
	}
	c = &g_queue[(g_qhead + g_qlen) % DEVD_LVM_QUEUE];
	c->kind = kind;
	strlcpy_d(c->arg, arg, sizeof(c->arg));
	g_qlen++;
}

void lvm_init(const char *path, int timeout_ms, int grace_ms)
{
	g_lvm_path[0] = '\0';
	g_qhead = g_qlen = 0;
	g_timeout_ms = timeout_ms;
	g_grace_ms = grace_ms;
	if (!path || !*path)
		return;
	if (access(path, X_OK) < 0) {
		log_info("no %s: logical volumes are not activated", path);
		return;
	}
	strlcpy_d(g_lvm_path, path, sizeof(g_lvm_path));
}

void lvm_queue_all(void)
{
	enqueue(LVM_ALL, "");
}

void lvm_device_seen(const struct dev *old, const struct dev *cur)
{
	char arg[LVM_ARG_MAX];

	if (!g_lvm_path[0] || !lvm_should_scan(old, cur))
		return;
	/* the look at everything that has not started yet sees it too */
	if (queued_all())
		return;
	snprintf(arg, sizeof(arg), "/dev/%s", cur->name);
	enqueue(LVM_PVSCAN, arg);
}

int lvm_busy(void)
{
	return g_run.on || g_qlen > 0;
}

/* ---- running a command ------------------------------------------------------- */

static __attribute__((noreturn)) void child_exec(char **argv, int out)
{
	static char *const envp[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
				      "LANG=C", "LVM_SUPPRESS_FD_WARNINGS=1",
				      NULL };
	int maxfd, null;

	for (int s = 1; s < 32; s++)
		signal(s, SIG_DFL);
	setsid();
	null = open("/dev/null", O_RDONLY);
	if (null < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 ||
	    dup2(out, 2) < 0)
		_exit(LVM_EXIT_EXEC);
	maxfd = getdtablesize();
	if (maxfd <= 0 || maxfd > 65536)
		maxfd = 4096;
	for (int i = 3; i < maxfd; i++)
		close(i);
	execve(argv[0], argv, envp);
	_exit(LVM_EXIT_EXEC);
}

static void start_next(uint64_t now)
{
	struct lvm_cmd *c;
	char *argv[16];
	int argc = 0, p[2];
	pid_t pid;

	if (g_run.on || g_qlen == 0)
		return;
	c = &g_queue[g_qhead];
	g_qhead = (g_qhead + 1) % DEVD_LVM_QUEUE;
	g_qlen--;
	memset(&g_run, 0, sizeof(g_run));
	g_run.fd = -1;
	g_run.cmd = *c;

	argv[argc++] = g_lvm_path;
	if (c->kind == LVM_ALL) {
		argv[argc++] = "pvscan";
		argv[argc++] = "--cache";
		argv[argc++] = "--activate";
		argv[argc++] = "ay";
	} else if (c->kind == LVM_PVSCAN) {
		argv[argc++] = "pvscan";
		argv[argc++] = "--cache";
		argv[argc++] = "--listvg";
		argv[argc++] = "--checkcomplete";
		argv[argc++] = "--vgonline";
		argv[argc++] = "--autoactivation";
		argv[argc++] = "event";
		argv[argc++] = "--udevoutput";
		argv[argc++] = "--journal=output";
		argv[argc++] = g_run.cmd.arg;
	} else {
		argv[argc++] = "vgchange";
		argv[argc++] = "-aay";
		argv[argc++] = "--autoactivation";
		argv[argc++] = "event";
		argv[argc++] = g_run.cmd.arg;
	}
	argv[argc] = NULL;

	if (pipe2(p, O_CLOEXEC) < 0) {
		log_warn("lvm: %s %s: pipe: %s", kind_name(c->kind),
			 g_run.cmd.arg, strerror(errno));
		return;
	}
	pid = fork();
	if (pid < 0) {
		log_warn("lvm: %s %s: fork: %s", kind_name(c->kind),
			 g_run.cmd.arg, strerror(errno));
		close(p[0]);
		close(p[1]);
		return;
	}
	if (pid == 0)
		child_exec(argv, p[1]);
	close(p[1]);
	fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
	g_run.on = 1;
	g_run.pid = pid;
	g_run.fd = p[0];
	g_run.started = now;
	log_info("lvm: %s %s started", kind_name(g_run.cmd.kind),
		 g_run.cmd.arg);
}

static void got_line(const char *line)
{
	char vg[LVM_VG_MAX];

	if (!line[0])
		return;
	strlcpy_d(g_run.last, line, sizeof(g_run.last));
	log_debug("lvm: %s", line);
	if (g_run.cmd.kind == LVM_PVSCAN &&
	    lvm_parse_complete(line, vg, sizeof(vg))) {
		log_info("lvm: volume group %s is complete", vg);
		enqueue(LVM_VGCHANGE, vg);
	}
}

/* What the command wrote; the pipe closed at its end. */
static void read_output(void)
{
	char buf[1024];

	while (g_run.fd >= 0) {
		ssize_t n = read(g_run.fd, buf, sizeof(buf));

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n <= 0) {
			close(g_run.fd);
			g_run.fd = -1;
			if (g_run.len && !g_run.skip) {
				g_run.line[g_run.len] = '\0';
				got_line(g_run.line);
			}
			g_run.len = 0;
			return;
		}
		for (ssize_t i = 0; i < n; i++) {
			char ch = buf[i];

			if (ch == '\n') {
				g_run.line[g_run.len] = '\0';
				if (!g_run.skip)
					got_line(g_run.line);
				g_run.len = 0;
				g_run.skip = 0;
			} else if (g_run.skip) {
				continue;
			} else if (g_run.len + 1 >= sizeof(g_run.line)) {
				g_run.skip = 1;
			} else {
				/* control bytes would garble the log */
				g_run.line[g_run.len++] =
					(unsigned char)ch < 0x20 || ch == 0x7f ?
						'?' :
						ch;
			}
		}
	}
}

static void finish(void)
{
	int st = g_run.status;

	/* what is still in the pipe; a process the command left behind
	 * may keep it open, so only what is there now */
	read_output();
	if (g_run.fd >= 0)
		close(g_run.fd);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
		log_info("lvm: %s %s done", kind_name(g_run.cmd.kind),
			 g_run.cmd.arg);
	else if (WIFEXITED(st))
		log_warn("lvm: %s %s failed (exit %d)%s%s",
			 kind_name(g_run.cmd.kind), g_run.cmd.arg,
			 WEXITSTATUS(st), g_run.last[0] ? ": " : "",
			 g_run.last);
	else
		log_warn("lvm: %s %s ended by signal %d%s",
			 kind_name(g_run.cmd.kind), g_run.cmd.arg,
			 WIFSIGNALED(st) ? WTERMSIG(st) : 0,
			 g_run.termed ? " (it ran too long)" : "");
	memset(&g_run, 0, sizeof(g_run));
	g_run.fd = -1;
}

int lvm_pollfds(struct pollfd *pfd, int max)
{
	if (!g_run.on || g_run.fd < 0 || max < 1)
		return 0;
	pfd[0].fd = g_run.fd;
	pfd[0].events = POLLIN;
	pfd[0].revents = 0;
	return 1;
}

void lvm_handle(struct pollfd *pfd, int n)
{
	if (n < 1 || !g_run.on || pfd[0].fd != g_run.fd || g_run.fd < 0)
		return;
	if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))
		read_output();
}

int lvm_child_exited(pid_t pid, int status)
{
	if (!g_run.on || pid != g_run.pid)
		return 0;
	g_run.status = status;
	g_run.exited = 1;
	finish();
	return 1;
}

int lvm_timeout(uint64_t now)
{
	uint64_t at;

	if (!g_run.on)
		return g_qlen > 0 ? 0 : -1;
	/* killed: SIGCHLD wakes the loop when it is gone (one stuck in the
	 * kernel keeps the next commands waiting, never the loop busy) */
	if (g_run.killed)
		return -1;
	at = g_run.termed ? g_run.kill_at :
			    g_run.started + (uint64_t)g_timeout_ms;
	if (at <= now)
		return 0;
	return at - now > 60000 ? 60000 : (int)(at - now);
}

void lvm_stop(void)
{
	g_qhead = g_qlen = 0;
	if (!g_run.on)
		return;
	if (!g_run.exited) {
		uint64_t end = now_ms() + (uint64_t)g_grace_ms;
		int st = 0;
		pid_t r;

		kill(-g_run.pid, SIGKILL);
		kill(g_run.pid, SIGKILL);
		/* gone in an instant, unless stuck in the kernel: then it is
		 * left to init (devd ends) */
		while ((r = waitpid(g_run.pid, &st, WNOHANG)) == 0 &&
		       now_ms() < end)
			poll(NULL, 0, 10);
		if (r == g_run.pid)
			log_info("lvm: %s %s stopped", kind_name(g_run.cmd.kind),
				 g_run.cmd.arg);
		else
			log_warn("lvm: %s %s did not end",
				 kind_name(g_run.cmd.kind), g_run.cmd.arg);
	}
	if (g_run.fd >= 0)
		close(g_run.fd);
	memset(&g_run, 0, sizeof(g_run));
	g_run.fd = -1;
}

void lvm_tick(uint64_t now)
{
	if (!g_run.on) {
		start_next(now);
		return;
	}
	if (!g_run.termed && now >= g_run.started + (uint64_t)g_timeout_ms) {
		log_warn("lvm: %s %s still runs after %d s; stopping it",
			 kind_name(g_run.cmd.kind), g_run.cmd.arg,
			 g_timeout_ms / 1000);
		g_run.termed = 1;
		g_run.kill_at = now + (uint64_t)g_grace_ms;
		kill(-g_run.pid, SIGTERM);
		kill(g_run.pid, SIGTERM);
	} else if (g_run.termed && !g_run.killed && now >= g_run.kill_at) {
		log_warn("lvm: %s %s did not stop; killing it",
			 kind_name(g_run.cmd.kind), g_run.cmd.arg);
		g_run.killed = 1;
		kill(-g_run.pid, SIGKILL);
		kill(g_run.pid, SIGKILL);
	}
}
