/* Tests of the local socket family (kernel/net/unix_socket.c, compiled
 * unchanged) on the host: host/test-unix.sh.
 *
 *   dgram      datagram sockets made by socket(): bind, connect, the
 *              control-interface pattern (the server answers to the
 *              address recvfrom() gave it), one datagram per receive,
 *              MSG_TRUNC, MSG_PEEK, FIONREAD/TIOCOUTQ, the sender's name
 *              (path, none, automatic abstract name), ENOENT /
 *              ECONNREFUSED / EPROTOTYPE / EPERM / ENOTCONN, AF_UNSPEC,
 *              the receive-queue limit (EAGAIN, a blocked sender released
 *              by a read, poll's POLLOUT), the send-buffer limit,
 *              descriptors travelling with a datagram, SHUT_RD/SHUT_WR,
 *              the destination closing (ECONNREFUSED, then ENOTCONN;
 *              reconnecting discards what was received, ECONNRESET to a
 *              peer connected back), a stale node
 *   stress     senders and readers on several threads against one
 *              receiver with a full queue, closes in the middle
 *   stream     what must not change: a stream connection (connect,
 *              accept, bytes both ways, end of file), a socketpair()
 *              datagram pair (the connected ring)
 * Every socket's memory is checked (AddressSanitizer, leaks included).
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/net.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include "uk.h"

#ifndef POLLIN
#define POLLIN 0x001
#endif
#ifndef POLLOUT
#define POLLOUT 0x004
#endif
#ifndef POLLHUP
#define POLLHUP 0x010
#endif

static int g_fail, g_pass;

static void ck(int ok, const char *what, int line)
{
	if (ok) {
		g_pass++;
		return;
	}
	g_fail++;
	kprintf("FAIL test_unix.c:%d: %s\n", line, what);
}
#define CK(c) ck(!!(c), #c, __LINE__)

static int slen(const char *s)
{
	int n = 0;

	while (s[n])
		n++;
	return n;
}

static socklen_t addr_of(struct sockaddr_un *a, const char *path)
{
	__builtin_memset(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	__builtin_memcpy(a->sun_path, path, (size_t)slen(path) + 1);
	return sizeof(*a);
}

static unix_socket_t *mk(int type)
{
	unix_socket_t *s = NULL;

	if (unix_create(type, &s))
		return NULL;
	return s;
}

static unix_socket_t *mk_bound(const char *path)
{
	struct sockaddr_un a;
	unix_socket_t *s = mk(SOCK_DGRAM);

	if (s && unix_bind(s, &a, addr_of(&a, path))) {
		unix_close(s);
		return NULL;
	}
	return s;
}

static int dsend(unix_socket_t *s, const char *to, const void *buf, int len,
		 int flags)
{
	struct sockaddr_un a;
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = (size_t)len };

	if (!to)
		return unix_dgram_send(s, NULL, 0, &iov, 1, flags, NULL, 0);
	return unix_dgram_send(s, &a, addr_of(&a, to), &iov, 1, flags, NULL, 0);
}

static int drecv(unix_socket_t *s, void *buf, int len, int flags,
		 struct unix_dgram_rx *rx)
{
	struct iovec iov = { .iov_base = buf, .iov_len = (size_t)len };
	struct unix_dgram_rx tmp;
	struct unix_dgram_rx *r = rx ? rx : &tmp;
	int n = unix_dgram_recv(s, &iov, 1, flags, r);

	if (!rx)
		for (int i = 0; i < tmp.nfds; i++)
			fd_release_entry((struct vfs_file *)tmp.fds[i]);
	return n;
}

static int same(const void *a, const void *b, int n)
{
	return !__builtin_memcmp(a, b, (size_t)n);
}

/* ---- dgram ---- */

struct blocked {
	unix_socket_t *s;
	const char *to;
	volatile int done;
	int r;
};

static void blocked_send(void *arg)
{
	struct blocked *b = arg;

	uk_register_task();
	b->r = dsend(b->s, b->to, "late", 4, 0);
	__atomic_store_n(&b->done, 1, __ATOMIC_RELEASE);
}

