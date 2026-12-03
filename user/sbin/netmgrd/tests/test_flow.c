/*
 * netmgrd host flow tests: the daemon's own interface table, rtnetlink,
 * Wi-Fi, DHCP, client and request code (iface.c, rtnl.c, wifi.c,
 * dhcpio.c, dhcp.c, clients.c, requests.c, ...) run against a scripted
 * kernel and a scripted supplicant, on a virtual clock.
 *
 * What is faked (here): the netlink sockets (an interface table that
 * answers link dumps and nl80211 questions and sends link and address
 * events), the supplicant's control sockets and process (fork, kill, the
 * exit status), the DHCP packet socket with a DHCP server behind the
 * cable, the address ioctls (netcfg_*), the radio switches and the files.
 * The client socket is real: a desktop client subscribes over it, and
 * what it is told -- the events, and the STATUS / NETWORKS answers parsed
 * with libnetmgr's own parsers -- is what the tests check.
 *
 * Flows: a boot with the cable in (the address set by the kernel's own
 * DHCP) and the cable pulled afterwards; a boot without the cable, the
 * cable plugged and pulled; a link table read again after an event
 * overrun; an interface whose kind only nl80211 can tell; connection
 * attempts that fail (the supplicant stuck and restarted, a wrong
 * password, an association that keeps failing, refusals).
 *
 *   test_flow <scratch-dir>
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <arpa/inet.h>
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/if.h>
#include <linux/if_arp.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "netmgrd.h"
#include "nm_internal.h"

static int g_fail, g_checks;

#define CHECK(c)                                                         \
	do {                                                             \
		g_checks++;                                              \
		if (!(c)) {                                              \
			g_fail++;                                        \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #c);                           \
		}                                                        \
	} while (0)

/* ======================================================================
 * The virtual clock and the event loop's parts (main.c's, here)
 * ====================================================================== */

static uint64_t g_clock = 1000000;

uint64_t tnow(void)
{
	return g_clock;
}

int g_test_mode = 1;
static int g_policy_due;

#define MAX_WATCHES 256
static struct watch *g_watches[MAX_WATCHES];

int ev_add(struct watch *w, uint32_t events)
{
	for (int k = 0; k < MAX_WATCHES; k++)
		if (!g_watches[k]) {
			g_watches[k] = w;
			w->events = events;
			w->added = 1;
			return 0;
		}
	return -ENOSPC;
}

void ev_mod(struct watch *w, uint32_t events)
{
	w->events = events;
}

void ev_del(struct watch *w)
{
	for (int k = 0; k < MAX_WATCHES; k++)
		if (g_watches[k] == w)
			g_watches[k] = NULL;
	w->added = 0;
}

void schedule_policy(void)
{
	g_policy_due = 1;
}

static void *g_deferred[1024];
static int g_ndeferred;

void defer_free(void *p)
{
	if (p && g_ndeferred < 1024)
		g_deferred[g_ndeferred++] = p;
}

static void run_deferred(void)
{
	for (int k = 0; k < g_ndeferred; k++)
		free(g_deferred[k]);
	g_ndeferred = 0;
}

/* ======================================================================
 * The scripted kernel: interfaces
 * ====================================================================== */

struct kdev {
	int ifindex;
	char name[16];
	unsigned flags;
	int carrier;
	int wireless;
	int iftype; /* nl80211 */
	uint8_t mac[6];
	uint32_t addr, mask; /* host order */
	uint32_t kdns, kgw; /* the kernel's own lease */
	int up_requests; /* netcfg_up() calls */
};

#define MAX_KDEV 8
static struct kdev K[MAX_KDEV];
static int g_nk;
static int g_nl80211_registered;
static int g_routes_added, g_routes_removed;

static struct kdev *kdev_name(const char *name)
{
	for (int k = 0; k < g_nk; k++)
		if (!strcmp(K[k].name, name))
			return &K[k];
	return NULL;
}

static struct kdev *kdev_index(int ifindex)
{
	for (int k = 0; k < g_nk; k++)
		if (K[k].ifindex == ifindex)
			return &K[k];
	return NULL;
}

static struct kdev *kdev_add(int ifindex, const char *name, int wireless)
{
	struct kdev *d = &K[g_nk++];

	memset(d, 0, sizeof(*d));
	d->ifindex = ifindex;
	snprintf(d->name, sizeof(d->name), "%s", name);
	d->wireless = wireless;
	d->iftype = 2; /* station */
	d->mac[0] = 0x02;
	d->mac[5] = (uint8_t)ifindex;
	if (!strcmp(name, "lo"))
		d->flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
	return d;
}

static void kdev_reset(void)
{
	memset(K, 0, sizeof(K));
	g_nk = 0;
	g_nl80211_registered = 1;
	g_routes_added = g_routes_removed = 0;
}

/* ======================================================================
 * Fake sockets
 * ====================================================================== */

struct dgram {
	struct dgram *next;
	size_t len;
	uint8_t data[];
};

enum fs_kind {
	FS_NL_ROUTE,
	FS_NL_GENERIC,
	FS_UNIX_DGRAM,
	FS_PACKET,
	FS_INET,
};

struct fsock {
	int used;
	enum fs_kind kind;
	int groups; /* netlink: the event socket */
	char local[108], peer[108];
	int connected; /* to the supplicant */
	int mon; /* ATTACHed */
	int ifindex; /* packet socket */
	struct dgram *head, *tail;
};

#define FD_BASE 5000
#define MAX_FSOCK 128
static struct fsock S[MAX_FSOCK];
static int g_ev_fd = -1; /* rtnetlink event socket */
static int g_ev_enobufs; /* report an overrun at the next read */

static struct fsock *fs(int fd)
{
	if (fd < FD_BASE || fd >= FD_BASE + MAX_FSOCK || !S[fd - FD_BASE].used)
		return NULL;
	return &S[fd - FD_BASE];
}

static void fs_push(struct fsock *s, const void *data, size_t len)
{
	struct dgram *d = malloc(sizeof(*d) + len + 1);

	if (!d)
		abort();
	d->next = NULL;
	d->len = len;
	memcpy(d->data, data, len);
	if (s->tail)
		s->tail->next = d;
	else
		s->head = d;
	s->tail = d;
}

static void fs_flush(struct fsock *s)
{
	while (s->head) {
		struct dgram *d = s->head;

		s->head = d->next;
		free(d);
	}
	s->tail = NULL;
}

int fk_socket(int domain, int type, int proto)
{
	type &= ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
	for (int k = 0; k < MAX_FSOCK; k++) {
		struct fsock *s = &S[k];

		if (s->used)
			continue;
		memset(s, 0, sizeof(*s));
		s->used = 1;
		if (domain == AF_NETLINK)
			s->kind = proto == NETLINK_ROUTE ? FS_NL_ROUTE :
							   FS_NL_GENERIC;
		else if (domain == AF_UNIX && type == SOCK_DGRAM)
			s->kind = FS_UNIX_DGRAM;
		else if (domain == AF_PACKET)
			s->kind = FS_PACKET;
		else
			s->kind = FS_INET;
		return FD_BASE + k;
	}
	errno = EMFILE;
	return -1;
}

int fk_close(int fd)
{
	struct fsock *s = fs(fd);

	if (!s) {
		errno = EBADF;
		return -1;
	}
	fs_flush(s);
	s->used = 0;
	if (fd == g_ev_fd)
		g_ev_fd = -1;
	return 0;
}

int fk_setsockopt(int fd, int level, int name, const void *v, socklen_t l)
{
	(void)level;
	(void)name;
	(void)v;
	(void)l;
	return fs(fd) ? 0 : -1;
}

