/* The real-program harness (host/test-wifi.sh wpa): the kernel-side socket
 * layer of host/wifi/hsock.c, and what the socket families compiled
 * unchanged (af_netlink.c, rtnetlink.c) need beyond the kernel shim's
 * prelude.  Force-included into those units and hsock.c.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_HSOCK_H
#define HOST_WIFI_HSOCK_H

#ifndef EPIPE
#define EPIPE 32
#endif
#ifndef ENOPROTOOPT
#define ENOPROTOOPT 92
#endif
#ifndef EPROTONOSUPPORT
#define EPROTONOSUPPORT 93
#endif
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 94
#endif
#ifndef EAFNOSUPPORT
#define EAFNOSUPPORT 97
#endif
#ifndef EADDRINUSE
#define EADDRINUSE 98
#endif
#ifndef ENETUNREACH
#define ENETUNREACH 101
#endif

/* The shim's task has one id: the process id the netlink family takes
 * for a port is that. */
#define tgid id

struct task;
int signal_pending(struct task *t);
struct task *kshim_current_or_null(void);
void kshim_init_main(void);

struct msghdr;
struct ifreq;
void hs_set_wake_hook(void (*fn)(int idx));
int hs_socket(int domain, int type, int protocol);
int hs_close(int idx);
int hs_bind(int idx, const void *addr, unsigned len);
int hs_connect(int idx, const void *addr, unsigned len);
int hs_getname(int idx, void *addr, unsigned *len, int peer);
int hs_setsockopt(int idx, int level, int name, const void *val,
		  unsigned len);
int hs_getsockopt(int idx, int level, int name, void *val, unsigned *len);
long hs_sendmsg(int idx, struct msghdr *m, int flags);
long hs_recvmsg(int idx, struct msghdr *m, int flags);
void hs_set_nonblock(int idx, int on);
int hs_readable(int idx);
int hs_ifindex(const char *name);
int hs_ifname(int ifindex, char *name);
int hs_ioctl(unsigned long req, struct ifreq *ifr);
extern unsigned long long hs_hangs;

#endif
