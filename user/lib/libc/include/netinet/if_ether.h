/*
 * <netinet/if_ether.h> -- Ethernet ARP packets.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NETINET_IF_ETHER_H
#define _NETINET_IF_ETHER_H

#include <stdint.h>
#include <linux/if_ether.h>
#include <net/ethernet.h>
#include <net/if_arp.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An Ethernet/IPv4 ARP packet (RFC 826). */
struct ether_arp {
	struct arphdr ea_hdr;
	uint8_t arp_sha[ETH_ALEN]; /* sender hardware address */
	uint8_t arp_spa[4]; /* sender protocol address */
	uint8_t arp_tha[ETH_ALEN]; /* target hardware address */
	uint8_t arp_tpa[4]; /* target protocol address */
};
#define arp_hrd ea_hdr.ar_hrd
#define arp_pro ea_hdr.ar_pro
#define arp_hln ea_hdr.ar_hln
#define arp_pln ea_hdr.ar_pln
#define arp_op ea_hdr.ar_op

/* The Ethernet group address of an IPv4 multicast group (RFC 1112). */
#define ETHER_MAP_IP_MULTICAST(ipaddr, enaddr)                          \
	do {                                                            \
		(enaddr)[0] = 0x01;                                     \
		(enaddr)[1] = 0x00;                                     \
		(enaddr)[2] = 0x5e;                                     \
		(enaddr)[3] = ((uint8_t *)(ipaddr))[1] & 0x7f;          \
		(enaddr)[4] = ((uint8_t *)(ipaddr))[2];                 \
		(enaddr)[5] = ((uint8_t *)(ipaddr))[3];                 \
	} while (0)

#ifdef __cplusplus
}
#endif

#endif /* _NETINET_IF_ETHER_H */
