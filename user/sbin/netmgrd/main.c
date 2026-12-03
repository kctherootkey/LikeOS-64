/*
 * netmgrd - the LikeOS network manager.
 *
 * Started by init as root ("respawn /usr/sbin/netmgrd -f").  It manages
 * every Ethernet-type interface:
 *
 *   - Wi-Fi: a wpa_supplicant per interface (wifi.c), saved networks
 *     (/etc/likeos/wifi/networks), automatic connection to the best saved
 *     network in range, the radio switch and airplane mode (rfkill.c);
 *   - its own DHCP client (dhcp.c) for Wi-Fi, and for wired interfaces
 *     the kernel's boot-time client did not configure (iface.c);
 *   - routes with metrics (wired 100 before Wi-Fi 600), and DNS
 *     (/etc/resolv.conf and the kernel resolver) following the primary
 *     connection (policy.c);
 *   - clients on /var/run/netmgr/socket (clients.c, requests.c): the
 *     wifi command and the desktop, through libnetmgr.
 *
 * One thread, one epoll loop: rtnetlink, the supplicants' event sockets,
 * the DHCP packet sockets, /dev/rfkill, the client sockets and a signalfd
 * (SIGCHLD for the supplicants, SIGTERM/SIGINT/SIGHUP).  Timers are
 * deadlines kept by the modules; the loop sleeps until the earliest.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "netmgrd.h"
#include "policy.h"

int g_test_mode;
static int g_epfd = -1;
static int g_policy_due;
static int g_term;

int ev_add(struct watch *w, uint32_t events)
{
	struct epoll_event e;

	memset(&e, 0, sizeof(e));
	e.events = events;
	e.data.ptr = w;
	if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, w->fd, &e) < 0)
		return -errno;
	w->events = events;
	w->added = 1;
	return 0;
}

void ev_mod(struct watch *w, uint32_t events)
{
	struct epoll_event e;

	if (!w->added || w->events == events)
		return;
	memset(&e, 0, sizeof(e));
	e.events = events;
	e.data.ptr = w;
	if (epoll_ctl(g_epfd, EPOLL_CTL_MOD, w->fd, &e) == 0)
		w->events = events;
}

void ev_del(struct watch *w)
{
	if (!w->added)
		return;
	(void)epoll_ctl(g_epfd, EPOLL_CTL_DEL, w->fd, NULL);
	w->added = 0;
}

/* Objects that hold a watch are freed only after the current batch of
 * events: a later event of the same batch may still point at them (its
 * watch is then marked removed and skipped). */
static void **g_deferred;
static size_t g_ndeferred, g_capdeferred;

void defer_free(void *p)
{
	if (!p)
		return;
	if (g_ndeferred == g_capdeferred) {
		size_t nc = g_capdeferred ? g_capdeferred * 2 : 16;
		void **n = realloc(g_deferred, nc * sizeof(*n));

		if (!n)
			return; /* leaked rather than freed too early */
		g_deferred = n;
		g_capdeferred = nc;
	}
	g_deferred[g_ndeferred++] = p;
}

static void run_deferred(void)
{
	for (size_t k = 0; k < g_ndeferred; k++)
		free(g_deferred[k]);
	g_ndeferred = 0;
}

void schedule_policy(void)
{
	g_policy_due = 1;
}

static void on_signal(struct watch *w, uint32_t ev)
{
	(void)ev;
	for (;;) {
		struct signalfd_siginfo si;
		ssize_t n = read(w->fd, &si, sizeof(si));

		if (n != (ssize_t)sizeof(si))
			break;
		if (si.ssi_signo == SIGCHLD) {
			for (;;) {
				int st;
				pid_t p = waitpid(-1, &st, WNOHANG);

				if (p <= 0)
					break;
				wifi_child_exited(p, st);
			}
		} else if (si.ssi_signo == SIGHUP) {
			log_info("reloading the saved networks and the unmanaged list");
			wifi_load_known();
			(void)unmanaged_load(NETMGR_UNMANAGED);
			iface_unmanaged_reload();
		} else {
			g_term = 1;
		}
	}
}

static void usage(void)
{
	fprintf(stderr, "usage: netmgrd [-f] [-v]...\n"
			"  -f   stay in the foreground (as init starts it)\n"
			"  -v   log more (twice: debugging, also from the "
			"supplicant)\n");
	exit(2);
}

static void daemonize(void)
{
	pid_t pid = fork();
	int fd;

	if (pid < 0)
		exit(1);
	if (pid > 0)
		_exit(0);
	setsid();
	fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		close(fd);
	}
}

/* The resolv.conf the system came with (or the administrator wrote) is
 * kept in /var/lib/netmgr/resolv.conf.static, the fallback whenever no
 * connection has DNS servers. */
