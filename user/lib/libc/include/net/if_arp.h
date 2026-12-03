/*
 * <net/if_arp.h> -- ARP: hardware types, opcodes, the packet header and
 * the ARP table ioctl request.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NET_IF_ARP_H
#define _NET_IF_ARP_H

#include <stdint.h>
#include <sys/socket.h>
#include <linux/if_arp.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_ADDR_LEN 7

/* SIOCSARP / SIOCGARP / SIOCDARP (also declared by <net/route.h>). */
#ifndef _LIKEOS_ARPREQ_DEFINED
#define _LIKEOS_ARPREQ_DEFINED
struct arpreq {
	struct sockaddr arp_pa; /* protocol address */
	struct sockaddr arp_ha; /* hardware address */
	int arp_flags; /* ATF_* */
	struct sockaddr arp_netmask;
	char arp_dev[16];
};
#endif

struct arpreq_old {
	struct sockaddr arp_pa;
	struct sockaddr arp_ha;
	int arp_flags;
	struct sockaddr arp_netmask;
};

#define ARPD_UPDATE 0x01
#define ARPD_LOOKUP 0x02
#define ARPD_FLUSH 0x03

struct arpd_request {
	unsigned short int req;
	uint32_t ip;
	unsigned long int dev;
	unsigned long int stamp;
	unsigned long int updated;
	unsigned char ha[MAX_ADDR_LEN];
};

#ifdef __cplusplus
}
#endif

#endif /* _NET_IF_ARP_H */
