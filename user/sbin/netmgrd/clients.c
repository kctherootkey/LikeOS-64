/*
 * netmgrd: the client socket (/var/run/netmgr/socket), connections and
 * events.
 *
 * Every connection is non-blocking and carries the peer credentials the
 * kernel recorded at connect (SO_PEERCRED; a peer without them is
 * refused).  Input is one frame at a time (at most NMP_REQ_MAX bytes of
 * payload; a larger length closes the connection); output is queued up to
 * CLIENT_OUT_MAX bytes -- a client that does not read its replies and
 * events is disconnected.  At most MAX_CLIENTS connections, MAX_PER_UID
 * per user; the input buffer holds one whole request at most, so one
 * client gets a bounded share of every round.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "netmgrd.h"

struct client {
	struct client *next;
	struct watch w;
	uint32_t uid;
	int32_t pid;
	int id;
	int subscribed;
	int dead;
	uint8_t in[4 + NMP_REQ_MAX];
	size_t inlen;
	uint8_t *out;
	size_t outlen;
};

static struct client *g_clients;
static int g_nclients, g_next_id;
static struct watch g_listen = { .fd = -1 };
static char g_reply[NMP_MSG_MAX];

static void client_kill(struct client *c)
{
	c->dead = 1;
}

static void reap(void)
{
	struct client **p = &g_clients;

	while (*p) {
		struct client *c = *p;

		if (!c->dead) {
			p = &c->next;
			continue;
		}
		*p = c->next;
		ev_del(&c->w);
		close(c->w.fd);
		free(c->out);
		defer_free(c);
		g_nclients--;
	}
}

static void queue(struct client *c, const char *payload, size_t len)
{
	uint8_t hdr[4];

	if (c->dead)
		return;
	if (c->outlen + 4 + len > CLIENT_OUT_MAX) {
		log_info("client %d does not read; disconnected", c->id);
		client_kill(c);
		return;
	}
	nmp_put_len(hdr, (uint32_t)len);
	memcpy(c->out + c->outlen, hdr, 4);
	memcpy(c->out + c->outlen + 4, payload, len);
	c->outlen += 4 + len;
}

static void flush(struct client *c)
{
	while (!c->dead && c->outlen) {
		ssize_t n = send(c->w.fd, c->out, c->outlen,
				 MSG_DONTWAIT | MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				client_kill(c);
			break;
		}
		if (n == 0)
			break;
		memmove(c->out, c->out + n, c->outlen - (size_t)n);
		c->outlen -= (size_t)n;
	}
	if (!c->dead)
		ev_mod(&c->w, EPOLLIN | (c->outlen ? EPOLLOUT : 0));
}

static void handle_frame(struct client *c, const uint8_t *p, size_t len)
{
	char line[NMP_REQ_MAX + 1];
	struct nmp_msg m;
	int sub = 0;

	/* one line: an optional final '\n', no other line break, no NUL */
	if (len && p[len - 1] == '\n')
		len--;
	if (!len || memchr(p, '\n', len) || memchr(p, '\0', len)) {
		client_kill(c);
		return;
	}
	memcpy(line, p, len);
	line[len] = '\0';
	nmp_msg_init(&m, g_reply, sizeof(g_reply));
	request_handle(line, c->uid, c->pid, &sub, &m);
	memset(line, 0, sizeof(line)); /* a password may have been in it */
	if (sub)
		c->subscribed = 1;
	if (m.len)
		queue(c, m.buf, m.len);
	else
		client_kill(c); /* unparsable: no tag to answer to */
	if (m.len)
		memset(g_reply, 0, m.len);
}

static void client_io(struct watch *w, uint32_t ev)
{
	struct client *c = w->ctx;

	if (ev & (EPOLLERR | EPOLLHUP)) {
		if (!(ev & EPOLLIN)) {
			client_kill(c);
			return;
		}
	}
	if (ev & EPOLLIN) {
		ssize_t n = recv(c->w.fd, c->in + c->inlen,
				 sizeof(c->in) - c->inlen, MSG_DONTWAIT);

		if (n == 0) {
			client_kill(c);
			return;
		}
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK &&
			    errno != EINTR)
				client_kill(c);
		} else {
			c->inlen += (size_t)n;
		}
	}
	/* every whole frame buffered (the buffer holds at most one full
	 * request, so this is bounded) */
	while (!c->dead && c->inlen >= 4) {
		uint32_t len = nmp_get_len(c->in);

		if (len == 0 || len > NMP_REQ_MAX) {
			client_kill(c);
			break;
		}
		if (c->inlen < 4 + (size_t)len)
			break;
		handle_frame(c, c->in + 4, len);
		memset(c->in + 4, 0, len);
		memmove(c->in, c->in + 4 + len, c->inlen - 4 - len);
		c->inlen -= 4 + (size_t)len;
	}
	if (!c->dead)
		flush(c);
	reap();
}

static int uid_count(uint32_t uid)
{
	int n = 0;

	for (struct client *c = g_clients; c; c = c->next)
		if (!c->dead && c->uid == uid)
			n++;
	return n;
}

