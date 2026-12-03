/* The system-call boundary of the real-program harness (host/test-wifi.sh
 * wpa): wpa_supplicant and hostapd, built from the ports' sources as shared
 * objects with their socket calls wrapped (-Wl,--wrap=socket,...), reach
 * the kernel's netlink stack here instead of the build host's.
 *
 *   - AF_NETLINK sockets are kernel sockets (host/wifi/hsock.c over the
 *     real af_netlink.c, generic netlink, nl80211 and rtnetlink).  The
 *     program gets an eventfd as the descriptor: it is readable exactly
 *     while the kernel socket is (the kernel's wake-ups and every call
 *     re-evaluate it), so the programs' event loops (epoll) see the kernel
 *     socket's readiness;
 *   - a blocking receive waits for the kernel socket; one that waits for
 *     a long time waits for an answer the kernel never sends -- what
 *     leaves a program hanging on the real system -- and stops the run
 *     with the requests last sent on that socket;
 *   - AF_PACKET sockets are accepted and stay silent (both programs use
 *     the nl80211 control port for EAPOL here);
 *   - the interface ioctls and if_nametoindex()/if_indextoname() go to the
 *     kernel's device registry;
 *   - /sys and /dev/rfkill do not exist (the harness's host has its own),
 *     except a wiphy's index file, answered by the wireless core.
 * Everything else is the host's.
 *
 * Copyright (C) 2026 The LikeOS Project */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wpa_shim.h"

/* the netlink message header (the established layout) */
struct nlmsghdr {
	uint32_t nlmsg_len;
	uint16_t nlmsg_type;
	uint16_t nlmsg_flags;
	uint32_t nlmsg_seq;
	uint32_t nlmsg_pid;
};
#define NLMSG_HDRLEN 16
#define GENL_HDRLEN 4
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif

/* the kernel side, renamed (k_) */
struct kmsghdr {
	void *msg_name;
	uint32_t msg_namelen;
	struct iovec *msg_iov;
	int msg_iovlen;
	void *msg_control;
	size_t msg_controllen;
	int msg_flags;
};
struct kifreq { /* the kernel's struct ifreq: the name, a 16-byte union */
	char kname[16];
	unsigned char ku[16];
};
void k_hs_set_wake_hook(void (*fn)(int idx));
int k_hs_socket(int domain, int type, int protocol);
int k_hs_close(int idx);
int k_hs_bind(int idx, const void *addr, unsigned len);
int k_hs_connect(int idx, const void *addr, unsigned len);
int k_hs_getname(int idx, void *addr, unsigned *len, int peer);
int k_hs_setsockopt(int idx, int level, int name, const void *val,
		    unsigned len);
int k_hs_getsockopt(int idx, int level, int name, void *val, unsigned *len);
long k_hs_sendmsg(int idx, struct kmsghdr *m, int flags);
long k_hs_recvmsg(int idx, struct kmsghdr *m, int flags);
void k_hs_set_nonblock(int idx, int on);
int k_hs_readable(int idx);
int k_hs_ifindex(const char *name);
int k_hs_ifname(int ifindex, char *name);
int k_hs_ioctl(unsigned long req, struct kifreq *ifr);
int k_twpa_phy_index(const char *name);

int __real_socket(int, int, int);
int __real_bind(int, const struct sockaddr *, socklen_t);
int __real_connect(int, const struct sockaddr *, socklen_t);
int __real_getsockname(int, struct sockaddr *, socklen_t *);
int __real_getpeername(int, struct sockaddr *, socklen_t *);
int __real_setsockopt(int, int, int, const void *, socklen_t);
int __real_getsockopt(int, int, int, void *, socklen_t *);
ssize_t __real_sendmsg(int, const struct msghdr *, int);
ssize_t __real_recvmsg(int, struct msghdr *, int);
ssize_t __real_sendto(int, const void *, size_t, int, const struct sockaddr *,
		      socklen_t);
ssize_t __real_recvfrom(int, void *, size_t, int, struct sockaddr *,
			socklen_t *);
