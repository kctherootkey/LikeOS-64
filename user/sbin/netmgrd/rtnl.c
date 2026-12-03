/*
 * netmgrd: rtnetlink (the interfaces: link dumps, link and address events)
 * and the nl80211 question "is this interface wireless?" over generic
 * netlink.
 *
 * The event socket is non-blocking and joined to RTMGRP_LINK and
 * RTMGRP_IPV4_IFADDR.  When the kernel reports an overrun (ENOBUFS) the
 * whole link table is dumped again.  Dumps and nl80211 queries use a
 * socket of their own, synchronously with a deadline.
 *
 * A dump is read whole first and only then applied: applying an interface
 * may ask nl80211 (wireless detection, the interface type) on a socket of
 * its own, and nothing of the table may be lost to that.
 *
 * Wireless detection: an interface the nl80211 family knows
 * (NL80211_CMD_GET_INTERFACE for its index succeeds) is a Wi-Fi interface.
 * Without nl80211 (no wireless core in the kernel yet) the name decides:
 * "wlan*" and "wl*" are wireless, until nl80211 can answer (iface.c asks
 * again then); the interface type (station, access point,
 * monitor ...) is asked again on every link event of a Wi-Fi interface
 * (unmanaged.c: a supplicant only runs on a station).
 *
 * Every message is length-checked before any field is read.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <linux/genetlink.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "netmgrd.h"

/* nl80211 numbers this file needs (the nl80211 interface is stable). */
#define NL80211_CMD_GET_INTERFACE 5
#define NL80211_CMD_NEW_INTERFACE 7
#define NL80211_ATTR_IFINDEX 3
#define NL80211_ATTR_IFTYPE 5

static struct watch g_rtnl = { .fd = -1 };
static uint32_t g_seq = 1;
static int g_nl80211_family = -1;
static uint64_t g_nl80211_next_try;

/* ---- attribute walking --------------------------------------------------------- */

struct attr {
	uint16_t type;
	const uint8_t *data;
	size_t len;
};

/* The next attribute in [p, end); 0 at the end, -1 when malformed. */
static int next_attr(const uint8_t **p, const uint8_t *end, struct attr *a)
{
	uint16_t len, type;

	if (*p >= end)
		return 0;
	if ((size_t)(end - *p) < 4)
		return -1;
	memcpy(&len, *p, 2);
	memcpy(&type, *p + 2, 2);
	if (len < 4 || len > (size_t)(end - *p))
		return -1;
	a->type = type & 0x3fff; /* without NLA_F_NESTED/NET_BYTEORDER */
	a->data = *p + 4;
	a->len = len - 4u;
	len = (uint16_t)((len + 3u) & ~3u);
	if (len > (size_t)(end - *p))
		*p = end;
	else
		*p += len;
	return 1;
}

int rtnl_parse_link(const void *msg, size_t len, struct link_info *li)
{
	const uint8_t *b = msg, *p, *end;
	struct nlmsghdr h;
	struct ifinfomsg ifi;
	struct attr a;
	int r;

	memset(li, 0, sizeof(*li));
	li->carrier = -1;
	li->operstate = -1;
	if (len < sizeof(h))
		return -1;
	memcpy(&h, b, sizeof(h));
	if (h.nlmsg_len < sizeof(h) + sizeof(ifi) || h.nlmsg_len > len)
		return -1;
	if (h.nlmsg_type != RTM_NEWLINK && h.nlmsg_type != RTM_DELLINK)
		return -1;
	memcpy(&ifi, b + NLMSG_HDRLEN, sizeof(ifi));
	if (ifi.ifi_index <= 0)
		return -1;
	li->ifindex = ifi.ifi_index;
	li->flags = ifi.ifi_flags;
	li->type = ifi.ifi_type;
	p = b + NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(ifi));
	end = b + h.nlmsg_len;
	if (p > end)
		return -1;
	while ((r = next_attr(&p, end, &a)) > 0) {
		switch (a.type) {
		case IFLA_IFNAME: {
			size_t n = strnlen((const char *)a.data, a.len);

			if (n == 0 || n >= sizeof(li->name))
				return -1;
			memcpy(li->name, a.data, n);
			li->name[n] = '\0';
			for (size_t k = 0; k < n; k++)
				if ((unsigned char)li->name[k] <= 0x20 ||
				    li->name[k] == '/' ||
				    (unsigned char)li->name[k] >= 0x7f)
					return -1;
			break;
		}
		case IFLA_ADDRESS:
			if (a.len == 6) {
				memcpy(li->mac, a.data, 6);
				li->have_mac = 1;
			}
			break;
		case IFLA_CARRIER:
			if (a.len >= 1)
				li->carrier = a.data[0] ? 1 : 0;
			break;
		case IFLA_OPERSTATE:
			if (a.len >= 1)
				li->operstate = a.data[0];
			break;
		case IFLA_MTU:
			if (a.len == 4) {
				uint32_t m;

				memcpy(&m, a.data, 4);
				li->mtu = m > 65535 ? 65535 : (int)m;
			}
			break;
		default:
			break;
		}
	}
	if (r < 0)
		return -1;
	return 0;
}