int fk_bind(int fd, const struct sockaddr *sa, socklen_t len)
{
	struct fsock *s = fs(fd);

	(void)len;
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (s->kind == FS_NL_ROUTE) {
		const struct sockaddr_nl *nl = (const void *)sa;

		s->groups = (int)nl->nl_groups;
		if (s->groups)
			g_ev_fd = fd;
	} else if (s->kind == FS_UNIX_DGRAM) {
		const struct sockaddr_un *u = (const void *)sa;

		snprintf(s->local, sizeof(s->local), "%s", u->sun_path);
	} else if (s->kind == FS_PACKET) {
		const struct sockaddr_ll *ll = (const void *)sa;

		s->ifindex = ll->sll_ifindex;
	}
	return 0;
}

int fk_unlink(const char *path)
{
	(void)path;
	return 0; /* nothing of the machine's files is touched */
}

int fk_fcntl(int fd, int cmd, ...)
{
	(void)fd;
	(void)cmd;
	return 0;
}

/* ======================================================================
 * The scripted kernel: netlink
 * ====================================================================== */

struct nlbuf {
	uint8_t b[16384];
	size_t len;
};

static void *nb_put(struct nlbuf *nb, size_t len)
{
	void *p = nb->b + nb->len;

	if (nb->len + NLMSG_ALIGN(len) > sizeof(nb->b))
		abort();
	memset(p, 0, NLMSG_ALIGN(len));
	nb->len += NLMSG_ALIGN(len);
	return p;
}

static void nb_attr(struct nlbuf *nb, uint16_t type, const void *data,
		    size_t len)
{
	struct nlattr *a = nb_put(nb, NLA_HDRLEN + len);

	a->nla_len = (uint16_t)(NLA_HDRLEN + len);
	a->nla_type = type;
	if (len)
		memcpy((uint8_t *)a + NLA_HDRLEN, data, len);
}

static void nb_u32(struct nlbuf *nb, uint16_t type, uint32_t v)
{
	nb_attr(nb, type, &v, 4);
}

static void nb_u8(struct nlbuf *nb, uint16_t type, uint8_t v)
{
	nb_attr(nb, type, &v, 1);
}

/* Start a message; nb_end() fills in its length. */
static size_t nb_begin(struct nlbuf *nb, uint16_t type, uint16_t flags,
		       uint32_t seq)
{
	size_t at = nb->len;
	struct nlmsghdr *h = nb_put(nb, NLMSG_HDRLEN);

	h->nlmsg_type = type;
	h->nlmsg_flags = flags;
	h->nlmsg_seq = seq;
	return at;
}

static void nb_end(struct nlbuf *nb, size_t at)
{
	struct nlmsghdr *h = (void *)(nb->b + at);

	h->nlmsg_len = (uint32_t)(nb->len - at);
}

/* One link message, about as big as the kernel's (statistics and all). */
static void nb_link(struct nlbuf *nb, uint16_t type, const struct kdev *d,
		    uint32_t seq, uint16_t flags)
{
	size_t at = nb_begin(nb, type, flags, seq);
	struct ifinfomsg *ifi = nb_put(nb, sizeof(*ifi));
	int lo = !strcmp(d->name, "lo");
	unsigned fl = d->flags;
	static const uint8_t stats[23 * 8];

	if (d->carrier)
		fl |= IFF_RUNNING | IFF_LOWER_UP;
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_type = lo ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
	ifi->ifi_index = d->ifindex;
	ifi->ifi_flags = fl;
	nb_attr(nb, IFLA_IFNAME, d->name, strlen(d->name) + 1);
	nb_u32(nb, IFLA_TXQLEN, 1000);
	nb_u8(nb, IFLA_OPERSTATE,
	      lo ? IF_OPER_UNKNOWN :
		   ((d->flags & IFF_UP) && d->carrier ? IF_OPER_UP :
							 IF_OPER_DOWN));
	nb_u32(nb, IFLA_MTU, lo ? 65536 : 1500);
	nb_u8(nb, IFLA_CARRIER, d->carrier ? 1 : 0);
	nb_attr(nb, IFLA_QDISC, "pfifo_fast", 11);
	nb_attr(nb, IFLA_ADDRESS, d->mac, 6);
	nb_attr(nb, IFLA_BROADCAST, "\xff\xff\xff\xff\xff\xff", 6);
	nb_attr(nb, IFLA_STATS64, stats, sizeof(stats));
	nb_attr(nb, IFLA_STATS, stats, 23 * 4);
	nb_end(nb, at);
}

static void nb_error(struct nlbuf *nb, int err, uint32_t seq)
{
	size_t at = nb_begin(nb, NLMSG_ERROR, 0, seq);
	struct nlmsgerr *e = nb_put(nb, sizeof(*e));

	e->error = err;
	e->msg.nlmsg_seq = seq;
	nb_end(nb, at);
}

#define FAKE_NL80211_ID 0x1c

static void nl_route_request(struct fsock *s, const uint8_t *req, size_t len)
{
	struct nlmsghdr h;
	struct nlbuf *nb = calloc(1, sizeof(*nb));

	if (!nb)
		abort();
	memcpy(&h, req, sizeof(h));
	(void)len;
	if (h.nlmsg_type == RTM_GETLINK && (h.nlmsg_flags & NLM_F_DUMP)) {
		/* every link in one batch, as the kernel fills a dump skb
		 * up to the reader's buffer size */
		for (int k = 0; k < g_nk; k++)
			nb_link(nb, RTM_NEWLINK, &K[k], h.nlmsg_seq,
				NLM_F_MULTI);
		fs_push(s, nb->b, nb->len);
		nb->len = 0;
		nb_end(nb, nb_begin(nb, NLMSG_DONE, NLM_F_MULTI, h.nlmsg_seq));
		fs_push(s, nb->b, nb->len);
	} else {
		nb_error(nb, -EOPNOTSUPP, h.nlmsg_seq);
		fs_push(s, nb->b, nb->len);
	}
	free(nb);
}