static void blocked_recv(void *arg)
{
	struct blocked *b = arg;
	char buf[16];

	uk_register_task();
	b->r = drecv(b->s, buf, sizeof(buf), 0, NULL);
	__atomic_store_n(&b->done, 1, __ATOMIC_RELEASE);
}

static void t_dgram(void)
{
	const char *ps = "/run/srv", *pc = "/tmp/wpa_ctrl_1-1", *px = "/tmp/x";
	struct unix_dgram_rx rx;
	struct sockaddr_un a;
	unix_socket_t *srv, *cl, *x;
	char buf[256];
	int n, v;

	kprintf("RUN  dgram\n");
	uk_register_task();
	srv = mk_bound(ps);
	cl = mk_bound(pc);
	CK(srv && cl);
	if (!srv || !cl)
		return;
	CK(srv->dgram && cl->dgram);
	{
		struct kstat st;

		CK(vfs_stat(ps, &st) == ST_OK && S_ISSOCK(st.st_mode));
	}
	CK(unix_connect(cl, &a, addr_of(&a, ps)) == 0);
	CK(unix_send(cl, "PING", 4, 0) == 4);
	n = drecv(srv, buf, sizeof(buf), 0, &rx);
	CK(n == 4 && same(buf, "PING", 4));
	CK(rx.fromlen == sizeof(sa_family_t) + (socklen_t)slen(pc) + 1);
	CK(rx.from.sun_family == AF_UNIX && same(rx.from.sun_path, pc, slen(pc) + 1));
	{
		struct iovec iov = { .iov_base = "PONG\n", .iov_len = 5 };

		CK(unix_dgram_send(srv, &rx.from, rx.fromlen, &iov, 1, 0, NULL,
				   0) == 5);
	}
	n = unix_recv(cl, buf, sizeof(buf), 0);
	CK(n == 5 && same(buf, "PONG\n", 5));

	/* boundaries */
	unix_send(cl, "a", 1, 0);
	unix_send(cl, "bb", 2, 0);
	unix_send(cl, "ccc", 3, 0);
	CK(unix_recv(srv, buf, sizeof(buf), 0) == 1);
	CK(unix_recv(srv, buf, sizeof(buf), 0) == 2);
	CK(unix_recv(srv, buf, sizeof(buf), 0) == 3 && same(buf, "ccc", 3));
	CK(unix_recv(srv, buf, sizeof(buf), MSG_DONTWAIT) == -EAGAIN);
	/* an empty datagram is one too */
	CK(unix_send(cl, "", 0, 0) == 0);
	CK(drecv(srv, buf, sizeof(buf), MSG_DONTWAIT, NULL) == 0);
	CK(unix_recv(srv, buf, sizeof(buf), MSG_DONTWAIT) == -EAGAIN);

	/* truncation, FIONREAD, TIOCOUTQ */
	unix_send(cl, "0123456789", 10, 0);
	unix_send(cl, "NEXT", 4, 0);
	CK(unix_dgram_ioctl(srv, 0x541B, &v) == 0 && v == 10);
	CK(unix_dgram_ioctl(cl, 0x5411, &v) == 0 && v > 14);
	n = drecv(srv, buf, 4, MSG_TRUNC, &rx);
	CK(n == 10 && same(buf, "0123", 4) && (rx.msg_flags & MSG_TRUNC));
	n = drecv(srv, buf, sizeof(buf), 0, &rx);
	CK(n == 4 && same(buf, "NEXT", 4) && !(rx.msg_flags & MSG_TRUNC));
	CK(unix_dgram_ioctl(srv, 0x541B, &v) == 0 && v == 0);
	CK(unix_dgram_ioctl(cl, 0x5411, &v) == 0 && v == 0);

	/* peek */
	unix_send(cl, "peek", 4, 0);
	CK(unix_recv(srv, buf, sizeof(buf), MSG_PEEK) == 4);
	CK(unix_recv(srv, buf, sizeof(buf), MSG_PEEK) == 4);
	CK(unix_recv(srv, buf, sizeof(buf), 0) == 4 && same(buf, "peek", 4));

	/* poll */
	CK(!(unix_poll(srv, POLLIN) & POLLIN));
	CK(unix_poll(cl, POLLOUT) & POLLOUT);
	unix_send(cl, "x", 1, 0);
	CK(unix_poll(srv, POLLIN) & POLLIN);
	unix_recv(srv, buf, sizeof(buf), 0);

	/* addressing errors */
	x = mk(SOCK_DGRAM);
	CK(x);
	CK(unix_send(x, "z", 1, 0) == -ENOTCONN);
	CK(dsend(x, "/tmp/none", "z", 1, 0) == -ENOENT);
	CK(unix_connect(x, &a, addr_of(&a, "/tmp/none")) == -ENOENT);
	uk_vfs_add_file("/tmp/plain");
	CK(dsend(x, "/tmp/plain", "z", 1, 0) == -ECONNREFUSED);
	vfs_unlink("/tmp/plain");
	{
		unix_socket_t *ls = mk(SOCK_STREAM);

		CK(ls && unix_bind(ls, &a, addr_of(&a, "/tmp/stream")) == 0 &&
		   unix_listen(ls, 1) == 0);
		CK(unix_connect(x, &a, addr_of(&a, "/tmp/stream")) ==
		   -EPROTOTYPE);
		CK(dsend(x, "/tmp/stream", "z", 1, 0) == -EPROTOTYPE);
		unix_close(ls);
	}

	/* the sender's name: none, then an automatic abstract one */
	CK(dsend(x, ps, "anon", 4, 0) == 4);
	CK(drecv(srv, buf, sizeof(buf), 0, &rx) == 4 && rx.fromlen == 0);
	{
		struct sockaddr_un an, me;
		socklen_t ml = sizeof(me);
		unix_socket_t *ab = mk(SOCK_DGRAM);

		__builtin_memset(&an, 0, sizeof(an));
		an.sun_family = AF_UNIX;
		CK(unix_bind(ab, &an, sizeof(sa_family_t)) == 0);
		CK(unix_getname(ab, 0, &me, &ml) == 0 &&
		   ml == sizeof(sa_family_t) + 6 && me.sun_path[0] == 0);
		CK(unix_bind(ab, &an, sizeof(sa_family_t)) == -EINVAL);
		CK(dsend(ab, ps, "auto", 4, 0) == 4);
		CK(drecv(srv, buf, sizeof(buf), 0, &rx) == 4 &&
		   rx.fromlen == sizeof(sa_family_t) + 6 &&
		   same(rx.from.sun_path, me.sun_path, 6));
		{
			struct iovec iov = { .iov_base = "ok", .iov_len = 2 };

			CK(unix_dgram_send(srv, &rx.from, rx.fromlen, &iov, 1, 0,
					   NULL, 0) == 2);
		}
		CK(unix_recv(ab, buf, sizeof(buf), 0) == 2);
		/* a second automatic name differs */
		{
			unix_socket_t *ab2 = mk(SOCK_DGRAM);
			struct sockaddr_un me2;
			socklen_t ml2 = sizeof(me2);

			CK(unix_bind(ab2, &an, sizeof(sa_family_t)) == 0 &&
			   unix_getname(ab2, 0, &me2, &ml2) == 0 &&
			   !same(me2.sun_path, me.sun_path, 6));
			unix_close(ab2);
		}
		unix_close(ab);
	}

	/* a socket connected elsewhere refuses third parties */
	{
		unix_socket_t *third = mk_bound(px);

		CK(unix_connect(srv, &a, addr_of(&a, pc)) == 0);
		CK(dsend(third, ps, "t", 1, 0) == -EPERM);
		CK(unix_connect(third, &a, addr_of(&a, ps)) == -EPERM);
		/* the one it is connected to gets through, and is not held
		 * back by the queue limit (the answer channel) */
		for (int i = 0; i < 20; i++)
			CK(unix_send(cl, "r", 1, MSG_DONTWAIT) == 1);
		while (unix_recv(srv, buf, sizeof(buf), MSG_DONTWAIT) > 0)
			;
		a.sun_family = 0;
		CK(unix_connect(srv, &a, sizeof(sa_family_t)) == 0);
		CK(dsend(third, ps, "t", 1, 0) == 1);
		CK(unix_recv(srv, buf, sizeof(buf), 0) == 1);
		unix_close(third);
	}

	/* the queue limit: 11 waiting, then EAGAIN; poll not writable;
	 * a blocked sender released by a read */
	{
		int q = 0;
		struct blocked b = { cl, NULL, 0, 0 };
		void *th;

		while (q < 64 && unix_send(cl, "q", 1, MSG_DONTWAIT) == 1)
			q++;
		CK(q == 11);
		CK(unix_send(cl, "q", 1, MSG_DONTWAIT) == -EAGAIN);
		CK(!(unix_poll(cl, POLLOUT) & POLLOUT));
		CK(dsend(x, ps, "q", 1, MSG_DONTWAIT) == -EAGAIN);
		th = h_thread(blocked_send, &b);
		h_usleep(100000);
		CK(!b.done);
		v = uk_poll_notifies;
		CK(unix_recv(srv, buf, sizeof(buf), 0) == 1);
		CK(uk_poll_notifies > v); /* the connected sender's poll */
		for (int i = 0; i < 2000 && !b.done; i++)
			h_usleep(1000);
		CK(b.done && b.r == 4);
		h_join(th);
		while (unix_recv(srv, buf, sizeof(buf), MSG_DONTWAIT) > 0)
			;
		CK(unix_poll(cl, POLLOUT) & POLLOUT);
	}

	/* the send buffer: a sender's unread bytes hold it back */
	{
		static char big[60000];
		unix_socket_t *sink = mk_bound("/tmp/sink");
		int sent = 0, r;

		CK(sink && unix_connect(sink, &a, addr_of(&a, "/tmp/bigsrc")) ==
				   -ENOENT);
		while (sent < 100) {
			r = dsend(x, "/tmp/sink", big, sizeof(big), MSG_DONTWAIT);
			if (r < 0)
				break;
			sent++;
		}
		CK(sent >= 3 && sent <= 5 && r == -EAGAIN);
		CK(!(unix_poll(x, POLLOUT) & POLLOUT));
		CK(drecv(sink, big, sizeof(big), 0, NULL) == (int)sizeof(big));
		CK(dsend(x, "/tmp/sink", big, sizeof(big), MSG_DONTWAIT) ==
		   (int)sizeof(big));
		/* closing the receiver gives every byte back */
		unix_close(sink);
		CK(unix_dgram_ioctl(x, 0x5411, &v) == 0 && v == 0);
		CK(dsend(x, "/tmp/sink", "z", 1, 0) == -ENOENT);
		/* larger than the send buffer allows: refused before any
		 * byte is read */
		CK(dsend(x, ps, big, 212992, 0) == -EMSGSIZE);
	}

	/* descriptors */
	{
		void *ent[2] = { (void *)0x1001, (void *)0x1002 };
		struct iovec iov = { .iov_base = "f", .iov_len = 1 };
		int rel0 = uk_released_entries;

		CK(unix_dgram_send(cl, NULL, 0, &iov, 1, 0, ent, 2) == 1);
		CK(drecv(srv, buf, sizeof(buf), 0, &rx) == 1 && rx.nfds == 2 &&
		   rx.fds[0] == ent[0] && rx.fds[1] == ent[1]);
		/* read() has nowhere to put them: they are released */
		CK(unix_dgram_send(cl, NULL, 0, &iov, 1, 0, ent, 2) == 1);
		CK(unix_recv(srv, buf, sizeof(buf), 0) == 1);
		CK(uk_released_entries == rel0 + 2);
		/* a failed send leaves them with the caller */
		CK(unix_dgram_send(x, NULL, 0, &iov, 1, 0, ent, 2) == -ENOTCONN);
		CK(uk_released_entries == rel0 + 2);
		/* queued and never read: released with the receiver's queue */
		CK(dsend(x, px, "z", 1, 0) == -ENOENT);
	}

	/* shutdown */
	{
		unix_socket_t *s = mk(SOCK_DGRAM);

		CK(unix_shutdown(s, SHUT_RD) == 0);
		CK(unix_recv(s, buf, sizeof(buf), 0) == 0);
		CK(unix_poll(s, POLLIN) & POLLIN);
		CK(unix_shutdown(s, SHUT_WR) == 0);
		CK(dsend(s, ps, "z", 1, 0) == -EPIPE);
		CK(unix_poll(s, POLLIN) & POLLHUP);
		unix_close(s);
	}

	/* a blocked reader is released by a datagram */
	{
		struct blocked b = { srv, NULL, 0, 0 };
		void *th = h_thread(blocked_recv, &b);

		h_usleep(50000);
		CK(!b.done);
		unix_send(cl, "wake", 4, 0);
		for (int i = 0; i < 2000 && !b.done; i++)
			h_usleep(1000);
		CK(b.done && b.r == 4);
		h_join(th);
	}

	/* reconnecting discards what was received, and tells a peer that
	 * was connected back */
	{
		unix_socket_t *p2 = mk_bound("/tmp/p2");

		CK(unix_connect(srv, &a, addr_of(&a, pc)) == 0);
		CK(unix_send(cl, "lost", 4, 0) == 4);
		CK(unix_connect(srv, &a, addr_of(&a, "/tmp/p2")) == 0);
		CK(unix_recv(srv, buf, sizeof(buf), MSG_DONTWAIT) == -EAGAIN);
		CK(unix_recv(cl, buf, sizeof(buf), MSG_DONTWAIT) == -ECONNRESET);
		CK(unix_recv(cl, buf, sizeof(buf), MSG_DONTWAIT) == -EAGAIN);
		a.sun_family = 0;
		CK(unix_connect(srv, &a, sizeof(sa_family_t)) == 0);
		unix_close(p2);
	}

	/* the destination closes: refused once, then unconnected; its
	 * node goes, a blocked sender is let go */
	{
		struct blocked b = { cl, NULL, 0, 0 };
		void *th;
		struct kstat st;
		int q = 0;

		while (q < 64 && unix_send(cl, "q", 1, MSG_DONTWAIT) == 1)
			q++;
		th = h_thread(blocked_send, &b);
		h_usleep(50000);
		CK(!b.done);
		unix_close(srv);
		srv = NULL;
		for (int i = 0; i < 2000 && !b.done; i++)
			h_usleep(1000);
		CK(b.done && b.r == -ECONNREFUSED);
		h_join(th);
		CK(vfs_stat(ps, &st) == ST_NOT_FOUND);
		CK(unix_send(cl, "dead", 4, 0) == -ENOTCONN);
		CK(unix_dgram_ioctl(cl, 0x5411, &v) == 0 && v == 0);
	}

	/* a stale node: bind refuses, connect finds nobody, unlink + bind */
	{
		unix_socket_t *s2 = mk(SOCK_DGRAM);

		uk_vfs_add_file(ps);
		CK(unix_bind(s2, &a, addr_of(&a, ps)) == -EADDRINUSE);
		CK(unix_connect(x, &a, addr_of(&a, ps)) == -ECONNREFUSED);
		vfs_unlink(ps);
		CK(unix_bind(s2, &a, addr_of(&a, ps)) == 0);
		/* a bound name is unique while its socket lives */
		{
			unix_socket_t *s3 = mk(SOCK_DGRAM);

			vfs_unlink(ps);
			CK(unix_bind(s3, &a, addr_of(&a, ps)) == -EADDRINUSE);
			unix_close(s3);
		}
		unix_close(s2);
	}
	unix_close(x);
	unix_close(cl);
	kprintf("done dgram\n");
}