/* ---- the event socket ------------------------------------------------------------- */

static void handle_msgs(const uint8_t *buf, size_t n)
{
	size_t off = 0;

	while (off + sizeof(struct nlmsghdr) <= n) {
		struct nlmsghdr h;

		memcpy(&h, buf + off, sizeof(h));
		if (h.nlmsg_len < sizeof(h) || h.nlmsg_len > n - off)
			return;
		switch (h.nlmsg_type) {
		case RTM_NEWLINK:
		case RTM_DELLINK: {
			struct link_info li;

			if (rtnl_parse_link(buf + off, h.nlmsg_len, &li) < 0)
				break;
			if (h.nlmsg_type == RTM_DELLINK)
				iface_link_removed(li.ifindex);
			else
				iface_link_update(&li);
			break;
		}
		case RTM_NEWADDR:
		case RTM_DELADDR:
			if (h.nlmsg_len >= NLMSG_HDRLEN + sizeof(struct ifaddrmsg)) {
				struct ifaddrmsg ifa;

				memcpy(&ifa, buf + off + NLMSG_HDRLEN,
				       sizeof(ifa));
				if (ifa.ifa_family == AF_INET)
					iface_addr_changed((int)ifa.ifa_index);
			}
			break;
		default:
			break;
		}
		off += NLMSG_ALIGN(h.nlmsg_len);
	}
}

static void rtnl_readable(struct watch *w, uint32_t ev)
{
	static uint8_t buf[16384];

	(void)ev;
	for (int k = 0; k < 64; k++) {
		ssize_t n = recv(w->fd, buf, sizeof(buf), MSG_DONTWAIT);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS) {
				log_info("link events overran; reading the "
					 "table again");
				rtnl_dump();
				continue;
			}
			return;
		}
		if (n == 0)
			return;
		handle_msgs(buf, (size_t)n);
	}
}

int rtnl_open(void)
{
	struct sockaddr_nl sa;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
			NETLINK_ROUTE);

	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	{
		int sz = 256 * 1024;

		(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	}
	g_rtnl.fd = fd;
	g_rtnl.fn = rtnl_readable;
	if (ev_add(&g_rtnl, 0x001 /* EPOLLIN */) < 0) {
		close(fd);
		g_rtnl.fd = -1;
		return -EIO;
	}
	return 0;
}

void rtnl_close(void)
{
	if (g_rtnl.fd >= 0) {
		ev_del(&g_rtnl);
		close(g_rtnl.fd);
		g_rtnl.fd = -1;
	}
}

/* A synchronous request on a fresh socket: every reply message is passed
 * to `fn' until NLMSG_DONE/an error (or, for a non-dump, the first
 * reply).  Returns 0, the netlink error (negative) or -ETIMEDOUT. */
typedef void (*reply_fn)(const uint8_t *msg, size_t len, void *ctx);

#define NL_REPLY_BUF 32768