ssize_t __real_send(int, const void *, size_t, int);
ssize_t __real_recv(int, void *, size_t, int);
int __real_close(int);
int __real_fcntl(int, int, ...);
int __real_ioctl(int, unsigned long, ...);
ssize_t __real_read(int, void *, size_t);
ssize_t __real_write(int, const void *, size_t);
unsigned int __real_if_nametoindex(const char *);
char *__real_if_indextoname(unsigned int, char *);
char *__real_realpath(const char *, char *);
ssize_t __real_readlink(const char *, char *, size_t);
int __real_open(const char *, int, ...);

#define MAXFD 4096
#define LOGN 6

enum { F_NONE, F_NL, F_PKT };

struct fent {
	int kind;
	int idx; /* the kernel socket */
	int nonblock;
	int signalled; /* the eventfd holds a count */
	int proto;
	char owner[24];
	/* the last requests sent: type, flags, seq, generic command */
	struct {
		uint16_t type, flags;
		uint32_t seq;
		uint8_t cmd;
	} log[LOGN];
	int nlog;
};

static struct fent g_fd[MAXFD];
static int g_idx2fd[256];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread const char *t_prog = "test";
int shim_hang_seconds = 20;

void shim_set_program(const char *name)
{
	t_prog = name;
}

static struct fent *fent_of(int fd)
{
	if (fd < 0 || fd >= MAXFD || g_fd[fd].kind == F_NONE)
		return NULL;
	return &g_fd[fd];
}

/* The eventfd follows the kernel socket's readiness. */
static void sync_fd(int fd)
{
	struct fent *e;
	int ready;

	pthread_mutex_lock(&g_mu);
	e = fent_of(fd);
	if (!e || e->kind != F_NL) {
		pthread_mutex_unlock(&g_mu);
		return;
	}
	ready = k_hs_readable(e->idx);
	if (ready && !e->signalled) {
		uint64_t one = 1;

		if (__real_write(fd, &one, sizeof(one)) == sizeof(one))
			e->signalled = 1;
	} else if (!ready && e->signalled) {
		uint64_t v;

		if (__real_read(fd, &v, sizeof(v)) == sizeof(v))
			e->signalled = 0;
	}
	pthread_mutex_unlock(&g_mu);
}

static void wake_hook(int idx)
{
	if (idx >= 0 && idx < 256 && g_idx2fd[idx] > 0)
		sync_fd(g_idx2fd[idx]);
}

void shim_init(void)
{
	k_hs_set_wake_hook(wake_hook);
}

static int kret(long r)
{
	if (r < 0) {
		errno = (int)-r;
		return -1;
	}
	return (int)r;
}

int __wrap_socket(int domain, int type, int protocol)
{
	int flags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
	int base = type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
	int idx = -1, fd;

	if (domain != AF_NETLINK && domain != AF_PACKET)
		return __real_socket(domain, type, protocol);
	if (domain == AF_NETLINK) {
		idx = k_hs_socket(domain, base, protocol);
		if (idx < 0)
			return kret(idx);
	} else if (base != SOCK_RAW && base != SOCK_DGRAM) {
		errno = ESOCKTNOSUPPORT;
		return -1;
	}
	fd = eventfd(0, EFD_NONBLOCK | ((flags & SOCK_CLOEXEC) ? EFD_CLOEXEC : 0));
	if (fd < 0 || fd >= MAXFD) {
		if (idx >= 0)
			k_hs_close(idx);
		if (fd >= 0)
			__real_close(fd);
		errno = EMFILE;
		return -1;
	}
	pthread_mutex_lock(&g_mu);
	memset(&g_fd[fd], 0, sizeof(g_fd[fd]));
	g_fd[fd].kind = domain == AF_NETLINK ? F_NL : F_PKT;
	g_fd[fd].idx = idx;
	g_fd[fd].proto = protocol;
	g_fd[fd].nonblock = !!(flags & SOCK_NONBLOCK);
	snprintf(g_fd[fd].owner, sizeof(g_fd[fd].owner), "%s", t_prog);
	if (idx >= 0 && idx < 256)
		g_idx2fd[idx] = fd;
	pthread_mutex_unlock(&g_mu);
	if (idx >= 0)
		k_hs_set_nonblock(idx, g_fd[fd].nonblock);
	return fd;
}