/* ---- stress ---- */

static unix_socket_t *g_rcv;
static volatile int g_stop, g_rstop;
static volatile int g_got;

static void st_sender(void *arg)
{
	unix_socket_t *s = mk(SOCK_DGRAM);
	struct sockaddr_un a;
	int id = (int)(long)arg;

	uk_register_task();
	if (id & 1)
		unix_connect(s, &a, addr_of(&a, "/tmp/stress"));
	for (int i = 0; i < 3000 && !g_stop; i++) {
		char m[64];
		int r = (id & 1) ? unix_send(s, m, 1 + (i % 60), (i & 7) ? 0 : MSG_DONTWAIT) :
				   dsend(s, "/tmp/stress", m, 1 + (i % 60), 0);

		if (r == -ECONNREFUSED || r == -ENOENT || r == -ENOTCONN)
			break;
	}
	unix_close(s);
}

static void st_reader(void *arg)
{
	char buf[128];

	(void)arg;
	uk_register_task();
	while (!g_rstop) {
		int r = drecv(g_rcv, buf, sizeof(buf), MSG_DONTWAIT, NULL);

		if (r > 0)
			__atomic_add_fetch(&g_got, 1, __ATOMIC_RELAXED);
		else
			h_yield();
	}
}

static void t_stress(void)
{
	void *th[8];

	kprintf("RUN  stress\n");
	uk_register_task();
	g_rcv = mk_bound("/tmp/stress");
	CK(g_rcv);
	for (int i = 0; i < 6; i++)
		th[i] = h_thread(st_sender, (void *)(long)i);
	th[6] = h_thread(st_reader, NULL);
	th[7] = h_thread(st_reader, NULL);
	h_usleep(300000);
	/* the readers stop, the queue fills, and the receiver goes away
	 * with senders queued and blocked */
	g_rstop = 1;
	h_join(th[6]);
	h_join(th[7]);
	h_usleep(100000);
	unix_close(g_rcv);
	for (int i = 0; i < 6; i++)
		h_join(th[i]);
	g_stop = 1;
	CK(g_got > 0);
	kprintf("done stress (%d datagrams read)\n", g_got);
}