static int nl_request(int proto, const void *req, size_t rlen, int dump,
		      reply_fn fn, void *ctx)
{
	uint64_t deadline = now_ms() + 2000;
	int fd, result = -ETIMEDOUT;
	/* every request its own buffer: what `fn' does may make another
	 * request before this one has walked all it received */
	uint8_t *buf = malloc(NL_REPLY_BUF);

	if (!buf)
		return -ENOMEM;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
		    proto);
	if (fd < 0) {
		result = -errno;
		free(buf);
		return result;
	}
	if (send(fd, req, rlen, 0) < 0) {
		result = -errno;
		goto out;
	}
	for (int rounds = 0; rounds < 1024; rounds++) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		uint64_t now = now_ms();
		ssize_t n;
		size_t off = 0;

		if (now >= deadline)
			break;
		if (poll(&p, 1, (int)(deadline - now)) <= 0)
			continue;
		n = recv(fd, buf, NL_REPLY_BUF, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			result = -errno;
			break;
		}
		while (off + sizeof(struct nlmsghdr) <= (size_t)n) {
			struct nlmsghdr h;

			memcpy(&h, buf + off, sizeof(h));
			if (h.nlmsg_len < sizeof(h) ||
			    h.nlmsg_len > (size_t)n - off)
				break;
			if (h.nlmsg_type == NLMSG_DONE) {
				result = 0;
				goto out;
			}
			if (h.nlmsg_type == NLMSG_ERROR) {
				int e = -EPROTO;

				if (h.nlmsg_len >= NLMSG_HDRLEN + sizeof(int))
					memcpy(&e, buf + off + NLMSG_HDRLEN,
					       sizeof(e));
				result = e > 0 ? -e : e;
				goto out;
			}
			fn(buf + off, h.nlmsg_len, ctx);
			if (!dump) {
				result = 0;
				goto out;
			}
			off += NLMSG_ALIGN(h.nlmsg_len);
		}
	}
out:
	close(fd);
	free(buf);
	return result;
}

/* The links of a dump, collected while it is read. */
struct dump_links {
	struct link_info *v;
	size_t n, cap;
	int oom;
};

#define DUMP_LINKS_MAX 4096

static void dump_reply(const uint8_t *msg, size_t len, void *ctx)
{
	struct dump_links *d = ctx;
	struct nlmsghdr h;
	struct link_info li;

	if (len < sizeof(h))
		return;
	memcpy(&h, msg, sizeof(h));
	if (h.nlmsg_type != RTM_NEWLINK ||
	    rtnl_parse_link(msg, len, &li) < 0)
		return;
	if (d->n == d->cap) {
		size_t nc = d->cap ? d->cap * 2 : 16;
		struct link_info *v;

		if (nc > DUMP_LINKS_MAX ||
		    !(v = realloc(d->v, nc * sizeof(*v)))) {
			d->oom = 1;
			return;
		}
		d->v = v;
		d->cap = nc;
	}
	d->v[d->n++] = li;
}

int rtnl_dump(void)
{
	struct {
		struct nlmsghdr h;
		struct ifinfomsg i;
	} req;
	struct dump_links d = { NULL, 0, 0, 0 };
	int r;

	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_GETLINK;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.h.nlmsg_seq = g_seq++;
	req.i.ifi_family = AF_UNSPEC;
	r = nl_request(NETLINK_ROUTE, &req, sizeof(req), 1, dump_reply, &d);
	if (r == 0 && d.oom)
		r = -ENOMEM; /* a partial table would drop interfaces */
	if (r < 0) {
		log_warn("reading the interface table failed: %s",
			 strerror(-r));
		free(d.v);
		return r;
	}
	/* applied only now: iface_link_update() may ask nl80211 */
	iface_dump_begin();
	for (size_t k = 0; k < d.n; k++)
		iface_link_update(&d.v[k]);
	iface_dump_end();
	free(d.v);
	return 0;
}

/* ---- nl80211 --------------------------------------------------------------------------- */