int __wrap_close(int fd)
{
	struct fent *e = fent_of(fd);

	if (e) {
		int idx = -1;

		/* unmapped first: the release wakes (wake_hook) */
		pthread_mutex_lock(&g_mu);
		if (e->kind == F_NL) {
			idx = e->idx;
			if (idx >= 0 && idx < 256)
				g_idx2fd[idx] = 0;
		}
		e->kind = F_NONE;
		pthread_mutex_unlock(&g_mu);
		if (idx >= 0)
			k_hs_close(idx);
	}
	return __real_close(fd);
}

int __wrap_bind(int fd, const struct sockaddr *a, socklen_t l)
{
	struct fent *e = fent_of(fd);

	if (!e)
		return __real_bind(fd, a, l);
	if (e->kind == F_PKT)
		return 0;
	return kret(k_hs_bind(e->idx, a, l));
}

int __wrap_connect(int fd, const struct sockaddr *a, socklen_t l)
{
	struct fent *e = fent_of(fd);

	if (!e)
		return __real_connect(fd, a, l);
	if (e->kind == F_PKT)
		return 0;
	return kret(k_hs_connect(e->idx, a, l));
}

int __wrap_getsockname(int fd, struct sockaddr *a, socklen_t *l)
{
	struct fent *e = fent_of(fd);
	unsigned n;
	int r;

	if (!e)
		return __real_getsockname(fd, a, l);
	if (e->kind == F_PKT) {
		errno = EOPNOTSUPP;
		return -1;
	}
	n = *l;
	r = k_hs_getname(e->idx, a, &n, 0);
	if (r == 0)
		*l = n;
	return kret(r);
}

int __wrap_getpeername(int fd, struct sockaddr *a, socklen_t *l)
{
	struct fent *e = fent_of(fd);
	unsigned n;
	int r;

	if (!e)
		return __real_getpeername(fd, a, l);
	if (e->kind == F_PKT) {
		errno = ENOTCONN;
		return -1;
	}
	n = *l;
	r = k_hs_getname(e->idx, a, &n, 1);
	if (r == 0)
		*l = n;
	return kret(r);
}

int __wrap_setsockopt(int fd, int level, int name, const void *v, socklen_t l)
{
	struct fent *e = fent_of(fd);
	int r;

	if (!e)
		return __real_setsockopt(fd, level, name, v, l);
	if (e->kind == F_PKT)
		return 0;
	r = k_hs_setsockopt(e->idx, level, name, v, l);
	sync_fd(fd);
	return kret(r);
}

int __wrap_getsockopt(int fd, int level, int name, void *v, socklen_t *l)
{
	struct fent *e = fent_of(fd);
	unsigned n;
	int r;

	if (!e)
		return __real_getsockopt(fd, level, name, v, l);
	if (e->kind == F_PKT) {
		errno = ENOPROTOOPT;
		return -1;
	}
	n = *l;
	r = k_hs_getsockopt(e->idx, level, name, v, &n);
	if (r == 0)
		*l = n;
	return kret(r);
}

static void log_request(struct fent *e, const struct msghdr *m)
{
	unsigned char head[NLMSG_HDRLEN + GENL_HDRLEN];
	size_t got = 0;

	for (size_t i = 0; i < m->msg_iovlen && got < sizeof(head); i++) {
		size_t n = m->msg_iov[i].iov_len;

		if (n > sizeof(head) - got)
			n = sizeof(head) - got;
		memcpy(head + got, m->msg_iov[i].iov_base, n);
		got += n;
	}
	if (got >= NLMSG_HDRLEN) {
		const struct nlmsghdr *h = (const void *)head;
		int k = e->nlog++ % LOGN;

		e->log[k].type = h->nlmsg_type;
		e->log[k].flags = h->nlmsg_flags;
		e->log[k].seq = h->nlmsg_seq;
		e->log[k].cmd = got > NLMSG_HDRLEN ? head[NLMSG_HDRLEN] : 0;
	}
}

static void to_k(const struct msghdr *m, struct kmsghdr *k)
{
	k->msg_name = m->msg_name;
	k->msg_namelen = m->msg_namelen;
	k->msg_iov = m->msg_iov;
	k->msg_iovlen = (int)m->msg_iovlen;
	k->msg_control = m->msg_control;
	k->msg_controllen = m->msg_controllen;
	k->msg_flags = 0;
}