/* ---- stream: unchanged ---- */

static void t_stream(void)
{
	struct sockaddr_un a;
	unix_socket_t *ls, *c, *acc = NULL, *sv[2];
	char buf[64];

	kprintf("RUN  stream\n");
	uk_register_task();
	ls = mk(SOCK_STREAM);
	c = mk(SOCK_STREAM);
	CK(ls && c && !ls->dgram && !c->dgram);
	CK(unix_bind(ls, &a, addr_of(&a, "/tmp/st")) == 0);
	CK(unix_listen(ls, 4) == 0);
	CK(unix_connect(c, &a, addr_of(&a, "/tmp/st")) == 0);
	CK(unix_accept(ls, NULL, NULL, &acc) == 0 && acc);
	CK(unix_send(c, "hello", 5, 0) == 5);
	CK(unix_send(c, "world", 5, 0) == 5);
	/* a byte stream: the two sends read as one */
	CK(unix_recv(acc, buf, sizeof(buf), 0) == 10 && same(buf, "helloworld", 10));
	CK(unix_send(acc, "back", 4, 0) == 4);
	CK(unix_recv(c, buf, sizeof(buf), 0) == 4);
	unix_close(acc);
	CK(unix_recv(c, buf, sizeof(buf), 0) == 0);
	CK(unix_poll(c, POLLIN) & POLLHUP);
	unix_close(c);
	unix_close(ls);

	/* a socketpair() datagram pair keeps the connected ring */
	CK(unix_socketpair(SOCK_DGRAM, sv) == 0);
	CK(!sv[0]->dgram && !sv[1]->dgram);
	CK(unix_send(sv[0], "dgram test", 10, 0) == 10);
	CK(unix_recv(sv[1], buf, sizeof(buf), 0) == 10 && same(buf, "dgram test", 10));
	unix_close(sv[0]);
	CK(unix_recv(sv[1], buf, sizeof(buf), 0) == 0);
	unix_close(sv[1]);
	kprintf("done stream\n");
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	t_dgram();
	t_stress();
	t_stream();
	kprintf("%d checks passed, %d failed\n", g_pass, g_fail);
	h_exit(g_fail ? 1 : 0);
}