static void family_reply(const uint8_t *msg, size_t len, void *ctx)
{
	int *id = ctx;
	const uint8_t *p, *end;
	struct attr a;

	if (len < NLMSG_HDRLEN + GENL_HDRLEN)
		return;
	p = msg + NLMSG_HDRLEN + GENL_HDRLEN;
	end = msg + len;
	while (next_attr(&p, end, &a) > 0)
		if (a.type == CTRL_ATTR_FAMILY_ID && a.len >= 2) {
			uint16_t v;

			memcpy(&v, a.data, 2);
			*id = v;
		}
}

static int resolve_nl80211(void)
{
	struct {
		struct nlmsghdr h;
		struct genlmsghdr g;
		uint8_t attr[4 + 8];
	} req;
	int id = -1;
	uint16_t alen = 4 + 8; /* "nl80211\0" */

	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = GENL_ID_CTRL;
	req.h.nlmsg_flags = NLM_F_REQUEST;
	req.h.nlmsg_seq = g_seq++;
	req.g.cmd = CTRL_CMD_GETFAMILY;
	req.g.version = 1;
	{
		uint16_t t = CTRL_ATTR_FAMILY_NAME;

		memcpy(req.attr, &alen, 2);
		memcpy(req.attr + 2, &t, 2);
		memcpy(req.attr + 4, "nl80211", 8);
	}
	if (nl_request(NETLINK_GENERIC, &req, sizeof(req), 0, family_reply,
		       &id) < 0)
		return -1;
	return id;
}

struct iface_answer {
	int yes;
	int iftype; /* -1: not in the answer */
};

static void iface_reply(const uint8_t *msg, size_t len, void *ctx)
{
	struct iface_answer *ans = ctx;
	struct genlmsghdr g;
	const uint8_t *p, *end;
	struct attr a;

	if (len < NLMSG_HDRLEN + GENL_HDRLEN)
		return;
	memcpy(&g, msg + NLMSG_HDRLEN, sizeof(g));
	if (g.cmd != NL80211_CMD_NEW_INTERFACE)
		return;
	ans->yes = 1;
	p = msg + NLMSG_HDRLEN + GENL_HDRLEN;
	end = msg + len;
	while (next_attr(&p, end, &a) > 0) {
		uint32_t v;

		if (a.type != NL80211_ATTR_IFTYPE || a.len < 4)
			continue;
		memcpy(&v, a.data, 4);
		ans->iftype = v > 64 ? -1 : (int)v;
	}
}

static int nl80211_query(int ifindex, int *iftype)
{
	struct {
		struct nlmsghdr h;
		struct genlmsghdr g;
		uint8_t attr[8];
	} req;
	struct iface_answer ans = { .yes = 0, .iftype = -1 };
	int r;

	*iftype = -1;
	if (g_nl80211_family < 0) {
		uint64_t now = now_ms();

		if (now < g_nl80211_next_try)
			return -1;
		g_nl80211_family = resolve_nl80211();
		if (g_nl80211_family < 0) {
			g_nl80211_next_try = now + 5000;
			return -1;
		}
	}
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = (uint16_t)g_nl80211_family;
	req.h.nlmsg_flags = NLM_F_REQUEST;
	req.h.nlmsg_seq = g_seq++;
	req.g.cmd = NL80211_CMD_GET_INTERFACE;
	req.g.version = 0;
	{
		uint16_t al = 8, t = NL80211_ATTR_IFINDEX;
		uint32_t v = (uint32_t)ifindex;

		memcpy(req.attr, &al, 2);
		memcpy(req.attr + 2, &t, 2);
		memcpy(req.attr + 4, &v, 4);
	}
	r = nl_request(NETLINK_GENERIC, &req, sizeof(req), 0, iface_reply,
		       &ans);
	if (r == 0) {
		*iftype = ans.iftype;
		return ans.yes;
	}
	if (r == -ENODEV || r == -EINVAL || r == -EOPNOTSUPP)
		return 0;
	return -1;
}

int nl80211_is_wireless(int ifindex)
{
	int iftype;

	return nl80211_query(ifindex, &iftype);
}

int nl80211_wifi_iftype(int ifindex)
{
	int iftype;

	if (nl80211_query(ifindex, &iftype) != 1)
		return -1;
	return iftype;
}
