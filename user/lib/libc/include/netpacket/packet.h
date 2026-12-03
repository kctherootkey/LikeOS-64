/*
 * <netpacket/packet.h> -- packet sockets (AF_PACKET).
 *
 * A packet socket sends and receives link-layer frames: SOCK_RAW with the
 * link-layer header, SOCK_DGRAM without it (the kernel builds it from the
 * address).  struct sockaddr_ll names the interface, protocol, packet
 * type and link-layer address of a frame.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NETPACKET_PACKET_H
#define _NETPACKET_PACKET_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#ifndef _LIKEOS_SOCKADDR_LL_DEFINED
#define _LIKEOS_SOCKADDR_LL_DEFINED

struct sockaddr_ll {
	unsigned short sll_family; /* AF_PACKET */
	unsigned short sll_protocol; /* ETH_P_*, network byte order */
	int sll_ifindex; /* interface index, 0: any */
	unsigned short sll_hatype; /* ARPHRD_* */
	unsigned char sll_pkttype; /* PACKET_* */
	unsigned char sll_halen; /* length of sll_addr */
	unsigned char sll_addr[8]; /* link-layer address */
};

/* Packet types (sll_pkttype). */
#define PACKET_HOST 0 /* to us */
#define PACKET_BROADCAST 1 /* to everyone */
#define PACKET_MULTICAST 2 /* to a group */
#define PACKET_OTHERHOST 3 /* to another station */
#define PACKET_OUTGOING 4 /* sent by us */
#define PACKET_LOOPBACK 5 /* multicast/broadcast looped back to us */
#define PACKET_USER 6
#define PACKET_KERNEL 7
#define PACKET_FASTROUTE 6

/* Socket options of SOL_PACKET. */
#define PACKET_ADD_MEMBERSHIP 1
#define PACKET_DROP_MEMBERSHIP 2
#define PACKET_RECV_OUTPUT 3
#define PACKET_RX_RING 5
#define PACKET_STATISTICS 6
#define PACKET_COPY_THRESH 7
#define PACKET_AUXDATA 8
#define PACKET_ORIGDEV 9
#define PACKET_VERSION 10
#define PACKET_HDRLEN 11
#define PACKET_RESERVE 12
#define PACKET_TX_RING 13
#define PACKET_LOSS 14
#define PACKET_VNET_HDR 15
#define PACKET_TX_TIMESTAMP 16
#define PACKET_TIMESTAMP 17
#define PACKET_FANOUT 18
#define PACKET_TX_HAS_OFF 19
#define PACKET_QDISC_BYPASS 20
#define PACKET_ROLLOVER_STATS 21
#define PACKET_FANOUT_DATA 22
#define PACKET_IGNORE_OUTGOING 23
#define PACKET_VNET_HDR_SZ 24

/* PACKET_ADD_MEMBERSHIP / PACKET_DROP_MEMBERSHIP. */
struct packet_mreq {
	int mr_ifindex;
	unsigned short mr_type; /* PACKET_MR_* */
	unsigned short mr_alen;
	unsigned char mr_address[8];
};

#define PACKET_MR_MULTICAST 0
#define PACKET_MR_PROMISC 1
#define PACKET_MR_ALLMULTI 2
#define PACKET_MR_UNICAST 3

#endif /* _LIKEOS_SOCKADDR_LL_DEFINED */

#ifdef __cplusplus
}
#endif

#endif /* _NETPACKET_PACKET_H */