ssize_t __wrap_sendmsg(int fd, const struct msghdr *m, int flags)
{
	struct fent *e = fent_of(fd);
	struct kmsghdr k;
	size_t total = 0;
	long r;

	if (!e)
		return __real_sendmsg(fd, m, flags);
	for (size_t i = 0; i < m->msg_iovlen; i++)
		total += m->msg_iov[i].iov_len;
	if (e->kind == F_PKT)
		return (ssize_t)total;
	log_request(e, m);
	to_k(m, &k);
	r = k_hs_sendmsg(e->idx, &k, flags);
	sync_fd(fd);
	return kret(r);
}

static void hang_report(int fd, struct fent *e)
{
	fprintf(stderr,
		"\nHANG: %s waited %d s on netlink socket fd %d (protocol %d) for "
		"an answer the kernel never sent; its last requests:\n",
		e->owner, shim_hang_seconds, fd, e->proto);
	for (int i = 0; i < LOGN && i < e->nlog; i++) {
		int k = (e->nlog - 1 - i) % LOGN;

		fprintf(stderr,
			"  type %u flags 0x%x seq %u cmd %u\n",
			e->log[k].type, e->log[k].flags, e->log[k].seq,
			e->log[k].cmd);
	}
	fflush(stderr);
	abort();
}

ssize_t __wrap_recvmsg(int fd, struct msghdr *m, int flags)
{
	struct fent *e = fent_of(fd);
	struct timespec t0, t;
	struct kmsghdr k;
	long r;

	if (!e)
		return __real_recvmsg(fd, m, flags);
	if (e->kind == F_PKT) {
		errno = EAGAIN;
		return -1;
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };

		to_k(m, &k);
		r = k_hs_recvmsg(e->idx, &k, flags | MSG_DONTWAIT);
		sync_fd(fd);
		if (r >= 0) {
			m->msg_namelen = k.msg_namelen;
			m->msg_controllen = k.msg_controllen;
			m->msg_flags = k.msg_flags;
			return r;
		}
		if (r != -EAGAIN || e->nonblock || (flags & MSG_DONTWAIT))
			return kret(r);
		clock_gettime(CLOCK_MONOTONIC, &t);
		if (t.tv_sec - t0.tv_sec >= shim_hang_seconds)
			hang_report(fd, e);
		(void)poll(&p, 1, 50);
	}
}

ssize_t __wrap_sendto(int fd, const void *buf, size_t len, int flags,
		      const struct sockaddr *a, socklen_t l)
{
	struct iovec iov = { (void *)buf, len };
	struct msghdr m;

	if (!fent_of(fd))
		return __real_sendto(fd, buf, len, flags, a, l);
	memset(&m, 0, sizeof(m));
	m.msg_name = (void *)a;
	m.msg_namelen = a ? l : 0;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	return __wrap_sendmsg(fd, &m, flags);
}

ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags)
{
	if (!fent_of(fd))
		return __real_send(fd, buf, len, flags);
	return __wrap_sendto(fd, buf, len, flags, NULL, 0);
}

ssize_t __wrap_recvfrom(int fd, void *buf, size_t len, int flags,
			struct sockaddr *a, socklen_t *l)
{
	struct iovec iov = { buf, len };
	struct msghdr m;
	ssize_t r;

	if (!fent_of(fd))
		return __real_recvfrom(fd, buf, len, flags, a, l);
	memset(&m, 0, sizeof(m));
	m.msg_name = a;
	m.msg_namelen = a && l ? *l : 0;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	r = __wrap_recvmsg(fd, &m, flags);
	if (r >= 0 && a && l)
		*l = m.msg_namelen;
	return r;
}

ssize_t __wrap_recv(int fd, void *buf, size_t len, int flags)
{
	if (!fent_of(fd))
		return __real_recv(fd, buf, len, flags);
	return __wrap_recvfrom(fd, buf, len, flags, NULL, NULL);
}

ssize_t __wrap_read(int fd, void *buf, size_t len)
{
	if (!fent_of(fd))
		return __real_read(fd, buf, len);
	return __wrap_recvfrom(fd, buf, len, 0, NULL, NULL);
}

ssize_t __wrap_write(int fd, const void *buf, size_t len)
{
	if (!fent_of(fd))
		return __real_write(fd, buf, len);
	return __wrap_sendto(fd, buf, len, 0, NULL, 0);
}

