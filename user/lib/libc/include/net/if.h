/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NET_IF_H
#define _NET_IF_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#define IFNAMSIZ 16
#define IF_NAMESIZE IFNAMSIZ

// Interface flags
#define IFF_UP          0x0001
#define IFF_BROADCAST   0x0002
#define IFF_DEBUG       0x0004
#define IFF_LOOPBACK    0x0008
#define IFF_POINTOPOINT 0x0010
#define IFF_NOTRAILERS  0x0020
#define IFF_RUNNING     0x0040
#define IFF_NOARP       0x0080
#define IFF_PROMISC     0x0100
#define IFF_ALLMULTI     0x0200
#define IFF_MASTER      0x0400
#define IFF_SLAVE       0x0800
#define IFF_MULTICAST   0x1000
#define IFF_PORTSEL     0x2000
#define IFF_AUTOMEDIA   0x4000
#define IFF_DYNAMIC     0x8000
/* Reported, never set: the carrier is on (IFF_LOWER_UP), the link is
 * dormant -- up, but waiting for something such as 802.1X authentication
 * before it carries traffic (IFF_DORMANT), the interface echoes what it
 * sends (IFF_ECHO).  IFF_RUNNING is the operational state: up and neither
 * dormant nor without carrier. */
#define IFF_LOWER_UP    0x10000
#define IFF_DORMANT     0x20000
#define IFF_ECHO        0x40000

struct ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        struct { uint16_t sa_family; char sa_data[14]; } ifr_addr;
        struct { uint16_t sa_family; char sa_data[14]; } ifr_dstaddr;
        struct { uint16_t sa_family; char sa_data[14]; } ifr_broadaddr;
        struct { uint16_t sa_family; char sa_data[14]; } ifr_netmask;
        struct { uint16_t sa_family; char sa_data[14]; } ifr_hwaddr;
        short  ifr_flags;
        int    ifr_ifindex;
        int    ifr_metric;
        int    ifr_mtu;
        int    ifr_qlen;
        char   ifr_slave[IFNAMSIZ];
        char   ifr_newname[IFNAMSIZ];
        void  *ifr_data;   /* SIOCETHTOOL and the like: the request record
                            * (any type, so C++ assigns it without a cast) */
    };
};

struct ifconf {
    int   ifc_len;
    union {
        char*         ifc_buf;
        struct ifreq* ifc_req;
    };
};

// Interface name<->index helpers (RFC 3493 §4)
struct if_nameindex {
    unsigned int if_index;
    char*        if_name;
};

unsigned int if_nametoindex(const char* ifname);
char*        if_indextoname(unsigned int ifindex, char* ifname);
struct if_nameindex* if_nameindex(void);
void         if_freenameindex(struct if_nameindex* ptr);

#ifdef __cplusplus
}
#endif

#endif /* _NET_IF_H */
