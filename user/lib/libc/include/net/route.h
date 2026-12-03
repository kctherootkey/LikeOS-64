/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NET_ROUTE_H
#define _NET_ROUTE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/socket.h>

/* Route flags */
#define RTF_UP          0x0001
#define RTF_GATEWAY     0x0002
#define RTF_HOST        0x0004
#define RTF_REINSTATE   0x0008
#define RTF_DYNAMIC     0x0010
#define RTF_MODIFIED    0x0020
#define RTF_DEFAULT     0x8000

struct rtentry {
    struct sockaddr rt_dst;
    struct sockaddr rt_gateway;
    struct sockaddr rt_genmask;
    short           rt_flags;
    int             rt_metric;
    char*           rt_dev;
};

/* ARP flags */
#define ATF_COM     0x02
#define ATF_PERM    0x04

#define IFNAMSIZ 16

/* Also declared by <net/if_arp.h>; whichever comes first defines it. */
#ifndef _LIKEOS_ARPREQ_DEFINED
#define _LIKEOS_ARPREQ_DEFINED
struct arpreq {
    struct sockaddr arp_pa;
    struct sockaddr arp_ha;
    int             arp_flags;
    struct sockaddr arp_netmask;
    char            arp_dev[IFNAMSIZ];
};
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NET_ROUTE_H */