int __wrap_fcntl(int fd, int cmd, ...)
{
	struct fent *e = fent_of(fd);
	va_list ap;
	long arg;

	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);
	if (!e || (cmd != F_GETFL && cmd != F_SETFL))
		return __real_fcntl(fd, cmd, arg);
	if (cmd == F_GETFL)
		return O_RDWR | (e->nonblock ? O_NONBLOCK : 0);
	e->nonblock = !!(arg & O_NONBLOCK);
	if (e->kind == F_NL)
		k_hs_set_nonblock(e->idx, e->nonblock);
	return 0;
}

static int is_if_ioctl(unsigned long req)
{
	return req == SIOCGIFINDEX || req == SIOCGIFNAME ||
	       req == SIOCGIFFLAGS || req == SIOCSIFFLAGS ||
	       req == SIOCGIFHWADDR || req == SIOCSIFHWADDR ||
	       req == SIOCGIFMTU;
}

int __wrap_ioctl(int fd, unsigned long req, ...)
{
	struct ifreq *ifr;
	struct kifreq k;
	va_list ap;
	int r;

	va_start(ap, req);
	ifr = va_arg(ap, struct ifreq *);
	va_end(ap);
	if (!is_if_ioctl(req))
		return __real_ioctl(fd, req, ifr);
	memset(&k, 0, sizeof(k));
	memcpy(k.kname, ifr->ifr_name, IFNAMSIZ);
	memcpy(k.ku, &ifr->ifr_ifru, sizeof(k.ku));
	r = k_hs_ioctl(req, &k);
	if (r == 0) {
		memcpy(ifr->ifr_name, k.kname, IFNAMSIZ);
		memcpy(&ifr->ifr_ifru, k.ku, sizeof(k.ku));
	}
	return kret(r);
}

unsigned int __wrap_if_nametoindex(const char *name)
{
	int i = k_hs_ifindex(name);

	if (i <= 0)
		errno = ENODEV;
	return i > 0 ? (unsigned)i : 0;
}

char *__wrap_if_indextoname(unsigned int i, char *name)
{
	if (k_hs_ifname((int)i, name) < 0) {
		errno = ENXIO;
		return NULL;
	}
	return name;
}

/* The harness's host has its own /sys and /dev/rfkill: not ours. */
char *__wrap_realpath(const char *path, char *out)
{
	if (!strncmp(path, "/sys/", 5)) {
		errno = ENOENT;
		return NULL;
	}
	return __real_realpath(path, out);
}

ssize_t __wrap_readlink(const char *path, char *buf, size_t len)
{
	if (!strncmp(path, "/sys/", 5)) {
		errno = ENOENT;
		return -1;
	}
	return __real_readlink(path, buf, len);
}

int __wrap_open(const char *path, int flags, ...)
{
	va_list ap;
	int mode;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);
	/* a wiphy's index, as /sys/class/ieee80211/<phy>/index gives it
	 * (what iw reads to turn a phy name into an index) */
	if (!strncmp(path, "/sys/class/ieee80211/", 21)) {
		char name[64], text[32];
		const char *e = strchr(path + 21, '/');
		size_t n = e ? (size_t)(e - (path + 21)) : 0;
		int idx, fd;

		if (!e || strcmp(e, "/index") || n == 0 || n >= sizeof(name)) {
			errno = ENOENT;
			return -1;
		}
		memcpy(name, path + 21, n);
		name[n] = 0;
		idx = k_twpa_phy_index(name);
		if (idx < 0) {
			errno = ENOENT;
			return -1;
		}
		fd = memfd_create("index", MFD_CLOEXEC);
		if (fd < 0)
			return -1;
		n = (size_t)snprintf(text, sizeof(text), "%d\n", idx);
		if (__real_write(fd, text, n) != (ssize_t)n ||
		    lseek(fd, 0, SEEK_SET) != 0) {
			__real_close(fd);
			errno = EIO;
			return -1;
		}
		return fd;
	}
	if (!strncmp(path, "/sys/", 5) || !strcmp(path, "/dev/rfkill")) {
		errno = ENOENT;
		return -1;
	}
	return __real_open(path, flags, mode);
}