static void accept_ready(struct watch *w, uint32_t ev)
{
	(void)ev;
	for (int k = 0; k < 16; k++) {
		struct ucred cred;
		socklen_t clen = sizeof(cred);
		struct client *c;
		int fd = accept4(w->fd, NULL, NULL,
				 SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (fd < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		memset(&cred, 0, sizeof(cred));
		if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
		    clen < sizeof(cred) || cred.pid <= 0) {
			close(fd);
			continue;
		}
		if (g_nclients >= MAX_CLIENTS ||
		    uid_count(cred.uid) >= MAX_PER_UID) {
			log_info("connection of uid %u refused: too many",
				 (unsigned)cred.uid);
			close(fd);
			continue;
		}
		{
			int fl = fcntl(fd, F_GETFL);

			if (fl >= 0)
				fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		}
		c = calloc(1, sizeof(*c));
		if (c)
			c->out = malloc(CLIENT_OUT_MAX);
		if (!c || !c->out) {
			free(c);
			close(fd);
			continue;
		}
		c->w.fd = fd;
		c->w.fn = client_io;
		c->w.ctx = c;
		c->uid = cred.uid;
		c->pid = cred.pid;
		if (++g_next_id <= 0)
			g_next_id = 1;
		c->id = g_next_id;
		if (ev_add(&c->w, EPOLLIN) < 0) {
			free(c->out);
			free(c);
			close(fd);
			continue;
		}
		c->next = g_clients;
		g_clients = c;
		g_nclients++;
		log_debug("client %d: uid %u pid %d", c->id, (unsigned)c->uid,
			  (int)c->pid);
	}
}

int clients_listen(const char *path)
{
	struct sockaddr_un sa;
	struct stat st;
	int fd;

	if (strlen(path) >= sizeof(sa.sun_path))
		return -ENAMETOOLONG;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, path, strlen(path) + 1);
	if (lstat(path, &st) == 0) {
		int t;

		if (!S_ISSOCK(st.st_mode))
			return -EEXIST;
		t = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (t >= 0) {
			if (connect(t, (struct sockaddr *)&sa, sizeof(sa)) ==
			    0) {
				close(t);
				log_err("another netmgrd is running");
				return -EADDRINUSE;
			}
			close(t);
		}
		if (unlink(path) < 0 && errno != ENOENT)
			return -errno;
	}
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	/* everybody may connect and read; changes are decided per request */
	if (chmod(path, 0666) < 0)
		log_warn("chmod %s: %s", path, strerror(errno));
	if (listen(fd, 16) < 0) {
		int e = errno;

		close(fd);
		unlink(path);
		return -e;
	}
	g_listen.fd = fd;
	g_listen.fn = accept_ready;
	if (ev_add(&g_listen, EPOLLIN) < 0) {
		close(fd);
		unlink(path);
		g_listen.fd = -1;
		return -EIO;
	}
	return 0;
}

void clients_close_all(void)
{
	for (struct client *c = g_clients; c; c = c->next) {
		flush(c);
		client_kill(c);
	}
	reap();
	if (g_listen.fd >= 0) {
		ev_del(&g_listen);
		close(g_listen.fd);
		g_listen.fd = -1;
		unlink(NMP_SOCKET_PATH);
	}
}

void clients_event(const char *payload, size_t len)
{
	for (struct client *c = g_clients; c; c = c->next)
		if (c->subscribed && !c->dead) {
			queue(c, payload, len);
			flush(c);
		}
	reap();
}

/* ---- event messages --------------------------------------------------------------- */

static void send_event(struct nmp_msg *m)
{
	nmp_msg_end(m);
	if (!nmp_msg_overflow(m))
		clients_event(m->buf, m->len);
}

void event_state(const struct iface *i)
{
	char buf[256];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT state");
	nmp_msg_kv(&m, "iface", i->name);
	nmp_msg_kv(&m, "state", nmp_state_name(i->state < 0 ? 0 : i->state));
	send_event(&m);
}

void event_simple(const char *kind, const char *iface)
{
	char buf[128];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT");
	nmp_msg_word(&m, kind);
	if (iface)
		nmp_msg_kv(&m, "iface", iface);
	send_event(&m);
}

void event_failed(const struct iface *i, const uint8_t *ssid, int len,
		  int reason)
{
	char buf[256];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT failed");
	nmp_msg_kv(&m, "iface", i->name);
	if (len > 0)
		nmp_msg_kv_bytes(&m, "ssid", ssid, (size_t)len);
	nmp_msg_kv(&m, "reason", nmp_fail_name(reason));
	send_event(&m);
}

void event_connected(const struct iface *i)
{
	char buf[256];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT connected");
	nmp_msg_kv(&m, "iface", i->name);
	if (i->wifi && i->wifi->st.ssid_len > 0)
		nmp_msg_kv_bytes(&m, "ssid", i->wifi->st.ssid,
				 (size_t)i->wifi->st.ssid_len);
	send_event(&m);
}

const char *radio_word(void)
{
	if (g_wifi_hard_blocked)
		return "hard";
	return g_radio.wifi_enabled ? "on" : "off";
}

void event_radio(void)
{
	char buf[128];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT radio");
	nmp_msg_kv(&m, "wifi", radio_word());
	nmp_msg_kv_u64(&m, "airplane", g_radio.airplane ? 1 : 0);
	send_event(&m);
}

void event_primary(const char *iface)
{
	char buf[128];
	struct nmp_msg m;

	nmp_msg_init(&m, buf, sizeof(buf));
	nmp_msg_line(&m, "0 EVENT primary");
	nmp_msg_kv(&m, "iface", iface);
	send_event(&m);
}
