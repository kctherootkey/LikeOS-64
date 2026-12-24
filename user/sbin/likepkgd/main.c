/*
 * likepkgd - the package service of LikeOS
 *
 * Installs, updates and removes packages for programs that are not root:
 * the package installer, the application manager and the likepkg command of
 * ordinary users.  Everybody may look; changing something needs the
 * administrator's password.  proto.h of liblikepkg describes the protocol,
 * likepkgd.h how the work is divided.
 *
 * Started by init ("respawn /usr/sbin/likepkgd -f") as root.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "likepkgd.h"

int g_stopping;
static int g_wake[2];		/* written to by the signal handler */

static void on_signal(int sig)
{
	int e = errno;
	ssize_t n;

	(void)sig;
	n = write(g_wake[1], "", 1);
	(void)n;
	errno = e;
}

static int setup_signals(void)
{
	struct sigaction sa = { .sa_handler = on_signal };

	if (pipe(g_wake) || set_nonblock(g_wake[0]) || set_nonblock(g_wake[1]))
		return -1;
	fcntl(g_wake[0], F_SETFD, FD_CLOEXEC);
	fcntl(g_wake[1], F_SETFD, FD_CLOEXEC);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sa.sa_handler = SIG_IGN;
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGPIPE, &sa, NULL);
	return 0;
}

static void daemonize(void)
{
	pid_t pid = fork();
	int fd;

	if (pid < 0) {
		log_msg(LOG_ERR, "fork: %s", strerror(errno));
		exit(1);
	}
	if (pid)
		_exit(0);
	setsid();
	fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);
	}
}

/* Descriptors 0 to 2 are open, so that nothing else ever gets one. */
static void fill_stdio(void)
{
	int fd;

	do
		fd = open("/dev/null", O_RDWR);
	while (fd >= 0 && fd < 3);
	if (fd > 2)
		close(fd);
}

static int sooner(int a, int b)
{
	return a < 0 ? b : b < 0 ? a : a < b ? a : b;
}

static void serve(int lfd)
{
	static struct pollfd pfd[3 + LPD_MAX_CLIENTS + LPD_MAX_JOBS + 1];
	static struct client *cl[LPD_MAX_CLIENTS];
	static struct job *jb[LPD_MAX_JOBS + 1];

	while (!g_stopping || g_jobs) {
		int n = 0, ncl = 0, njb = 0, timeout, c0, j0;
		uint64_t now = now_ms();

		timeout = sooner(clients_timeout(now), jobs_timeout(now));
		timeout = sooner(timeout, watch_timeout(now));
		pfd[n++] = (struct pollfd){ g_wake[0], POLLIN, 0 };
		pfd[n++] = (struct pollfd){ g_stopping ? -1 : lfd, POLLIN, 0 };
		pfd[n++] = (struct pollfd){ watch_fd(), POLLIN, 0 };
		c0 = n;
		for (struct client *c = g_clients; c && ncl < LPD_MAX_CLIENTS;
		     c = c->next) {
			short ev = (short)((client_wants_input(c) ? POLLIN : 0) |
					   (c->outlen ? POLLOUT : 0));

			if (client_has_line(c))
				timeout = 0;
			cl[ncl++] = c;
			pfd[n++] = (struct pollfd){ c->fd, ev, 0 };
		}
		j0 = n;
		/* One that has to wait is left out altogether: its end would
		 * be reported again and again. */
		for (struct job *j = g_jobs; j && njb < LPD_MAX_JOBS + 1;
		     j = j->next) {
			jb[njb++] = j;
			pfd[n++] = (struct pollfd){
				job_wants_input(j) ? j->fd : -1, POLLIN, 0
			};
		}
		if (poll(pfd, (nfds_t)n, timeout) < 0) {
			if (errno != EINTR) {
				log_msg(LOG_ERR, "poll: %s", strerror(errno));
				sleep(1);
			}
			continue;
		}
		if (pfd[0].revents) {
			char b[16];

			while (read(g_wake[0], b, sizeof(b)) > 0)
				;
			if (!g_stopping) {
				g_stopping = 1;
				jobs_stop();
			}
		}
		if (pfd[2].revents)
			watch_read();
		for (int i = 0; i < njb; i++)
			if (pfd[j0 + i].revents)
				job_handle(jb[i]);
		for (int i = 0; i < ncl; i++) {
			struct client *c = cl[i];
			short got = pfd[c0 + i].revents;

			if (client_wants_input(c)) {
				if (got & (POLLIN | POLLHUP | POLLERR))
					client_read(c);
			} else if (got & (POLLHUP | POLLERR | POLLNVAL)) {
				c->dead = 1;	/* nobody reads this */
			}
			client_process(c);
		}
		now = now_ms();
		jobs_tick(now);
		watch_tick(now);
		for (struct client *c = g_clients; c; c = c->next) {
			if (!g_stopping)
				client_process(c);	/* events, too */
			client_flush(c);
		}
		clients_reap(now);
		jobs_reap();
		if (!g_stopping && (pfd[1].revents & POLLIN))
			clients_accept(lfd);
	}
}

int main(int argc, char **argv)
{
	int foreground = 0, lfd;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-f")) {
			foreground = 1;
		} else if (!strcmp(argv[i], "-v")) {
			g_log_level = LOG_DEBUG;
		} else {
			fputs("usage: likepkgd [-f] [-v]\n"
			      "  -f   stay in the foreground, log to stderr\n"
			      "  -v   log more\n", stderr);
			return 2;
		}
	}
#ifdef LIKEPKGD_TEST
	test_config();
#else
	if (geteuid()) {
		fputs("likepkgd: must be started as root\n", stderr);
		return 1;
	}
#endif
	fill_stdio();
	umask(022);
	if (chdir("/"))
		return 1;
	if (!foreground)
		daemonize();
	if (setup_signals()) {
		log_msg(LOG_ERR, "%s", strerror(errno));
		return 1;
	}
	lfd = clients_listen(g_conf.socket);
	if (lfd < 0)
		return 1;
	watch_open();
	/* What a power failure left, and copies of package files that lost
	 * their maker. */
	recover_soon(now_ms());
	jobs_tick(now_ms());
	log_msg(LOG_DEBUG, "running");
	serve(lfd);
	clients_close_all();
	jobs_reap();
	close(lfd);
	unlink(g_conf.socket);
	return 0;
}
