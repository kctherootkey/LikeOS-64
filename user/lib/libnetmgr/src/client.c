/*
 * libnetmgr: connections, requests and replies, events, record parsing.
 * See include/netmgr/netmgr.h for the API and include/netmgr/proto.h for
 * the wire format.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "netmgr/netmgr.h"
#include "netmgr/proto.h"
#include "nm_internal.h"

struct nm_client {
	int fd;
	int events; /* an event connection */
	int may;
	uint32_t next_tag;
	char err[256];
	/* received bytes not yet consumed (event connections) */
	uint8_t *rbuf;
	size_t rlen;
};

static void wipe(void *p, size_t n)
{
	volatile unsigned char *v = p;

	while (n--)
		*v++ = 0;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---- low-level I/O with a deadline ------------------------------------------ */

static int wait_fd(int fd, short ev, uint64_t deadline)
{
	for (;;) {
		struct pollfd p = { .fd = fd, .events = ev, .revents = 0 };
		uint64_t now = mono_ms();
		int r;

		if (now >= deadline)
			return -ETIMEDOUT;
		r = poll(&p, 1, (int)(deadline - now));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -ETIMEDOUT;
		if (p.revents & (ev | POLLHUP | POLLERR))
			return 0;
	}
}

static int write_all(int fd, const void *buf, size_t len, uint64_t deadline)
{
	const uint8_t *p = buf;

	while (len) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				int r = wait_fd(fd, POLLOUT, deadline);
				if (r < 0)
					return r;
				continue;
			}
			return -errno;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int read_all(int fd, void *buf, size_t len, uint64_t deadline)
{
	uint8_t *p = buf;

	while (len) {
		ssize_t n;
		int r = wait_fd(fd, POLLIN, deadline);

		if (r < 0)
			return r;
		n = recv(fd, p, len, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN ||
			    errno == EWOULDBLOCK)
				continue;
			return -errno;
		}
		if (n == 0)
			return -ECONNRESET;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* Send one request (payload: one line with '\n'). */
static int send_frame(nm_client *c, const char *payload, size_t len)
{
	uint8_t hdr[4];
	uint64_t deadline = mono_ms() + NM_TIMEOUT_MS;
	int r;

	if (len > NMP_REQ_MAX)
		return -EMSGSIZE;
	nmp_put_len(hdr, (uint32_t)len);
	r = write_all(c->fd, hdr, 4, deadline);
	if (r == 0)
		r = write_all(c->fd, payload, len, deadline);
	return r;
}

/* Read one whole frame (blocking up to the deadline).  *out is malloc'd and
 * NUL-terminated. */
static int recv_frame(nm_client *c, char **out, size_t *olen, uint64_t deadline)
{
	uint8_t hdr[4];
	uint32_t len;
	char *buf;
	int r = read_all(c->fd, hdr, 4, deadline);

	if (r < 0)
		return r;
	len = nmp_get_len(hdr);
	if (len == 0 || len > NMP_MSG_MAX)
		return -EPROTO;
	buf = malloc((size_t)len + 1);
	if (!buf)
		return -ENOMEM;
	r = read_all(c->fd, buf, len, deadline);
	if (r < 0) {
		free(buf);
		return r;
	}
	buf[len] = '\0';
	*out = buf;
	*olen = len;
	return 0;
}

/* A request: `line' is the request without tag (e.g. "STATUS"), built by the
 * caller with nmp_msg.  The reply payload (after its first line) is returned
 * in *body (malloc'd) when body is not NULL. */
static int call(nm_client *c, struct nmp_msg *req, char **body, size_t *blen)
{
	char line[512];
	char *payload = NULL;
	size_t plen = 0, pos = 0;
	uint64_t deadline;
	uint32_t tag;
	int r;

	c->err[0] = '\0';
	if (c->fd < 0)
		return -ENOTCONN;
	if (c->events)
		return -EINVAL;
	if (nmp_msg_overflow(req))
		return -E2BIG;
	nmp_msg_end(req);
	if (nmp_msg_overflow(req))
		return -E2BIG;
	tag = c->next_tag++;
	if (!c->next_tag)
		c->next_tag = 1;
	r = send_frame(c, req->buf, req->len);
	if (r < 0)
		return r;
	deadline = mono_ms() + NM_TIMEOUT_MS;
	for (;;) {
		long ll;

		r = recv_frame(c, &payload, &plen, deadline);
		if (r < 0)
			return r;
		pos = 0;
		ll = nmp_next_line(payload, plen, &pos, line, sizeof(line));
		if (ll < 0) {
			free(payload);
			return -EPROTO;
		}
		if (line[0] == '0' && line[1] == ' ') {
			/* an event on a request connection: not ours */
			free(payload);
			continue;
		}
		break;
	}
	r = nm_parse_reply_head(line, tag, c->err, sizeof(c->err));
	if (r == 0 && body) {
		size_t rest = plen - pos;
		char *b = malloc(rest + 1);

		if (!b) {
			r = -ENOMEM;
		} else {
			memcpy(b, payload + pos, rest);
			b[rest] = '\0';
			*body = b;
			*blen = rest;
		}
	}
	free(payload);
	return r;
}

/* Start a request message in `buf' with the tag the next call will use. */
static void req_begin(nm_client *c, struct nmp_msg *m, char *buf, size_t cap,
		      const char *verb)
{
	char t[16];

	snprintf(t, sizeof(t), "%u", (unsigned)c->next_tag);
	nmp_msg_init(m, buf, cap);
	nmp_msg_line(m, t);
	nmp_msg_word(m, verb);
}

/* ---- connections ------------------------------------------------------------- */

static int do_open(nm_client **out, int events)
{
	struct sockaddr_un sa;
	nm_client *c;
	char buf[128];
	struct nmp_msg m;
	char *body = NULL;
	size_t blen = 0;
	int r;

	*out = NULL;
	c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->next_tag = 1;
	c->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (c->fd < 0) {
		r = -errno;
		free(c);
		return r;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
#ifdef NM_HOST_TEST
	/* the host tests run a fake daemon on a socket of their own */
	if (getenv("NETMGR_TEST_SOCKET") &&
	    strlen(getenv("NETMGR_TEST_SOCKET")) < sizeof(sa.sun_path))
		strcpy(sa.sun_path, getenv("NETMGR_TEST_SOCKET"));
	else
#endif
		memcpy(sa.sun_path, NMP_SOCKET_PATH, sizeof(NMP_SOCKET_PATH));
	if (connect(c->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		r = -errno;
		close(c->fd);
		free(c);
		return r;
	}
	req_begin(c, &m, buf, sizeof(buf), "HELLO");
	nmp_msg_kv_u64(&m, "version", NMP_VERSION);
	r = call(c, &m, &body, &blen);
	if (r == 0) {
		size_t pos = 0;
		char line[256], *tok[8];
		long ll;
		int n;

		r = -EPROTO;
		ll = nmp_next_line(body, blen, &pos, line, sizeof(line));
		if (ll > 0 && (n = nmp_split(line, tok, 8)) > 0 &&
		    !strcmp(tok[0], "hello")) {
			c->may = nmp_parse_bool(nmp_find(tok, n, 1, "may",
							 NULL)) == 1;
			r = 0;
		}
	}
	free(body);
	if (r == 0 && events) {
		req_begin(c, &m, buf, sizeof(buf), "SUBSCRIBE");
		r = call(c, &m, NULL, NULL);
		if (r == 0) {
			int fl = fcntl(c->fd, F_GETFL);

			c->events = 1;
			c->rbuf = malloc(4 + NMP_MSG_MAX);
			if (!c->rbuf)
				r = -ENOMEM;
			else if (fl < 0 ||
				 fcntl(c->fd, F_SETFL, fl | O_NONBLOCK) < 0)
				r = -errno;
		}
	}
	if (r < 0) {
		nm_close(c);
		return r;
	}
	*out = c;
	return 0;
}

NM_EXPORT int nm_open(nm_client **out)
{
	return do_open(out, 0);
}

NM_EXPORT int nm_open_events(nm_client **out)
{
	return do_open(out, 1);
}

NM_EXPORT void nm_close(nm_client *c)
{
	if (!c)
		return;
	if (c->fd >= 0)
		close(c->fd);
	free(c->rbuf);
	free(c);
}

NM_EXPORT const char *nm_last_error(const nm_client *c)
{
	return c ? c->err : "";
}

NM_EXPORT int nm_may_modify(const nm_client *c)
{
	return c ? c->may : 0;
}

NM_EXPORT const char *nm_strerror(int err)
{
	if (err < 0)
		err = -err;
	switch (err) {
	case 0:
		return "success";
	case ECONNREFUSED:
	case ENOENT:
		return "not found (or the network manager is not running)";
	case EPERM:
	case EACCES:
		return "permission denied (only the user at the console or root)";
	case EINVAL:
		return "invalid argument";
	case EOPNOTSUPP:
		return "not supported";
	case ETIMEDOUT:
		return "timed out";
	case EPROTO:
		return "protocol error";
	case ENODEV:
		return "no such interface";
	case EBUSY:
		return "busy";
	case ENOMEM:
		return "out of memory";
	case ECONNRESET:
	case ENOTCONN:
		return "the network manager closed the connection";
	case ERANGE:
		return "value out of range";
	case ENETDOWN:
		return "the radio is off";
	default:
		return strerror(err);
	}
}

/* ---- record parsing ------------------------------------------------------------ */

int nm_parse_ipv4(const char *s, uint32_t *out)
{
	uint8_t b[4];

	if (!s)
		return -1;
	if (!*s) {
		*out = 0;
		return 0;
	}
	for (int i = 0; i < 4; i++) {
		unsigned v = 0;
		int d = 0;

		while (*s >= '0' && *s <= '9') {
			v = v * 10 + (unsigned)(*s++ - '0');
			if (++d > 3 || v > 255)
				return -1;
		}
		if (!d)
			return -1;
		b[i] = (uint8_t)v;
		if (i < 3 && *s++ != '.')
			return -1;
	}
	if (*s)
		return -1;
	memcpy(out, b, 4); /* network byte order */
	return 0;
}

static int hexd(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int nm_parse_mac(const char *s, uint8_t mac[6])
{
	if (!s)
		return -1;
	if (!*s) {
		memset(mac, 0, 6);
		return 0;
	}
	for (int i = 0; i < 6; i++) {
		int h = hexd(s[0]), l = h < 0 ? -1 : hexd(s[1]);

		if (h < 0 || l < 0)
			return -1;
		mac[i] = (uint8_t)(h * 16 + l);
		s += 2;
		if (i < 5 && *s++ != ':')
			return -1;
	}
	return *s ? -1 : 0;
}

int nm_parse_ssid(const char *s, struct nm_ssid *out)
{
	uint8_t tmp[NM_SSID_MAX + 1];
	long n;

	if (!s)
		return -1;
	n = nmp_decode(tmp, sizeof(tmp), s);
	if (n < 0 || n > NM_SSID_MAX)
		return -1;
	memset(out, 0, sizeof(*out));
	out->len = (uint8_t)n;
	memcpy(out->bytes, tmp, (size_t)n);
	return 0;
}

static int get_str(char *const *tok, int n, const char *key, char *dst,
		   size_t cap, int required)
{
	const char *v = nmp_find(tok, n, 1, key, NULL);
	long l;

	dst[0] = '\0';
	if (!v)
		return required ? -1 : 0;
	l = nmp_decode(dst, cap, v);
	if (l < 0 || strlen(dst) != (size_t)l)
		return -1;
	return 0;
}

static int get_int(char *const *tok, int n, const char *key, int64_t min,
		   int64_t max, int64_t *out)
{
	const char *v = nmp_find(tok, n, 1, key, NULL);

	if (!v) {
		*out = 0;
		return 0;
	}
	return nmp_parse_i64(v, min, max, out);
}

static int get_bool(char *const *tok, int n, const char *key, int *out)
{
	const char *v = nmp_find(tok, n, 1, key, NULL);
	int b;

	if (!v) {
		*out = 0;
		return 0;
	}
	b = nmp_parse_bool(v);
	if (b < 0)
		return -1;
	*out = b;
	return 0;
}

int nm_parse_iface(char *const *tok, int n, struct nm_iface *o)
{
	char t[64];
	int64_t v;
	const char *s;

	memset(o, 0, sizeof(*o));
	if (n < 1 || strcmp(tok[0], "iface"))
		return -1;
	if (get_str(tok, n, "name", o->name, sizeof(o->name), 1) < 0 ||
	    !o->name[0])
		return -1;
	if (get_str(tok, n, "kind", t, sizeof(t), 1) < 0)
		return -1;
	o->kind = !strcmp(t, "wifi") ? NM_KIND_WIFI : NM_KIND_WIRED;
	if (get_str(tok, n, "state", t, sizeof(t), 1) < 0 ||
	    (o->state = nmp_state_num(t)) < 0)
		return -1;
	if (get_bool(tok, n, "carrier", &o->carrier) < 0 ||
	    get_bool(tok, n, "primary", &o->primary) < 0)
		return -1;
	if (nm_parse_mac(nmp_find(tok, n, 1, "mac", NULL) ?: "", o->mac) < 0 ||
	    nm_parse_ipv4(nmp_find(tok, n, 1, "addr", NULL) ?: "", &o->addr) <
		    0 ||
	    nm_parse_ipv4(nmp_find(tok, n, 1, "mask", NULL) ?: "",
			  &o->netmask) < 0 ||
	    nm_parse_ipv4(nmp_find(tok, n, 1, "gw", NULL) ?: "", &o->gateway) <
		    0)
		return -1;
	s = nmp_find(tok, n, 1, "dns", NULL);
	if (s && *s) {
		char list[96];
		char *p, *save = NULL;

		if (strlen(s) >= sizeof(list))
			return -1;
		strcpy(list, s);
		for (p = strtok_r(list, ",", &save); p;
		     p = strtok_r(NULL, ",", &save)) {
			if (o->ndns >= NM_DNS_MAX ||
			    nm_parse_ipv4(p, &o->dns[o->ndns]) < 0)
				return -1;
			o->ndns++;
		}
	}
	if (get_int(tok, n, "metric", 0, 1000000, &v) < 0)
		return -1;
	o->metric = (int)v;
	if (get_str(tok, n, "source", o->source, sizeof(o->source), 0) < 0)
		return -1;
	if (get_int(tok, n, "expires", 0, INT64_MAX, &v) < 0)
		return -1;
	o->lease_expires = v;
	s = nmp_find(tok, n, 1, "ssid", NULL);
	if (s && nm_parse_ssid(s, &o->ssid) < 0)
		return -1;
	if (nm_parse_mac(nmp_find(tok, n, 1, "bssid", NULL) ?: "", o->bssid) <
	    0)
		return -1;
	if (get_int(tok, n, "freq", 0, 100000, &v) < 0)
		return -1;
	o->freq = (int)v;
	if (get_int(tok, n, "signal", -200, 0, &v) < 0)
		return -1;
	o->signal = (int)v;
	if (get_str(tok, n, "security", o->security, sizeof(o->security), 0) <
	    0)
		return -1;
	return 0;
}

int nm_parse_radio(char *const *tok, int n, struct nm_status *st)
{
	char t[16];

	if (n < 1 || strcmp(tok[0], "radio"))
		return -1;
	if (get_str(tok, n, "wifi", t, sizeof(t), 1) < 0)
		return -1;
	if (!strcmp(t, "on"))
		st->radio = NM_RADIO_ON;
	else if (!strcmp(t, "hard"))
		st->radio = NM_RADIO_HARD_BLOCKED;
	else if (!strcmp(t, "off"))
		st->radio = NM_RADIO_OFF;
	else
		return -1;
	if (get_bool(tok, n, "airplane", &st->airplane) < 0 ||
	    get_bool(tok, n, "rfkill", &st->rfkill) < 0)
		return -1;
	if (get_str(tok, n, "primary", st->primary, sizeof(st->primary), 0) <
	    0)
		return -1;
	return 0;
}

int nm_parse_network(char *const *tok, int n, struct nm_network *o)
{
	int64_t v;

	memset(o, 0, sizeof(*o));
	if (n < 1 || strcmp(tok[0], "net"))
		return -1;
	if (get_str(tok, n, "iface", o->iface, sizeof(o->iface), 1) < 0 ||
	    nm_parse_ssid(nmp_find(tok, n, 1, "ssid", NULL), &o->ssid) < 0 ||
	    get_str(tok, n, "security", o->security, sizeof(o->security), 1) <
		    0)
		return -1;
	if (get_int(tok, n, "signal", -200, 0, &v) < 0)
		return -1;
	o->signal = (int)v;
	o->bars = nmp_signal_bars(o->signal);
	if (get_int(tok, n, "freq", 0, 100000, &v) < 0)
		return -1;
	o->freq = (int)v;
	if (nm_parse_mac(nmp_find(tok, n, 1, "bssid", NULL) ?: "", o->bssid) <
	    0)
		return -1;
	if (get_int(tok, n, "count", 0, 100000, &v) < 0)
		return -1;
	o->bss_count = (int)v;
	if (get_bool(tok, n, "known", &o->known) < 0 ||
	    get_bool(tok, n, "current", &o->current) < 0 ||
	    get_bool(tok, n, "autoconnect", &o->autoconnect) < 0)
		return -1;
	return 0;
}

int nm_parse_known(char *const *tok, int n, struct nm_known *o)
{
	int64_t v;

	memset(o, 0, sizeof(*o));
	if (n < 1 || strcmp(tok[0], "known"))
		return -1;
	if (nm_parse_ssid(nmp_find(tok, n, 1, "ssid", NULL), &o->ssid) < 0 ||
	    get_str(tok, n, "security", o->security, sizeof(o->security), 1) <
		    0)
		return -1;
	if (get_bool(tok, n, "autoconnect", &o->autoconnect) < 0 ||
	    get_bool(tok, n, "hidden", &o->hidden) < 0)
		return -1;
	if (get_int(tok, n, "priority", -1000, 1000, &v) < 0)
		return -1;
	o->priority = (int)v;
	if (get_int(tok, n, "last", 0, INT64_MAX, &v) < 0)
		return -1;
	o->last_connected = v;
	return 0;
}

int nm_parse_reply_head(const char *line, uint32_t tag, char *err,
			size_t errcap)
{
	char buf[512], *tok[6];
	uint64_t t;
	int n;

	if (errcap)
		err[0] = '\0';
	if (strlen(line) >= sizeof(buf))
		return -EPROTO;
	strcpy(buf, line);
	n = nmp_split(buf, tok, 6);
	if (n < 2 || nmp_parse_u64(tok[0], UINT32_MAX, &t) < 0 || t != tag)
		return -EPROTO;
	if (!strcmp(tok[1], "OK") && n == 2)
		return 0;
	if (!strcmp(tok[1], "ERR") && n >= 3) {
		int e = nmp_errnum(tok[2]);

		if (n >= 4 && errcap) {
			if (nmp_decode(err, errcap, tok[3]) < 0)
				err[0] = '\0';
			/* the message is for display: no control bytes */
			for (char *p = err; *p; p++)
				if ((unsigned char)*p < 0x20)
					*p = ' ';
		}
		return -(e ? e : EIO);
	}
	return -EPROTO;
}

int nm_parse_event(const char *payload, size_t len, struct nm_event *ev)
{
	char line[512], t[32], *tok[NMP_MAX_TOKENS];
	size_t pos = 0;
	int n;

	memset(ev, 0, sizeof(*ev));
	if (nmp_next_line(payload, len, &pos, line, sizeof(line)) < 0)
		return -1;
	n = nmp_split(line, tok, NMP_MAX_TOKENS);
	if (n < 3 || strcmp(tok[0], "0") || strcmp(tok[1], "EVENT"))
		return -1;
	/* shift so that tok[0] is the kind (the getters search from 1) */
	{
		char *const *k = tok + 2;
		int kn = n - 2;
		const char *kind = k[0];
		const char *s;

		if (get_str(k, kn, "iface", ev->iface, sizeof(ev->iface), 0) <
		    0)
			return -1;
		s = nmp_find(k, kn, 1, "ssid", NULL);
		if (s && nm_parse_ssid(s, &ev->ssid) < 0)
			return -1;
		if (!strcmp(kind, "state")) {
			ev->type = NM_EVENT_STATE;
			if (get_str(k, kn, "state", t, sizeof(t), 1) < 0 ||
			    (ev->state = nmp_state_num(t)) < 0)
				return -1;
		} else if (!strcmp(kind, "scan")) {
			ev->type = NM_EVENT_SCAN;
		} else if (!strcmp(kind, "failed")) {
			ev->type = NM_EVENT_FAILED;
			if (get_str(k, kn, "reason", t, sizeof(t), 1) < 0 ||
			    (ev->reason = nmp_fail_num(t)) < 0)
				return -1;
		} else if (!strcmp(kind, "radio")) {
			ev->type = NM_EVENT_RADIO;
			if (get_str(k, kn, "wifi", t, sizeof(t), 1) < 0)
				return -1;
			ev->radio = !strcmp(t, "on")   ? NM_RADIO_ON :
				    !strcmp(t, "hard") ? NM_RADIO_HARD_BLOCKED :
							 NM_RADIO_OFF;
			if (get_bool(k, kn, "airplane", &ev->airplane) < 0)
				return -1;
		} else if (!strcmp(kind, "known")) {
			ev->type = NM_EVENT_KNOWN;
		} else if (!strcmp(kind, "primary")) {
			ev->type = NM_EVENT_PRIMARY;
			memcpy(ev->primary, ev->iface, sizeof(ev->primary));
		} else if (!strcmp(kind, "ifaces")) {
			ev->type = NM_EVENT_IFACES;
		} else if (!strcmp(kind, "connected")) {
			ev->type = NM_EVENT_CONNECTED;
		} else {
			return -1; /* a newer daemon's event: skipped */
		}
	}
	return 0;
}

/* ---- events ------------------------------------------------------------------- */

NM_EXPORT int nm_event_fd(const nm_client *c)
{
	return c && c->events ? c->fd : -1;
}

NM_EXPORT int nm_event_read(nm_client *c, struct nm_event *ev)
{
	if (!c || !c->events || c->fd < 0)
		return -EINVAL;
	for (;;) {
		/* a whole frame buffered? */
		while (c->rlen >= 4) {
			uint32_t len = nmp_get_len(c->rbuf);
			int r;

			if (len == 0 || len > NMP_MSG_MAX)
				return -EPROTO;
			if (c->rlen < 4 + (size_t)len)
				break;
			r = nm_parse_event((const char *)c->rbuf + 4, len, ev);
			memmove(c->rbuf, c->rbuf + 4 + len,
				c->rlen - 4 - (size_t)len);
			c->rlen -= 4 + (size_t)len;
			if (r == 0)
				return 1;
			/* not an event (a late reply) or an unknown kind */
		}
		{
			ssize_t n = recv(c->fd, c->rbuf + c->rlen,
					 4 + NMP_MSG_MAX - c->rlen,
					 MSG_DONTWAIT);

			if (n < 0) {
				if (errno == EINTR)
					continue;
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					return 0;
				return -errno;
			}
			if (n == 0)
				return -ECONNRESET;
			c->rlen += (size_t)n;
		}
	}
}

/* ---- requests --------------------------------------------------------------------- */

typedef int (*line_fn)(char *const *tok, int n, void *ctx);

/* Run `fn' over every record line of a reply body. */
static int each_line(const char *body, size_t blen, line_fn fn, void *ctx)
{
	char line[1024], *tok[NMP_MAX_TOKENS];
	size_t pos = 0;
	long ll;

	while ((ll = nmp_next_line(body, blen, &pos, line, sizeof(line))) !=
	       -1) {
		int n;

		if (ll < 0)
			return -EPROTO;
		n = nmp_split(line, tok, NMP_MAX_TOKENS);
		if (n < 1)
			return -EPROTO;
		if (fn(tok, n, ctx) < 0)
			return -EPROTO;
	}
	return 0;
}

struct vec {
	void *items;
	size_t n, cap, size;
};

static void *vec_add(struct vec *v)
{
	if (v->n == v->cap) {
		size_t nc = v->cap ? v->cap * 2 : 8;
		void *p;

		if (nc > 4096)
			return NULL;
		p = realloc(v->items, nc * v->size);
		if (!p)
			return NULL;
		v->items = p;
		v->cap = nc;
	}
	return (char *)v->items + v->size * v->n++;
}

static int status_line(char *const *tok, int n, void *ctx)
{
	void **x = ctx;
	struct nm_status *st = x[0];
	struct vec *v = x[1];

	if (!strcmp(tok[0], "radio"))
		return nm_parse_radio(tok, n, st);
	if (!strcmp(tok[0], "iface")) {
		struct nm_iface *i = vec_add(v);

		if (!i)
			return -1;
		return nm_parse_iface(tok, n, i);
	}
	return 0; /* a newer daemon's record */
}

NM_EXPORT int nm_status(nm_client *c, struct nm_status *st)
{
	char buf[128], *body = NULL;
	struct nmp_msg m;
	struct vec v = { .size = sizeof(struct nm_iface) };
	void *ctx[2] = { st, &v };
	size_t blen = 0;
	int r;

	memset(st, 0, sizeof(*st));
	req_begin(c, &m, buf, sizeof(buf), "STATUS");
	r = call(c, &m, &body, &blen);
	if (r < 0)
		return r;
	r = each_line(body, blen, status_line, ctx);
	free(body);
	if (r < 0) {
		free(v.items);
		memset(st, 0, sizeof(*st));
		return r;
	}
	st->ifaces = v.items;
	st->n_ifaces = v.n;
	for (size_t i = 0; i < v.n; i++)
		if (st->ifaces[i].kind == NM_KIND_WIFI)
			st->wifi_present = 1;
	return 0;
}

NM_EXPORT void nm_status_free(struct nm_status *st)
{
	if (!st)
		return;
	free(st->ifaces);
	st->ifaces = NULL;
	st->n_ifaces = 0;
}

static void kv_iface(struct nmp_msg *m, const char *iface)
{
	if (iface && *iface)
		nmp_msg_kv(m, "iface", iface);
}

static int simple(nm_client *c, struct nmp_msg *m)
{
	return call(c, m, NULL, NULL);
}

NM_EXPORT int nm_wifi_scan(nm_client *c, const char *iface)
{
	char buf[128];
	struct nmp_msg m;

	req_begin(c, &m, buf, sizeof(buf), "SCAN");
	kv_iface(&m, iface);
	return simple(c, &m);
}

static int net_line(char *const *tok, int n, void *ctx)
{
	struct vec *v = ctx;
	struct nm_network *o;

	if (strcmp(tok[0], "net"))
		return 0;
	o = vec_add(v);
	if (!o)
		return -1;
	return nm_parse_network(tok, n, o);
}

NM_EXPORT int nm_wifi_networks(nm_client *c, const char *iface,
			       struct nm_network **list)
{
	char buf[128], *body = NULL;
	struct nmp_msg m;
	struct vec v = { .size = sizeof(struct nm_network) };
	size_t blen = 0;
	int r;

	*list = NULL;
	req_begin(c, &m, buf, sizeof(buf), "NETWORKS");
	kv_iface(&m, iface);
	r = call(c, &m, &body, &blen);
	if (r < 0)
		return r;
	r = each_line(body, blen, net_line, &v);
	free(body);
	if (r < 0) {
		free(v.items);
		return r;
	}
	*list = v.items;
	return (int)v.n;
}

NM_EXPORT int nm_wifi_connect(nm_client *c, const struct nm_connect_params *p)
{
	char buf[NMP_REQ_MAX];
	struct nmp_msg m;
	int r;

	if (!p || !p->ssid || p->ssid_len < 1 || p->ssid_len > NM_SSID_MAX)
		return -EINVAL;
	if (p->password && p->password_len > 128)
		return -EINVAL;
	req_begin(c, &m, buf, sizeof(buf), "CONNECT");
	nmp_msg_kv_bytes(&m, "ssid", p->ssid, p->ssid_len);
	if (p->password)
		nmp_msg_kv_bytes(&m, "password", p->password, p->password_len);
	if (p->security)
		nmp_msg_kv(&m, "security", p->security);
	if (p->hidden)
		nmp_msg_kv_u64(&m, "hidden", 1);
	if (p->autoconnect == 0 || p->autoconnect == 1)
		nmp_msg_kv_u64(&m, "autoconnect", (uint64_t)p->autoconnect);
	kv_iface(&m, p->iface);
	r = simple(c, &m);
	wipe(buf, sizeof(buf));
	return r;
}

NM_EXPORT int nm_wifi_disconnect(nm_client *c, const char *iface)
{
	char buf[128];
	struct nmp_msg m;

	req_begin(c, &m, buf, sizeof(buf), "DISCONNECT");
	kv_iface(&m, iface);
	return simple(c, &m);
}

static int onoff(nm_client *c, const char *verb, int on)
{
	char buf[128];
	struct nmp_msg m;

	req_begin(c, &m, buf, sizeof(buf), verb);
	nmp_msg_kv_u64(&m, "on", on ? 1 : 0);
	return simple(c, &m);
}

NM_EXPORT int nm_wifi_radio(nm_client *c, int on)
{
	return onoff(c, "RADIO", on);
}

NM_EXPORT int nm_airplane(nm_client *c, int on)
{
	return onoff(c, "AIRPLANE", on);
}

static int known_line(char *const *tok, int n, void *ctx)
{
	struct vec *v = ctx;
	struct nm_known *o;

	if (strcmp(tok[0], "known"))
		return 0;
	o = vec_add(v);
	if (!o)
		return -1;
	return nm_parse_known(tok, n, o);
}

NM_EXPORT int nm_known_list(nm_client *c, struct nm_known **list)
{
	char buf[128], *body = NULL;
	struct nmp_msg m;
	struct vec v = { .size = sizeof(struct nm_known) };
	size_t blen = 0;
	int r;

	*list = NULL;
	req_begin(c, &m, buf, sizeof(buf), "KNOWN");
	r = call(c, &m, &body, &blen);
	if (r < 0)
		return r;
	r = each_line(body, blen, known_line, &v);
	free(body);
	if (r < 0) {
		free(v.items);
		return r;
	}
	*list = v.items;
	return (int)v.n;
}

static int ssid_req(nm_client *c, const char *verb, const uint8_t *ssid,
		    size_t len, const char *key, int64_t val, int with_val)
{
	char buf[512];
	struct nmp_msg m;

	if (!ssid || len < 1 || len > NM_SSID_MAX)
		return -EINVAL;
	req_begin(c, &m, buf, sizeof(buf), verb);
	nmp_msg_kv_bytes(&m, "ssid", ssid, len);
	if (with_val)
		nmp_msg_kv_i64(&m, key, val);
	return simple(c, &m);
}

NM_EXPORT int nm_known_forget(nm_client *c, const uint8_t *ssid, size_t len)
{
	return ssid_req(c, "FORGET", ssid, len, NULL, 0, 0);
}

NM_EXPORT int nm_known_autoconnect(nm_client *c, const uint8_t *ssid,
				   size_t len, int on)
{
	return ssid_req(c, "AUTOCONNECT", ssid, len, "on", on ? 1 : 0, 1);
}

NM_EXPORT int nm_known_priority(nm_client *c, const uint8_t *ssid, size_t len,
				int priority)
{
	if (priority < -1000 || priority > 1000)
		return -ERANGE;
	return ssid_req(c, "PRIORITY", ssid, len, "value", priority, 1);
}

/* ---- helpers ------------------------------------------------------------------------- */

NM_EXPORT void nm_free(void *p)
{
	free(p);
}

/* Length of the valid UTF-8 sequence at s (n bytes left), 0 if invalid. */
static size_t utf8_len(const uint8_t *s, size_t n)
{
	uint32_t cp;
	size_t len;

	if (s[0] < 0x80)
		return 1;
	if (s[0] >= 0xc2 && s[0] <= 0xdf)
		len = 2, cp = s[0] & 0x1f;
	else if (s[0] >= 0xe0 && s[0] <= 0xef)
		len = 3, cp = s[0] & 0x0f;
	else if (s[0] >= 0xf0 && s[0] <= 0xf4)
		len = 4, cp = s[0] & 0x07;
	else
		return 0;
	if (len > n)
		return 0;
	for (size_t i = 1; i < len; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return 0;
		cp = cp << 6 | (s[i] & 0x3f);
	}
	if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
	    cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
		return 0;
	/* the C1 controls U+0080..U+009F are escaped too */
	if (len == 2 && cp < 0xa0)
		return 0;
	return len;
}

NM_EXPORT char *nm_ssid_display(const struct nm_ssid *s, char *buf, size_t cap)
{
	size_t o = 0, n = s ? s->len : 0;

	if (!cap)
		return buf;
	if (n > NM_SSID_MAX)
		n = NM_SSID_MAX;
	for (size_t i = 0; i < n;) {
		size_t l = utf8_len(s->bytes + i, n - i);

		if (l == 1 && (s->bytes[i] < 0x20 || s->bytes[i] == 0x7f ||
			       s->bytes[i] == '\\'))
			l = 0;
		if (l) {
			if (o + l >= cap)
				break;
			memcpy(buf + o, s->bytes + i, l);
			o += l;
			i += l;
		} else {
			if (o + 4 >= cap)
				break;
			snprintf(buf + o, cap - o, "\\x%02x", s->bytes[i]);
			o += 4;
			i++;
		}
	}
	buf[o] = '\0';
	return buf;
}

NM_EXPORT int nm_signal_bars(int dbm)
{
	return nmp_signal_bars(dbm);
}

NM_EXPORT int nm_signal_percent(int dbm)
{
	return nmp_signal_percent(dbm);
}

NM_EXPORT const char *nm_state_name(int state)
{
	return nmp_state_name(state);
}

NM_EXPORT const char *nm_fail_name(int reason)
{
	return nmp_fail_name(reason);
}
