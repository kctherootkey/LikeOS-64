/*
 * <linux/if_addr.h> -- address messages of rtnetlink (RTM_*ADDR).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_IF_ADDR_H
#define _LIKEOS_UAPI_IF_ADDR_H

#include <linux/types.h>
#include <linux/netlink.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ifaddrmsg {
	__u8 ifa_family;
	__u8 ifa_prefixlen; /* prefix length */
	__u8 ifa_flags; /* IFA_F_* (the low 8 bits; IFA_FLAGS has all) */
	__u8 ifa_scope; /* RT_SCOPE_* */
	__u32 ifa_index; /* interface index */
};

/* IFA_ADDRESS is the prefix address (the peer on a point-to-point link),
 * IFA_LOCAL the local address; on a broadcast link they are equal. */
enum {
	IFA_UNSPEC,
	IFA_ADDRESS,
	IFA_LOCAL,
	IFA_LABEL,
	IFA_BROADCAST,
	IFA_ANYCAST,
	IFA_CACHEINFO,
	IFA_MULTICAST,
	IFA_FLAGS,
	IFA_RT_PRIORITY, /* u32: metric of the prefix route */
	IFA_TARGET_NETNSID,
	IFA_PROTO, /* u8: who added the address */
	IFA_MC_USERS,
	__IFA_MAX,
};

#define IFA_MAX (__IFA_MAX - 1)

#define IFA_F_SECONDARY 0x01
#define IFA_F_TEMPORARY IFA_F_SECONDARY
#define IFA_F_NODAD 0x02
#define IFA_F_OPTIMISTIC 0x04
#define IFA_F_DADFAILED 0x08
#define IFA_F_HOMEADDRESS 0x10
#define IFA_F_DEPRECATED 0x20
#define IFA_F_TENTATIVE 0x40
#define IFA_F_PERMANENT 0x80
#define IFA_F_MANAGETEMPADDR 0x100
#define IFA_F_NOPREFIXROUTE 0x200
#define IFA_F_MCAUTOJOIN 0x400
#define IFA_F_STABLE_PRIVACY 0x800

struct ifa_cacheinfo {
	__u32 ifa_prefered;
	__u32 ifa_valid;
	__u32 cstamp; /* created, hundredths of seconds */
	__u32 tstamp; /* updated, hundredths of seconds */
};

#define IFA_RTA(r) \
	((struct rtattr *)(((char *)(r)) + NLMSG_ALIGN(sizeof(struct ifaddrmsg))))
#define IFA_PAYLOAD(n) NLMSG_PAYLOAD(n, sizeof(struct ifaddrmsg))

#define IFAPROT_UNSPEC 0
#define IFAPROT_KERNEL_LO 1
#define IFAPROT_KERNEL_RA 2
#define IFAPROT_KERNEL_LL 3

#ifdef __cplusplus
}
#endif

#endif /* _LIKEOS_UAPI_IF_ADDR_H */
