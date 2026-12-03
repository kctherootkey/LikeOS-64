/*
 * <linux/filter.h> -- classic BPF socket filters (SO_ATTACH_FILTER).
 *
 * A filter is a program of struct sock_filter instructions run on every
 * packet a socket would receive; it returns how many bytes of the packet
 * to keep (0: drop it).  Loads at the SKF_AD_OFF offsets read packet
 * metadata (protocol, packet type, interface index, ...); SKF_NET_OFF and
 * SKF_LL_OFF address the network and link-layer headers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_FILTER_H
#define _LIKEOS_UAPI_FILTER_H

#include <linux/types.h>
#include <linux/bpf_common.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BPF_MAJOR_VERSION 1
#define BPF_MINOR_VERSION 1

struct sock_filter {
	__u16 code; /* opcode */
	__u8 jt; /* jump if true */
	__u8 jf; /* jump if false */
	__u32 k; /* generic field */
};

struct sock_fprog {
	unsigned short len; /* number of instructions */
	struct sock_filter *filter;
};

/* ret: the source of the return value. */
#define BPF_RVAL(code) ((code) & 0x18)
#define BPF_A 0x10

/* misc: register transfers. */
#define BPF_MISCOP(code) ((code) & 0xf8)
#define BPF_TAX 0x00
#define BPF_TXA 0x80

#ifndef BPF_STMT
#define BPF_STMT(code, k) { (unsigned short)(code), 0, 0, k }
#endif
#ifndef BPF_JUMP
#define BPF_JUMP(code, k, jt, jf) { (unsigned short)(code), jt, jf, k }
#endif

#define BPF_MEMWORDS 16 /* scratch memory words */

/* Ancillary data loads: k = SKF_AD_OFF + one of these. */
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

#define BPF_NET_OFF SKF_NET_OFF
#define BPF_LL_OFF SKF_LL_OFF

#ifdef __cplusplus
}
#endif

#endif /* _LIKEOS_UAPI_FILTER_H */
