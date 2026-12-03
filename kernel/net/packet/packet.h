// LikeOS — packet sockets (AF_PACKET) and classic BPF socket filters
//
// A packet socket sends and receives link-layer frames.  SOCK_RAW frames
// include the Ethernet header, SOCK_DGRAM ones start at the network
// header (the kernel builds the link header on send from the address).
// A socket receives the frames of its protocol (ETH_P_ALL: every frame,
// sent ones too as PACKET_OUTGOING) on its bound interface (or all),
// each with a struct sockaddr_ll naming the interface, the protocol, the
// packet type and the sender's link-layer address.  Creating one needs
// privilege (EPERM).
//
// Taps: the device core calls packet_rcv_tap() for every received
// Ethernet frame (before the protocols see it, PACKET_OTHERHOST frames
// included), packet_rcv_tap_l3() for frames without a link header (the
// loopback device, our own multicast looped back) and packet_xmit_tap()
// for every frame handed to dev_queue_xmit(); each is one load and a
// branch while no packet socket exists (packet_sockets_active).  A frame
// a socket takes is copied (truncated to what its filter keeps) and
// charged to the socket's receive buffer; a full socket drops it and
// counts the drop (PACKET_STATISTICS).
//
// Filters: classic BPF programs (struct sock_filter, up to BPF_MAXINSNS
// instructions) attached with SO_ATTACH_FILTER are validated
// (bpf_classic_check: known opcodes, jumps forward and inside the program,
// scratch memory written before it is read, the last instruction a
// return) and run by an interpreter that bounds every packet access.
// Loads at SKF_AD_OFF read metadata (protocol, packet type, ifindex,
// hardware type, ...), at SKF_NET_OFF / SKF_LL_OFF the network or link
// header.
//
// Lock order: packet_lock (the socket list) -> a socket's s->lock.  The
// filter is replaced and run under packet_lock only, so it needs no
// use count.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_NET_PACKET_H
#define LIKEOS_NET_PACKET_H

#include <kernel/uapi/types.h>
#include <kernel/net/skb.h>
#include <kernel/ke/rcu.h>

#define ETH_P_ALL 0x0003
#define ETH_P_PAE 0x888E
#define ETH_P_802_3_MIN 0x0600

// struct sockaddr_ll and the packet types (PACKET_HOST ... skb.h)
struct sockaddr_ll {
	uint16_t sll_family;
	uint16_t sll_protocol; // network order
	int32_t sll_ifindex;
	uint16_t sll_hatype;
	uint8_t sll_pkttype;
	uint8_t sll_halen;
	uint8_t sll_addr[8];
};

#define SOCKADDR_LL_ADDR_OFF 12 // offsetof(struct sockaddr_ll, sll_addr)

// SOL_PACKET options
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

#define PACKET_MR_MULTICAST 0
#define PACKET_MR_PROMISC 1
#define PACKET_MR_ALLMULTI 2
#define PACKET_MR_UNICAST 3

struct packet_mreq {
	int32_t mr_ifindex;
	uint16_t mr_type;
	uint16_t mr_alen;
	uint8_t mr_address[8];
};

struct tpacket_stats {
	uint32_t tp_packets;
	uint32_t tp_drops;
};

struct tpacket_auxdata {
	uint32_t tp_status;
	uint32_t tp_len;
	uint32_t tp_snaplen;
	uint16_t tp_mac;
	uint16_t tp_net;
	uint16_t tp_vlan_tci;
	uint16_t tp_vlan_tpid;
};

#define TP_STATUS_USER (1 << 0)
#define TPACKET_V1 0
#define TPACKET_V2 1
#define TPACKET_V3 2

/* ===========================================================================
 * Classic BPF
 * ======================================================================== */

struct sock_filter {
	uint16_t code;
	uint8_t jt;
	uint8_t jf;
	uint32_t k;
};

// SO_ATTACH_FILTER's argument (the program pointer is a user address).
struct sock_fprog {
	uint16_t len;
	uint16_t _pad[3];
	uint64_t filter; // struct sock_filter __user *
};

#define BPF_MAXINSNS 4096
#define BPF_MEMWORDS 16