static void load_static_resolv(void)
{
	static char cur[4096];
	long n = read_file(NETMGR_RESOLV, cur, sizeof(cur));
	long s;

	if (n > 0 && !policy_is_generated(cur, (size_t)n)) {
		if (file_write_atomic(NETMGR_LIB_DIR, NETMGR_RESOLV_STATIC_NAME,
				      cur, (size_t)n, 0644) < 0)
			log_warn("cannot keep a copy of " NETMGR_RESOLV);
	}
	s = read_file(NETMGR_LIB_DIR "/" NETMGR_RESOLV_STATIC_NAME,
		      g_static_resolv, sizeof(g_static_resolv));
	if (s < 0) {
		/* nothing ever saved: the public resolvers */
		s = snprintf(g_static_resolv, sizeof(g_static_resolv),
			     "nameserver 1.1.1.1\nnameserver 9.9.9.9\n"
			     "options timeout:2 attempts:2\n");
	}
	g_static_resolv_len = (size_t)s;
}

static int dirs(void)
{
	int r;

	if ((r = ensure_dir(NETMGR_RUN_DIR, 0755)) < 0 ||
	    (r = ensure_dir(NETMGR_WIFI_DIR, 0700)) < 0 ||
	    (r = ensure_dir(NETMGR_NET_DIR, 0700)) < 0 ||
	    (r = ensure_dir(NETMGR_LIB_DIR, 0700)) < 0) {
		log_err("cannot prepare the state directories: %s",
			strerror(-r));
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct watch sigw = { .fd = -1, .fn = on_signal };
	int foreground = 0, r;
	sigset_t set;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-f"))
			foreground = 1;
		else if (!strcmp(argv[i], "-v"))
			g_log_level = g_log_level < LOG_DEBUG ? g_log_level + 1 :
								LOG_DEBUG;
		else
			usage();
	}
	if (geteuid() != 0) {
		fprintf(stderr, "netmgrd: must be started as root\n");
		return 1;
	}
	umask(022);
	if (chdir("/") < 0)
		return 1;
	if (!foreground)
		daemonize();
	signal(SIGPIPE, SIG_IGN);
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	sigprocmask(SIG_BLOCK, &set, NULL);

	g_epfd = epoll_create1(EPOLL_CLOEXEC);
	if (g_epfd < 0) {
		log_err("epoll: %s", strerror(errno));
		return 1;
	}
	sigw.fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
	if (sigw.fd < 0 || ev_add(&sigw, EPOLLIN) < 0) {
		log_err("signalfd: %s", strerror(errno));
		return 1;
	}
	if (dirs() < 0)
		return 1;
	if ((r = netcfg_init()) < 0) {
		log_err("socket: %s", strerror(-r));
		return 1;
	}
	(void)state_load(NETMGR_WIFI_DIR "/" NETMGR_STATE_NAME, &g_radio);
	wifi_load_known();
	(void)unmanaged_load(NETMGR_UNMANAGED);
	load_static_resolv();
	if (rfkill_open() < 0)
		log_info("no /dev/rfkill: the Wi-Fi switch stops the supplicant");
	rfkill_apply();

	r = clients_listen(NMP_SOCKET_PATH);
	if (r < 0) {
		log_err("cannot listen on " NMP_SOCKET_PATH ": %s",
			strerror(-r));
		return 1;
	}
	r = rtnl_open();
	if (r < 0) {
		log_err("rtnetlink: %s", strerror(-r));
		return 1;
	}
	(void)rtnl_dump();
	iface_recompute();
	log_info("running (Wi-Fi %s%s)", radio_word(),
		 g_radio.airplane ? ", airplane mode" : "");

	while (!g_term) {
		struct epoll_event ev[32];
		uint64_t now = now_ms(), dl;
		int timeout, n;

		if (g_policy_due) {
			g_policy_due = 0;
			iface_recompute();
		}
		dl = iface_deadline();
		if (g_policy_due)
			timeout = 0;
		else if (dl == UINT64_MAX)
			timeout = -1;
		else if (dl <= now)
			timeout = 0;
		else
			timeout = dl - now > 3600000 ? 3600000 : (int)(dl - now);
		n = epoll_wait(g_epfd, ev, 32, timeout);
		if (n < 0 && errno != EINTR) {
			log_err("epoll_wait: %s", strerror(errno));
			break;
		}
		for (int k = 0; k < n; k++) {
			struct watch *w = ev[k].data.ptr;

			/* removed by an earlier handler of this batch (its
			 * memory lives until run_deferred) */
			if (!w || !w->added)
				continue;
			w->fn(w, ev[k].events);
			if (g_term)
				break;
		}
		iface_tick(now_ms());
		run_deferred();
	}

	log_info("stopping");
	iface_shutdown();
	clients_close_all();
	rtnl_close();
	return 0;
}