static void nl_generic_request(struct fsock *s, const uint8_t *req,
			       size_t len)
{
	struct nlmsghdr h;
	struct genlmsghdr g;
	struct nlbuf *nb = calloc(1, sizeof(*nb));

	if (!nb)
		abort();
	memcpy(&h, req, sizeof(h));
	memcpy(&g, req + NLMSG_HDRLEN, sizeof(g));
	if (h.nlmsg_type == GENL_ID_CTRL && g.cmd == CTRL_CMD_GETFAMILY) {
		if (!g_nl80211_registered) {
			nb_error(nb, -ENOENT, h.nlmsg_seq);
		} else {
			/* the family with its operations: a few kilobytes,
			 * as the real reply */
			size_t at = nb_begin(nb, GENL_ID_CTRL, 0, h.nlmsg_seq);
			struct genlmsghdr *rg = nb_put(nb, GENL_HDRLEN);
			static uint8_t ops[3200];
			uint16_t id = FAKE_NL80211_ID;

			memset(ops, 0x5a, sizeof(ops));
			rg->cmd = CTRL_CMD_NEWFAMILY;
			nb_attr(nb, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
			nb_attr(nb, CTRL_ATTR_FAMILY_ID, &id, 2);
			nb_attr(nb, CTRL_ATTR_OPS, ops, sizeof(ops));
			nb_end(nb, at);
		}
	} else if (h.nlmsg_type == FAKE_NL80211_ID && g_nl80211_registered &&
		   g.cmd == 5 /* GET_INTERFACE */) {
		const uint8_t *p = req + NLMSG_HDRLEN + GENL_HDRLEN;
		int ifindex = -1;
		struct kdev *d;

		while (p + 4 <= req + len) {
			struct nlattr a;

			memcpy(&a, p, sizeof(a));
			if (a.nla_len < 4)
				break;
			if (a.nla_type == 3 /* IFINDEX */ && a.nla_len >= 8)
				memcpy(&ifindex, p + 4, 4);
			p += NLA_ALIGN(a.nla_len);
		}
		d = kdev_index(ifindex);
		if (!d) {
			nb_error(nb, -ENODEV, h.nlmsg_seq);
		} else if (!d->wireless) {
			nb_error(nb, -EINVAL, h.nlmsg_seq);
		} else {
			size_t at = nb_begin(nb, FAKE_NL80211_ID, 0,
					     h.nlmsg_seq);
			struct genlmsghdr *rg = nb_put(nb, GENL_HDRLEN);
			static const uint8_t pad[160];

			rg->cmd = 7; /* NEW_INTERFACE */
			nb_u32(nb, 3, (uint32_t)d->ifindex);
			nb_attr(nb, 4, d->name, strlen(d->name) + 1);
			nb_u32(nb, 5, (uint32_t)d->iftype);
			nb_attr(nb, 6, d->mac, 6);
			nb_attr(nb, 300, pad, sizeof(pad));
			nb_end(nb, at);
		}
	} else {
		nb_error(nb, -EOPNOTSUPP, h.nlmsg_seq);
	}
	fs_push(s, nb->b, nb->len);
	free(nb);
}

/* Link and address events on the event socket. */
static void kev_link(const struct kdev *d, uint16_t type)
{
	struct fsock *s = fs(g_ev_fd);
	struct nlbuf *nb;

	if (!s)
		return;
	nb = calloc(1, sizeof(*nb));
	if (!nb)
		abort();
	nb_link(nb, type, d, 0, 0);
	fs_push(s, nb->b, nb->len);
	free(nb);
}

static void kev_addr(const struct kdev *d, uint16_t type)
{
	struct fsock *s = fs(g_ev_fd);
	struct nlbuf nb;
	size_t at;
	struct ifaddrmsg *ifa;

	if (!s)
		return;
	nb.len = 0;
	at = nb_begin(&nb, type, 0, 0);
	ifa = nb_put(&nb, sizeof(*ifa));
	ifa->ifa_family = AF_INET;
	ifa->ifa_index = (uint32_t)d->ifindex;
	nb_end(&nb, at);
	fs_push(s, nb.b, nb.len);
}

/* The kernel side of an address change (its CHANGEADDR events). */
static void kdev_set_addr(struct kdev *d, uint32_t a, uint32_t m)
{
	int had = d->addr != 0;

	if (d->addr == a && d->mask == m)
		return;
	d->addr = a;
	d->mask = m;
	if (had)
		kev_addr(d, RTM_DELADDR);
	if (a)
		kev_addr(d, RTM_NEWADDR);
}

/* ======================================================================
 * The scripted supplicant
 * ====================================================================== */

struct fbss {
	const char *ssid;
	const char *bssid;
	int freq, level;
	const char *flags;
};

static struct {
	pid_t pid; /* the running one, 0 = none */
	int alive;
	int hung; /* answers nothing */
	int killed; /* waiting to be reaped */
	int kill_sig;
	int starts;
	int next_id;
	int selected; /* SELECT_NETWORK id */
	int mon_fd;
	char state[32];
	const char *cur_ssid; /* COMPLETED */
	struct fbss bss[8];
	int nbss;
} SUP;

static pid_t g_next_pid = 4000;

static void sup_reset(void)
{
	memset(&SUP, 0, sizeof(SUP));
	SUP.mon_fd = -1;
	snprintf(SUP.state, sizeof(SUP.state), "SCANNING");
}

static void sup_set_bss(void)
{
	static const struct fbss b[] = {
		{ "Home", "aa:bb:cc:00:00:01", 2412, -40,
		  "[WPA2-PSK-CCMP][ESS]" },
		{ "Cafe", "aa:bb:cc:00:00:02", 2437, -60, "[ESS]" },
		{ "Office", "aa:bb:cc:00:00:03", 5180, -70,
		  "[WPA2-PSK-CCMP][ESS]" },
	};

	memcpy(SUP.bss, b, sizeof(b));
	SUP.nbss = 3;
}

/* An event of the supplicant (without the "<3>" level). */
static void sup_event(const char *fmt, ...)
{
	struct fsock *s = fs(SUP.mon_fd);
	char buf[512];
	va_list ap;
	int n;

	if (!s || !SUP.alive)
		return;
	n = snprintf(buf, sizeof(buf), "<3>");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
	va_end(ap);
	fs_push(s, buf, (size_t)n);
}

static void sup_reply(struct fsock *s, const char *text)
{
	fs_push(s, text, strlen(text));
}

static void sup_command(int fd, struct fsock *s, const char *cmd)
{
	char out[4096];

	if (SUP.hung)
		return;
	if (!strcmp(cmd, "PING")) {
		sup_reply(s, "PONG\n");
	} else if (!strcmp(cmd, "ATTACH")) {
		s->mon = 1;
		SUP.mon_fd = fd;
		sup_reply(s, "OK\n");
	} else if (!strcmp(cmd, "ADD_NETWORK")) {
		snprintf(out, sizeof(out), "%d\n", SUP.next_id++);
		sup_reply(s, out);
	} else if (!strncmp(cmd, "SELECT_NETWORK ", 15)) {
		SUP.selected = atoi(cmd + 15);
		snprintf(SUP.state, sizeof(SUP.state), "SCANNING");
		sup_reply(s, "OK\n");
	} else if (!strcmp(cmd, "STATUS")) {
		if (SUP.cur_ssid)
			snprintf(out, sizeof(out),
				 "bssid=aa:bb:cc:00:00:01\nfreq=2412\n"
				 "ssid=%s\nid=%d\nmode=station\n"
				 "key_mgmt=WPA2-PSK\nwpa_state=COMPLETED\n",
				 SUP.cur_ssid, SUP.selected);
		else
			snprintf(out, sizeof(out), "wpa_state=%s\n",
				 SUP.state);
		sup_reply(s, out);
	} else if (!strncmp(cmd, "BSS RANGE=", 10)) {
		size_t n = 0;

		if (atoi(cmd + 10) == 0)
			for (int k = 0; k < SUP.nbss; k++)
				n += (size_t)snprintf(
					out + n, sizeof(out) - n,
					"id=%d\nbssid=%s\nfreq=%d\nlevel=%d\n"
					"flags=%s\nssid=%s\n%s\n",
					k, SUP.bss[k].bssid, SUP.bss[k].freq,
					SUP.bss[k].level, SUP.bss[k].flags,
					SUP.bss[k].ssid,
					k == SUP.nbss - 1 ? "####" : "====");
		fs_push(s, out, n); /* empty: no (more) entries */
	} else if (!strcmp(cmd, "SIGNAL_POLL")) {
		sup_reply(s, "RSSI=-45\nLINKSPEED=300\n");
	} else if (!strcmp(cmd, "TERMINATE")) {
		sup_reply(s, "OK\n");
	} else if (!strncmp(cmd, "SET_NETWORK ", 12) ||
		   !strncmp(cmd, "ENABLE_NETWORK ", 15) ||
		   !strncmp(cmd, "DISABLE_NETWORK ", 16) ||
		   !strncmp(cmd, "REMOVE_NETWORK ", 15) ||
		   !strcmp(cmd, "SCAN") || !strcmp(cmd, "DISCONNECT")) {
		sup_reply(s, "OK\n");
	} else {
		sup_reply(s, "UNKNOWN COMMAND\n");
	}
}

int fk_connect(int fd, const struct sockaddr *sa, socklen_t len)
{
	struct fsock *s = fs(fd);
	const struct sockaddr_un *u = (const void *)sa;

	(void)len;
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (s->kind != FS_UNIX_DGRAM ||
	    strncmp(u->sun_path, WPA_RUN_DIR "/", strlen(WPA_RUN_DIR) + 1) ||
	    !SUP.alive) {
		errno = ECONNREFUSED;
		return -1;
	}
	snprintf(s->peer, sizeof(s->peer), "%s", u->sun_path);
	s->connected = 1;
	return 0;
}

pid_t fk_fork(void)
{
	SUP.pid = g_next_pid++;
	SUP.alive = 1;
	SUP.hung = 0;
	SUP.killed = 0;
	SUP.starts++;
	SUP.mon_fd = -1;
	SUP.cur_ssid = NULL;
	snprintf(SUP.state, sizeof(SUP.state), "SCANNING");
	return SUP.pid;
}

int fk_kill(pid_t pid, int sig)
{
	if (pid == SUP.pid && SUP.alive) {
		SUP.alive = 0;
		SUP.killed = 1;
		SUP.kill_sig = sig;
	}
	return 0;
}

/* Never reached (the child side of fork). */
int fk_open(const char *path, int flags, ...)
{
	(void)path;
	(void)flags;
	abort();
}

int fk_dup2(int a, int b)
{
	(void)a;
	(void)b;
	abort();
}

int fk_execve(const char *p, char *const a[], char *const e[])
{
	(void)p;
	(void)a;
	(void)e;
	abort();
}

pid_t fk_waitpid(pid_t pid, int *st, int opt)
{
	(void)pid;
	(void)st;
	(void)opt;
	return -1;
}

/* ======================================================================
 * The DHCP server behind the cable
 * ====================================================================== */

#define SRV_ADDR 0xc0a80101u /* 192.168.1.1 */
#define LEASE_ADDR 0xc0a80132u /* 192.168.1.50 */
static int g_dhcp_server_on; /* answers on the cable */
static int g_dhcp_sent;

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void dhcp_answer(struct fsock *s, const struct dhcp_msg *q)
{
	uint8_t b[548], ip[600];
	size_t n = 240, ipn;
	uint8_t type = q->type == DHCPDISCOVER ? DHCPOFFER : DHCPACK;

	memset(b, 0, sizeof(b));
	b[0] = 2;
	b[1] = 1;
	b[2] = 6;
	put32(b + 4, q->xid);
	put32(b + 16, LEASE_ADDR);
	put32(b + 20, SRV_ADDR);
	memcpy(b + 28, q->chaddr, 6);
	b[236] = 99;
	b[237] = 130;
	b[238] = 83;
	b[239] = 99;
	b[n++] = 53;
	b[n++] = 1;
	b[n++] = type;
	b[n++] = 54;
	b[n++] = 4;
	put32(b + n, SRV_ADDR);
	n += 4;
	b[n++] = 51;
	b[n++] = 4;
	put32(b + n, 3600);
	n += 4;
	b[n++] = 1;
	b[n++] = 4;
	put32(b + n, 0xffffff00u);
	n += 4;
	b[n++] = 3;
	b[n++] = 4;
	put32(b + n, SRV_ADDR);
	n += 4;
	b[n++] = 6;
	b[n++] = 4;
	put32(b + n, SRV_ADDR);
	n += 4;
	b[n++] = 255;
	ipn = dhcp_udp_build(ip, sizeof(ip), SRV_ADDR, 0xffffffffu, b, n, 7);
	if (!ipn)
		return;
	/* a server's datagram: port 67 to 68, no UDP checksum */
	ip[20] = 0;
	ip[21] = 67;
	ip[22] = 0;
	ip[23] = 68;
	ip[26] = ip[27] = 0;
	fs_push(s, ip, ipn);
}

ssize_t fk_sendto(int fd, const void *buf, size_t len, int flags,
		  const struct sockaddr *sa, socklen_t sl)
{
	struct fsock *s = fs(fd);
	const uint8_t *p;
	size_t plen = 0;
	struct dhcp_msg q;
	struct kdev *d;

	(void)flags;
	(void)sa;
	(void)sl;
	if (!s) {
		errno = EBADF;
		return -1;
	}
	g_dhcp_sent++;
	if (s->kind != FS_PACKET)
		return (ssize_t)len;
	d = kdev_index(s->ifindex);
	/* the client's datagram: IPv4 (20 bytes), UDP 68 -> 67 */
	p = (const uint8_t *)buf + 28;
	plen = len > 28 ? len - 28 : 0;
	if (!d || !d->carrier || !g_dhcp_server_on || plen < 244 ||
	    ((const uint8_t *)buf)[23] != 67 || p[0] != 1)
		return (ssize_t)len;
	/* the client's request: xid, chaddr, the message type */
	memset(&q, 0, sizeof(q));
	q.xid = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 |
		(uint32_t)p[6] << 8 | p[7];
	memcpy(q.chaddr, p + 28, 6);
	for (size_t o = 240; o + 1 < plen && p[o] != 255;) {
		if (p[o] == 0) {
			o++;
			continue;
		}
		if (p[o] == 53 && p[o + 1] == 1 && o + 2 < plen)
			q.type = p[o + 2];
		o += 2u + p[o + 1];
	}
	if (q.type == DHCPDISCOVER || q.type == DHCPREQUEST)
		dhcp_answer(s, &q);
	return (ssize_t)len;
}

/* ======================================================================
 * send / recv / poll over the fake sockets
 * ====================================================================== */

ssize_t fk_send(int fd, const void *buf, size_t len, int flags)
{
	struct fsock *s = fs(fd);

	(void)flags;
	if (!s) {
		errno = EBADF;
		return -1;
	}
	switch (s->kind) {
	case FS_NL_ROUTE:
		nl_route_request(s, buf, len);
		break;
	case FS_NL_GENERIC:
		nl_generic_request(s, buf, len);
		break;
	case FS_UNIX_DGRAM: {
		char cmd[1024];

		if (!s->connected || !SUP.alive) {
			errno = ECONNREFUSED;
			return -1;
		}
		if (len >= sizeof(cmd))
			len = sizeof(cmd) - 1;
		memcpy(cmd, buf, len);
		cmd[len] = '\0';
		sup_command(fd, s, cmd);
		break;
	}
	default:
		break;
	}
	return (ssize_t)len;
}

static ssize_t fs_pop(struct fsock *s, void *buf, size_t len, int flags)
{
	struct dgram *d = s->head;
	size_t n;

	if (!d) {
		errno = EAGAIN;
		return -1;
	}
	s->head = d->next;
	if (!s->head)
		s->tail = NULL;
	n = d->len < len ? d->len : len;
	memcpy(buf, d->data, n);
	n = (flags & MSG_TRUNC) ? d->len : n;
	free(d);
	return (ssize_t)n;
}

ssize_t fk_recv(int fd, void *buf, size_t len, int flags)
{
	struct fsock *s = fs(fd);

	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (fd == g_ev_fd && g_ev_enobufs) {
		g_ev_enobufs = 0;
		errno = ENOBUFS;
		return -1;
	}
	return fs_pop(s, buf, len, flags);
}

ssize_t fk_recvfrom(int fd, void *buf, size_t len, int flags,
		    struct sockaddr *sa, socklen_t *sl)
{
	struct fsock *s = fs(fd);

	if (sl)
		*sl = 0; /* no address: not an outgoing copy */
	(void)sa;
	if (!s) {
		errno = EBADF;
		return -1;
	}
	return fs_pop(s, buf, len, flags);
}

/* A wait with nothing to read lets the time pass. */
int fk_poll(struct pollfd *p, nfds_t n, int timeout)
{
	int ready = 0;

	for (nfds_t k = 0; k < n; k++) {
		struct fsock *s = fs(p[k].fd);

		p[k].revents = 0;
		if (s && s->head && (p[k].events & POLLIN)) {
			p[k].revents = POLLIN;
			ready++;
		}
	}
	if (!ready && timeout > 0)
		g_clock += (uint64_t)timeout;
	return ready;
}

/* ======================================================================
 * The rest of the system: addresses (netcfg.c), radio switches, files
 * ====================================================================== */

int netcfg_init(void)
{
	return 0;
}

int netcfg_get_addr(const char *ifname, uint32_t *addr, uint32_t *mask)
{
	struct kdev *d = kdev_name(ifname);

	*addr = *mask = 0;
	if (!d)
		return -ENODEV;
	*addr = d->addr;
	*mask = d->mask;
	return 0;
}

int netcfg_set_addr(const char *ifname, uint32_t addr, uint32_t mask)
{
	struct kdev *d = kdev_name(ifname);

	if (!d)
		return -ENODEV;
	kdev_set_addr(d, addr, mask);
	return 0;
}

int netcfg_set_mtu(const char *ifname, int mtu)
{
	(void)ifname;
	(void)mtu;
	return 0;
}

int netcfg_get_mtu(const char *ifname)
{
	(void)ifname;
	return 1500;
}

int netcfg_up(const char *ifname)
{
	struct kdev *d = kdev_name(ifname);

	if (!d)
		return -ENODEV;
	d->up_requests++;
	if (!(d->flags & IFF_UP)) {
		d->flags |= IFF_UP;
		kev_link(d, RTM_NEWLINK);
	}
	return 0;
}

int netcfg_route(int add, const char *ifname, uint32_t dst, uint32_t mask,
		 uint32_t gw, int metric)
{
	(void)ifname;
	(void)dst;
	(void)mask;
	(void)gw;
	(void)metric;
	if (add)
		g_routes_added++;
	else
		g_routes_removed++;
	return 0;
}

/* netcfg.c's state changes, with the routes counted only. */
void netcfg_apply_lease(struct iface *i, const struct dhcp_lease *l)
{
	if (i->applied_on)
		netcfg_remove_lease(i);
	if (netcfg_set_addr(i->name, l->addr, l->mask) < 0)
		return;
	i->addr = l->addr;
	i->mask = l->mask;
	i->applied = *l;
	i->applied_on = 1;
	i->external = 0;
	netcfg_route(1, i->name, l->addr & l->mask, l->mask, 0,
		     iface_metric(i));
	iface_owned_save(i);
}

void netcfg_remove_lease(struct iface *i)
{
	uint32_t a = 0, m = 0;

	if (!i->applied_on)
		return;
	netcfg_route(0, i->name, i->applied.addr & i->applied.mask,
		     i->applied.mask, 0, iface_metric(i));
	if (netcfg_get_addr(i->name, &a, &m) == 0 && a == i->applied.addr)
		(void)netcfg_set_addr(i->name, 0, 0);
	i->applied_on = 0;
	i->addr = i->mask = 0;
	memset(&i->applied, 0, sizeof(i->applied));
	iface_owned_clear(i);
}

void netcfg_kernel_info(const char *ifname, uint32_t *dns, uint32_t *gw)
{
	struct kdev *d = kdev_name(ifname);

	*dns = d ? d->kdns : 0;
	*gw = d ? d->kgw : 0;
}

uint32_t netcfg_kernel_dns(const char *ifname)
{
	uint32_t d, g;

	netcfg_kernel_info(ifname, &d, &g);
	return d;
}

void netcfg_kernel_resolver(uint32_t host)
{
	(void)host;
}

int rfkill_open(void)
{
	return -ENODEV;
}

int rfkill_set(int type, int block)
{
	(void)type;
	(void)block;
	return -ENODEV;
}

void rfkill_apply(void)
{
}

int fk_auth_may_modify(uint32_t uid, int32_t pid)
{
	(void)uid;
	(void)pid;
	return 1;
}

int fk_state_save(const char *dir, const char *name,
		  const struct radio_state *st)
{
	(void)dir;
	(void)name;
	(void)st;
	return 0;
}

int fk_file_write_atomic(const char *dir, const char *name, const void *data,
			 size_t len, mode_t mode)
{
	(void)dir;
	(void)name;
	(void)data;
	(void)len;
	(void)mode;
	return 0;
}

int fk_store_save(const char *dir, const struct known_net *k)
{
	(void)dir;
	(void)k;
	return 0;
}

int fk_store_remove(const char *dir, const uint8_t *ssid, int len)
{
	(void)dir;
	(void)ssid;
	(void)len;
	return 0;
}

int fk_lease_save(const char *dir, const char *name, uint32_t addr,
		  int64_t expires_wall)
{
	(void)dir;
	(void)name;
	(void)addr;
	(void)expires_wall;
	return 0;
}

int fk_lease_load(const char *dir, const char *name, int64_t now_wall,
		  uint32_t *addr)
{
	(void)dir;
	(void)name;
	(void)now_wall;
	*addr = 0;
	return -ENOENT;
}

/* ======================================================================
 * The desktop's side: a subscribed client, STATUS and NETWORKS
 * ====================================================================== */

#define MAX_EVENTS 512
static struct nm_event g_events[MAX_EVENTS];
static int g_nevents;
static int g_tb_fd = -1;
static char g_sock_path[108];

static void tb_send(const char *line)
{
	uint8_t frame[256];
	size_t n = strlen(line);

	nmp_put_len(frame, (uint32_t)n);
	memcpy(frame + 4, line, n);
	if (write(g_tb_fd, frame, 4 + n) != (ssize_t)(4 + n))
		abort();
}

/* Every frame the daemon sent: the events are kept. */
static void tb_drain(void)
{
	static uint8_t buf[4 + NMP_MSG_MAX];
	static size_t have;

	for (;;) {
		ssize_t n = recv(g_tb_fd, buf + have, sizeof(buf) - have,
				 MSG_DONTWAIT);

		if (n <= 0)
			break;
		have += (size_t)n;
	}
	while (have >= 4) {
		uint32_t len = nmp_get_len(buf);
		struct nm_event e;

		if (have < 4 + (size_t)len)
			break;
		if (nm_parse_event((const char *)buf + 4, len, &e) == 0 &&
		    g_nevents < MAX_EVENTS)
			g_events[g_nevents++] = e;
		memmove(buf, buf + 4 + len, have - 4 - len);
		have -= 4 + len;
	}
}

/* One round of the daemon's loop. */
static int loop_once(void)
{
	int busy = 0;

	if (g_policy_due) {
		g_policy_due = 0;
		iface_recompute();
		busy = 1;
	}
	/* SIGCHLD of a supplicant that was killed */
	if (SUP.killed) {
		pid_t pid = SUP.pid;

		SUP.killed = 0;
		SUP.mon_fd = -1;
		wifi_child_exited(pid, SUP.kill_sig & 0x7f);
		busy = 1;
	}
	for (int k = 0; k < MAX_WATCHES; k++) {
		struct watch *w = g_watches[k];
		int ready = 0;

		if (!w || !w->added)
			continue;
		if (fs(w->fd)) {
			ready = fs(w->fd)->head != NULL ||
				(w->fd == g_ev_fd && g_ev_enobufs);
		} else {
			struct pollfd p = { .fd = w->fd, .events = POLLIN };

			ready = poll(&p, 1, 0) > 0;
		}
		if (ready) {
			w->fn(w, POLLIN);
			busy = 1;
		}
	}
	iface_tick(tnow());
	run_deferred();
	tb_drain();
	return busy;
}

/* Run the daemon for `ms' of virtual time. */
static void run_for(uint64_t ms)
{
	uint64_t end = tnow() + ms;

	for (int guard = 0; guard < 200000; guard++) {
		uint64_t d;

		if (loop_once() || g_policy_due)
			continue;
		if (tnow() >= end)
			break;
		d = iface_deadline();
		if (d > end)
			d = end;
		g_clock = d > tnow() ? d : tnow() + 1;
	}
	tb_drain();
}

/* netmgrd's start, as main() does it. */
static void daemon_start(const char *scratch)
{
	struct sockaddr_un sa;

	g_radio.wifi_enabled = 1;
	g_radio.airplane = 0;
	snprintf(g_sock_path, sizeof(g_sock_path), "%s/nm.sock", scratch);
	(void)unlink(g_sock_path);
	CHECK(clients_listen(g_sock_path) == 0);
	CHECK(rtnl_open() == 0);
	(void)rtnl_dump();
	iface_recompute();

	/* the desktop connects and subscribes */
	g_tb_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_sock_path);
	CHECK(g_tb_fd >= 0 &&
	      connect(g_tb_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	run_for(1);
	tb_send("1 SUBSCRIBE");
	run_for(1);
}

static void daemon_stop(void)
{
	iface_shutdown();
	clients_close_all();
	rtnl_close();
	while (g_ifaces) {
		struct iface *i = g_ifaces;

		iface_link_removed(i->ifindex);
	}
	run_deferred();
	if (g_tb_fd >= 0)
		close(g_tb_fd);
	g_tb_fd = -1;
	(void)unlink(g_sock_path);
	for (int k = 0; k < MAX_FSOCK; k++)
		if (S[k].used)
			fk_close(FD_BASE + k);
	memset(g_watches, 0, sizeof(g_watches));
	g_ev_enobufs = 0;
	g_nevents = 0;
	g_policy_due = 0;
	store_free_all(g_known);
	g_known = NULL;
}

/* What the desktop reads with STATUS (libnetmgr's parsers). */
struct tb_status {
	struct nm_status st;
	struct nm_iface ifs[MAX_IFACES];
	int n;
	int wifi_present;
};

static int tb_status(struct tb_status *o)
{
	static char buf[NMP_MSG_MAX];
	char req[] = "9 STATUS";
	struct nmp_msg m;
	size_t pos = 0;
	char line[1024], *tok[NMP_MAX_TOKENS];
	int sub, first = 1;
	long ll;

	memset(o, 0, sizeof(*o));
	nmp_msg_init(&m, buf, sizeof(buf));
	request_handle(req, 0, 1, &sub, &m);
	while ((ll = nmp_next_line(m.buf, m.len, &pos, line, sizeof(line))) !=
	       -1) {
		int n;

		if (ll < 0)
			return -1;
		if (first) {
			first = 0;
			if (nm_parse_reply_head(line, 9, NULL, 0) < 0)
				return -1;
			continue;
		}
		n = nmp_split(line, tok, NMP_MAX_TOKENS);
		if (n < 1)
			return -1;
		if (!strcmp(tok[0], "radio")) {
			if (nm_parse_radio(tok, n, &o->st) < 0)
				return -1;
		} else if (!strcmp(tok[0], "iface") && o->n < MAX_IFACES) {
			if (nm_parse_iface(tok, n, &o->ifs[o->n]) < 0)
				return -1;
			if (o->ifs[o->n].kind == NM_KIND_WIFI)
				o->wifi_present = 1;
			o->n++;
		}
	}
	return 0;
}

static const struct nm_iface *tb_iface(const struct tb_status *s,
				       const char *name)
{
	for (int k = 0; k < s->n; k++)
		if (!strcmp(s->ifs[k].name, name))
			return &s->ifs[k];
	return NULL;
}

/* How many networks the desktop's list shows. */
static int tb_networks(void)
{
	static char buf[NMP_MSG_MAX];
	char req[] = "8 NETWORKS";
	struct nmp_msg m;
	size_t pos = 0;
	char line[1024], *tok[NMP_MAX_TOKENS];
	int sub, first = 1, count = 0;
	long ll;

	nmp_msg_init(&m, buf, sizeof(buf));
	request_handle(req, 0, 1, &sub, &m);
	while ((ll = nmp_next_line(m.buf, m.len, &pos, line, sizeof(line))) !=
	       -1) {
		struct nm_network net;
		int n;

		if (ll < 0)
			return -1;
		if (first) {
			first = 0;
			if (nm_parse_reply_head(line, 8, NULL, 0) < 0)
				return -1;
			continue;
		}
		n = nmp_split(line, tok, NMP_MAX_TOKENS);
		if (n < 1 || nm_parse_network(tok, n, &net) < 0)
			return -1;
		count++;
	}
	return count;
}

static int tb_request(const char *text)
{
	static char buf[NMP_MSG_MAX];
	char req[512], line[512];
	struct nmp_msg m;
	size_t pos = 0;
	int sub;

	snprintf(req, sizeof(req), "%s", text);
	nmp_msg_init(&m, buf, sizeof(buf));
	request_handle(req, 0, 1, &sub, &m);
	if (nmp_next_line(m.buf, m.len, &pos, line, sizeof(line)) < 0)
		return -EPROTO;
	return nm_parse_reply_head(line, (uint32_t)atoi(text), NULL, 0);
}

/* Events since `from' of a type (and an interface, when given). */
static int ev_count(int from, int type, const char *iface)
{
	int n = 0;

	for (int k = from; k < g_nevents; k++)
		if (g_events[k].type == type &&
		    (!iface || !strcmp(g_events[k].iface, iface)))
			n++;
	return n;
}

static const struct nm_event *ev_last(int from, int type)
{
	const struct nm_event *e = NULL;

	for (int k = from; k < g_nevents; k++)
		if (g_events[k].type == type)
			e = &g_events[k];
	return e;
}

static int ev_state_seen(int from, const char *iface, int state)
{
	for (int k = from; k < g_nevents; k++)
		if (g_events[k].type == NM_EVENT_STATE &&
		    !strcmp(g_events[k].iface, iface) &&
		    g_events[k].state == state)
			return 1;
	return 0;
}

/* The supplicant comes up and finds the networks. */
static void wifi_bring_up(void)
{
	run_for(2000);
	sup_set_bss();
	sup_event("CTRL-EVENT-SCAN-RESULTS ");
	run_for(100);
}

/* ======================================================================
 * Flows
 * ====================================================================== */

static void setup_hp(int cable, int wlan_at_start, int wlan_first)
{
	struct kdev *e, *w = NULL;

	kdev_reset();
	sup_reset();
	kdev_add(1, "lo", 0);
	if (wlan_first && wlan_at_start) {
		w = kdev_add(2, "wlan0", 1);
		e = kdev_add(3, "eth0", 0);
	} else {
		e = kdev_add(2, "eth0", 0);
		if (wlan_at_start)
			w = kdev_add(3, "wlan0", 1);
	}
	e->flags = IFF_UP | IFF_BROADCAST | IFF_MULTICAST;
	if (cable) {
		/* the kernel's boot-time DHCP configured it */
		e->carrier = 1;
		e->addr = LEASE_ADDR;
		e->mask = 0xffffff00u;
		e->kdns = SRV_ADDR;
		e->kgw = SRV_ADDR;
	}
	if (w)
		w->flags = IFF_BROADCAST | IFF_MULTICAST;
	g_dhcp_server_on = 1;
}

/* The e1000e link-down path: carrier off, then the kernel drops its own
 * lease (address and routes). */
static void unplug(const char *name)
{
	struct kdev *d = kdev_name(name);

	d->carrier = 0;
	kev_link(d, RTM_NEWLINK);
	d->kdns = d->kgw = 0;
	kdev_set_addr(d, 0, 0);
}

static void plug(const char *name)
{
	struct kdev *d = kdev_name(name);

	d->carrier = 1;
	kev_link(d, RTM_NEWLINK);
}

/* The desktop's Wi-Fi control: available, on, and a list of networks. */
static void check_wifi_shown(const char *what)
{
	struct tb_status s;
	const struct nm_iface *w;
	int nets;

	CHECK(tb_status(&s) == 0);
	w = tb_iface(&s, "wlan0");
	if (!s.wifi_present || !w || w->kind != NM_KIND_WIFI ||
	    s.st.radio != NM_RADIO_ON)
		fprintf(stderr, "  (%s: Wi-Fi not available)\n", what);
	CHECK(s.wifi_present);
	CHECK(w && w->kind == NM_KIND_WIFI);
	CHECK(s.st.radio == NM_RADIO_ON);
	CHECK(w && w->state == NM_STATE_DISCONNECTED);
	nets = tb_networks();
	if (nets != 3)
		fprintf(stderr, "  (%s: %d networks listed)\n", what, nets);
	CHECK(nets == 3);
}

/* Boot with the cable in: eth0 has the kernel's lease when netmgrd
 * starts and wlan0 is already registered; the cable is pulled later. */
static void flow_boot_with_cable(const char *scratch)
{
	struct tb_status s;
	const struct nm_iface *e;
	int mark;

	setup_hp(1, 1, 0);
	daemon_start(scratch);
	CHECK(tb_status(&s) == 0);
	CHECK(s.n == 2);
	e = tb_iface(&s, "eth0");
	CHECK(e && e->kind == NM_KIND_WIRED &&
	      e->state == NM_STATE_CONNECTED && e->primary &&
	      !strcmp(e->source, "kernel") && e->addr == htonl(LEASE_ADDR));
	CHECK(!strcmp(s.st.primary, "eth0"));
	CHECK(s.wifi_present);
	CHECK(iface_by_name("wlan0") && iface_by_name("wlan0")->wifi);
	CHECK(SUP.starts == 1);
	wifi_bring_up();
	check_wifi_shown("cable in");

	/* the cable is pulled */
	mark = g_nevents;
	unplug("eth0");
	run_for(500);
	CHECK(ev_state_seen(mark, "eth0", NM_STATE_DISCONNECTED));
	CHECK(ev_count(mark, NM_EVENT_PRIMARY, NULL) == 1);
	CHECK(ev_last(mark, NM_EVENT_PRIMARY) &&
	      !ev_last(mark, NM_EVENT_PRIMARY)->primary[0]);
	CHECK(ev_count(mark, NM_EVENT_IFACES, NULL) == 0);
	CHECK(tb_status(&s) == 0);
	e = tb_iface(&s, "eth0");
	CHECK(e && e->state == NM_STATE_DISCONNECTED && !e->primary &&
	      !e->addr && !e->source[0]);
	CHECK(!s.st.primary[0]);
	check_wifi_shown("cable pulled");
	/* nothing of the kernel's lease is fought over or taken over */
	CHECK(!iface_by_name("eth0")->dhcp_on);
	run_for(10000);
	CHECK(!iface_by_name("eth0")->dhcp_on);
	check_wifi_shown("cable pulled, later");
	daemon_stop();
}

/* Boot without the cable (wlan0 registers after netmgrd started); the
 * cable is plugged, netmgrd's DHCP configures eth0; the cable is pulled. */
static void flow_boot_without_cable(const char *scratch)
{
	struct tb_status s;
	const struct nm_iface *e;
	struct kdev *w;
	int mark;

	setup_hp(0, 0, 0);
	daemon_start(scratch);
	CHECK(tb_status(&s) == 0);
	CHECK(s.n == 1 && !s.wifi_present);
	/* the wireless driver's interface appears */
	mark = g_nevents;
	w = kdev_add(3, "wlan0", 1);
	w->flags = IFF_BROADCAST | IFF_MULTICAST;
	kev_link(w, RTM_NEWLINK);
	run_for(10);
	CHECK(ev_count(mark, NM_EVENT_IFACES, NULL) >= 1);
	wifi_bring_up();
	check_wifi_shown("no cable");

	plug("eth0");
	run_for(WIRED_GRACE_MS + 3000);
	CHECK(tb_status(&s) == 0);
	e = tb_iface(&s, "eth0");
	CHECK(e && e->state == NM_STATE_CONNECTED && e->primary &&
	      !strcmp(e->source, "dhcp"));
	check_wifi_shown("cable plugged");

	mark = g_nevents;
	unplug("eth0");
	run_for(500);
	CHECK(ev_state_seen(mark, "eth0", NM_STATE_DISCONNECTED));
	CHECK(tb_status(&s) == 0);
	e = tb_iface(&s, "eth0");
	CHECK(e && !e->addr && !e->primary);
	CHECK(!iface_by_name("eth0")->dhcp_on);
	check_wifi_shown("cable pulled again");
	daemon_stop();
}

/* The link table read again after an event overrun, with the Wi-Fi
 * interface before the wired one: nobody is lost. */
static void flow_overrun_dump(const char *scratch)
{
	struct tb_status s;
	int mark;

	setup_hp(1, 1, 1);
	daemon_start(scratch);
	CHECK(tb_status(&s) == 0);
	CHECK(s.n == 2 && tb_iface(&s, "eth0") && s.wifi_present);
	wifi_bring_up();
	mark = g_nevents;
	g_ev_enobufs = 1;
	run_for(100);
	CHECK(ev_count(mark, NM_EVENT_IFACES, NULL) == 0);
	CHECK(tb_status(&s) == 0);
	CHECK(s.n == 2);
	CHECK(tb_iface(&s, "eth0") &&
	      tb_iface(&s, "eth0")->state == NM_STATE_CONNECTED &&
	      tb_iface(&s, "eth0")->primary);
	CHECK(SUP.starts == 1); /* the supplicant was not touched */
	check_wifi_shown("after the overrun");
	daemon_stop();
}

/* No wireless core yet when netmgrd starts, and a wireless interface
 * whose name does not say so: nl80211 tells later. */
static void flow_kind_learned_later(const char *scratch)
{
	struct tb_status s;
	struct kdev *w;
	int mark;

	kdev_reset();
	sup_reset();
	kdev_add(1, "lo", 0);
	kdev_add(2, "eth0", 0)->flags = IFF_UP;
	w = kdev_add(3, "radio0", 1);
	w->flags = IFF_BROADCAST;
	g_nl80211_registered = 0;
	daemon_start(scratch);
	CHECK(tb_status(&s) == 0);
	CHECK(s.n == 2 && !s.wifi_present);
	CHECK(iface_by_name("radio0") &&
	      iface_by_name("radio0")->kind == NM_KIND_WIRED &&
	      !iface_by_name("radio0")->kind_sure);
	CHECK(SUP.starts == 0);

	/* the wireless core comes up; the next link events tell */
	g_nl80211_registered = 1;
	g_clock += 6000;
	mark = g_nevents;
	kev_link(kdev_name("eth0"), RTM_NEWLINK);
	kev_link(w, RTM_NEWLINK);
	run_for(10);
	CHECK(iface_by_name("eth0")->kind == NM_KIND_WIRED &&
	      iface_by_name("eth0")->kind_sure);
	CHECK(iface_by_name("radio0")->kind == NM_KIND_WIFI &&
	      iface_by_name("radio0")->kind_sure &&
	      iface_by_name("radio0")->wifi);
	CHECK(ev_count(mark, NM_EVENT_IFACES, NULL) >= 1);
	CHECK(SUP.starts == 1);
	run_for(2000);
	CHECK(tb_status(&s) == 0);
	CHECK(s.wifi_present && tb_iface(&s, "radio0") &&
	      tb_iface(&s, "radio0")->state == NM_STATE_DISCONNECTED);
	daemon_stop();
}

static void add_known(const char *ssid, const char *sec)
{
	struct known_net *k = calloc(1, sizeof(*k));

	if (!k)
		abort();
	k->ssid_len = (int)strlen(ssid);
	memcpy(k->ssid, ssid, (size_t)k->ssid_len);
	snprintf(k->security, sizeof(k->security), "%s", sec);
	memset(k->psk, 'a', 64);
	k->psk[64] = '\0';
	k->autoconnect = 1;
	k->next = g_known;
	g_known = k;
}

/* Connection attempts that fail. */
static void flow_failed_connects(const char *scratch)
{
	const struct nm_event *f;
	struct tb_status s;
	int mark;

	setup_hp(0, 1, 0);
	daemon_start(scratch);
	wifi_bring_up();
	check_wifi_shown("before connecting");

	/* 1. the adapter's firmware stops while connecting: the supplicant
	 *    answers nothing, netmgrd restarts it */
	mark = g_nevents;
	CHECK(tb_request("20 CONNECT ssid=Home password=correct-horse") == 0);
	run_for(10);
	CHECK(ev_state_seen(mark, "wlan0", NM_STATE_CONNECTING));
	CHECK(tb_status(&s) == 0 &&
	      tb_iface(&s, "wlan0")->state == NM_STATE_CONNECTING);
	SUP.hung = 1;
	sup_event("CTRL-EVENT-SCAN-RESULTS ");
	run_for(10);
	/* the stuck supplicant was killed and restarted; the list stayed */
	CHECK(SUP.kill_sig == SIGKILL);
	f = ev_last(mark, NM_EVENT_FAILED);
	CHECK(f && f->reason == NM_FAIL_SUPPLICANT && f->ssid.len == 4 &&
	      !memcmp(f->ssid.bytes, "Home", 4));
	CHECK(ev_count(mark, NM_EVENT_FAILED, NULL) == 1);
	CHECK(tb_networks() == 3);
	CHECK(tb_status(&s) == 0 && s.wifi_present &&
	      tb_iface(&s, "wlan0")->state == NM_STATE_UNAVAILABLE);
	run_for(3000);
	CHECK(SUP.starts == 2);
	check_wifi_shown("supplicant restarted");
	CHECK(ev_state_seen(mark, "wlan0", NM_STATE_DISCONNECTED));

	/* 2. a wrong password */
	mark = g_nevents;
	CHECK(tb_request("21 CONNECT ssid=Home password=wrong-password") == 0);
	run_for(10);
	sup_event("CTRL-EVENT-SSID-TEMP-DISABLED id=%d ssid=\"Home\" "
		  "auth_failures=1 duration=10 reason=WRONG_KEY",
		  SUP.selected);
	run_for(10);
	f = ev_last(mark, NM_EVENT_FAILED);
	CHECK(f && f->reason == NM_FAIL_WRONG_PASSWORD);
	check_wifi_shown("wrong password");

	/* 3. association fails again and again: a failure, not a password
	 *    and not the network's refusal */
	mark = g_nevents;
	CHECK(tb_request("22 CONNECT ssid=Office password=office-pass") ==
	      0);
	run_for(10);
	sup_event("CTRL-EVENT-SSID-TEMP-DISABLED id=%d ssid=\"Office\" "
		  "auth_failures=1 duration=10 reason=CONN_FAILED",
		  SUP.selected);
	run_for(10);
	f = ev_last(mark, NM_EVENT_FAILED);
	CHECK(f && f->reason == NM_FAIL_OTHER && f->ssid.len == 6);
	check_wifi_shown("connection failed");

	/* 4. the access point refuses three times */
	mark = g_nevents;
	CHECK(tb_request("23 CONNECT ssid=Cafe") == 0);
	run_for(10);
	for (int k = 0; k < 3; k++)
		sup_event("CTRL-EVENT-ASSOC-REJECT bssid=aa:bb:cc:00:00:02 "
			  "status_code=17");
	run_for(10);
	f = ev_last(mark, NM_EVENT_FAILED);
	CHECK(f && f->reason == NM_FAIL_REJECTED);
	check_wifi_shown("refused");

	/* 5. a saved network, then nothing answers in time */
	add_known("Home", NMP_SEC_WPA2);
	mark = g_nevents;
	CHECK(tb_request("24 CONNECT ssid=Home") == 0);
	run_for(CONNECT_TIMEOUT_MS + 1000);
	f = ev_last(mark, NM_EVENT_FAILED);
	CHECK(f && f->reason == NM_FAIL_TIMEOUT);
	check_wifi_shown("timed out");

	/* 6. the scan results cannot be read once: the list stays */
	SUP.hung = 1;
	sup_event("CTRL-EVENT-SCAN-RESULTS ");
	run_for(10);
	CHECK(tb_networks() == 3);
	run_for(3000);
	check_wifi_shown("unread scan results");
	daemon_stop();
}

/* Every flow is a fresh daemon: a process of its own. */
static void run_flow(const char *name, void (*fn)(const char *),
		     const char *scratch, int *checks, int *failed)
{
	int pfd[2], st = 0;
	pid_t pid;

	if (pipe(pfd) < 0)
		abort();
	fflush(stdout);
	fflush(stderr);
	pid = fork();
	if (pid < 0)
		abort();
	if (pid == 0) {
		int r[2];

		close(pfd[0]);
		fn(scratch);
		r[0] = g_checks;
		r[1] = g_fail;
		if (write(pfd[1], r, sizeof(r)) != (ssize_t)sizeof(r))
			_exit(3);
		close(pfd[1]);
		exit(g_fail ? 1 : 0);
	}
	close(pfd[1]);
	{
		int r[2] = { 0, 0 };
		ssize_t n = read(pfd[0], r, sizeof(r));

		close(pfd[0]);
		waitpid(pid, &st, 0);
		if (n != (ssize_t)sizeof(r) || !WIFEXITED(st) ||
		    (WEXITSTATUS(st) != 0 && !r[1])) {
			fprintf(stderr, "FAIL flow %s: died (status %d)\n",
				name, st);
			r[1]++;
		}
		*checks += r[0];
		*failed += r[1];
		printf("  %-24s %3d checks, %d failed\n", name, r[0], r[1]);
	}
}

int main(int argc, char **argv)
{
	const char *scratch = argc > 1 ? argv[1] : ".";
	int checks = 0, failed = 0;

	g_log_level = getenv("NETMGRD_TEST_LOG") ? LOG_DEBUG : -1;
	run_flow("boot-with-cable", flow_boot_with_cable, scratch, &checks,
		 &failed);
	run_flow("boot-without-cable", flow_boot_without_cable, scratch,
		 &checks, &failed);
	run_flow("overrun-dump", flow_overrun_dump, scratch, &checks,
		 &failed);
	run_flow("kind-learned-later", flow_kind_learned_later, scratch,
		 &checks, &failed);
	run_flow("failed-connects", flow_failed_connects, scratch, &checks,
		 &failed);
	printf("netmgrd flows: %d checks, %d failed\n", checks, failed);
	return failed ? 1 : 0;
}