#define BPF_CLASS(code) ((code) & 0x07)
#define BPF_LD 0x00
#define BPF_LDX 0x01
#define BPF_ST 0x02
#define BPF_STX 0x03
#define BPF_ALU 0x04
#define BPF_JMP 0x05
#define BPF_RET 0x06
#define BPF_MISC 0x07
#define BPF_SIZE(code) ((code) & 0x18)
#define BPF_W 0x00
#define BPF_H 0x08
#define BPF_B 0x10
#define BPF_MODE(code) ((code) & 0xe0)
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_IND 0x40
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_MSH 0xa0
#define BPF_OP(code) ((code) & 0xf0)
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR 0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_MOD 0x90
#define BPF_XOR 0xa0
#define BPF_JA 0x00
#define BPF_JEQ 0x10
#define BPF_JGT 0x20
#define BPF_JGE 0x30
#define BPF_JSET 0x40
#define BPF_SRC(code) ((code) & 0x08)
#define BPF_K 0x00
#define BPF_X 0x08
#define BPF_RVAL(code) ((code) & 0x18)
#define BPF_A 0x10
#define BPF_MISCOP(code) ((code) & 0xf8)
#define BPF_TAX 0x00
#define BPF_TXA 0x80

#define SKF_AD_OFF (-0x1000)
#define SKF_AD_PROTOCOL 0
#define SKF_AD_PKTTYPE 4
#define SKF_AD_IFINDEX 8
#define SKF_AD_NLATTR 12
#define SKF_AD_NLATTR_NEST 16
#define SKF_AD_MARK 20
#define SKF_AD_QUEUE 24
#define SKF_AD_HATYPE 28
#define SKF_AD_RXHASH 32
#define SKF_AD_CPU 36
#define SKF_AD_ALU_XOR_X 40
#define SKF_AD_VLAN_TAG 44
#define SKF_AD_VLAN_TAG_PRESENT 48
#define SKF_AD_PAY_OFFSET 52
#define SKF_AD_RANDOM 56
#define SKF_AD_VLAN_TPID 60
#define SKF_AD_MAX 64
#define SKF_NET_OFF (-0x100000)
#define SKF_LL_OFF (-0x200000)

// A validated program.  Replaced and freed under RCU (the taps run it
// in a read-side section).
struct bpf_classic_prog {
	struct rcu_head rcu;
	uint32_t len;
	struct sock_filter insns[];
};

// What a filter sees of a packet.
struct bpf_pkt {
	const uint8_t *data; // where offsets count from
	uint32_t len; // bytes at data (BPF_LEN)
	const uint8_t *mac; // the link header, or NULL (SKF_LL_OFF)
	uint32_t mac_len; // bytes from mac to the end of the packet
	const uint8_t *net; // the network header, or NULL (SKF_NET_OFF)
	uint32_t net_len;
	uint16_t protocol; // ETH_P_* (host order)
	uint8_t pkttype; // PACKET_*
	int ifindex;
	uint16_t hatype; // ARPHRD_*
	uint32_t hash;
	uint32_t mark;
	uint32_t pay_offset; // the transport header, from data
	uint32_t cpu;
	uint32_t random; // a value for SKF_AD_RANDOM
	/* A packet in an skb (linear or not) instead of a buffer: when `skb'
	 * is set, data/mac/net are not used.  The program sees `pre_len'
	 * bytes at `pre' (a made-up link header, or none) followed by the
	 * skb's bytes from offset `skb_off' (len counts that view); loads at
	 * SKF_LL_OFF / SKF_NET_OFF read the skb from offset mac_off /
	 * net_off (-1: none), mac_len / net_len bytes.  Offsets count from
	 * skb->data.  Loads gather the bytes wherever they are. */
	const sk_buff_t *skb;
	uint32_t skb_off;
	const uint8_t *pre;
	uint32_t pre_len;
	int32_t mac_off;
	int32_t net_off;
};

/* Validate `len' instructions: 0, or -EINVAL (length 0 or beyond
 * BPF_MAXINSNS, an unknown opcode, a division by a constant zero, a
 * shift by 32 or more, a scratch index out of range, a jump out of the
 * program, scratch memory read before written, no return at the end). */
int bpf_classic_check(const struct sock_filter *insns, uint32_t len);
/* Run a validated program: the bytes to keep (0: drop).  Bounded: every
 * jump goes forward. */
uint32_t bpf_classic_run(const struct bpf_classic_prog *prog,
			 const struct bpf_pkt *pkt);

#endif // LIKEOS_NET_PACKET_H
