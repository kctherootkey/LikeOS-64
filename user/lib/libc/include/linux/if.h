/*
 * <linux/if.h> -- interface flags, operational states and link modes.
 *
 * The interface request structures and the IFF_* flags are those of
 * <net/if.h>; this header adds the RFC 2863 operational states reported
 * as IFLA_OPERSTATE and the link modes set with IFLA_LINKMODE.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_IF_H
#define _LIKEOS_UAPI_IF_H

#include <net/if.h>
#include <linux/types.h>
#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IFALIASZ 256
#define ALTIFNAMSIZ 128

#define IFF_VOLATILE                                                     \
	(IFF_LOOPBACK | IFF_POINTOPOINT | IFF_BROADCAST | IFF_ECHO |     \
	 IFF_MASTER | IFF_SLAVE | IFF_RUNNING | IFF_LOWER_UP | IFF_DORMANT)

#define IF_GET_IFACE 0x0001
#define IF_GET_PROTO 0x0002

/* RFC 2863 operational status (IFLA_OPERSTATE). */
enum {
	IF_OPER_UNKNOWN,
	IF_OPER_NOTPRESENT,
	IF_OPER_DOWN,
	IF_OPER_LOWERLAYERDOWN,
	IF_OPER_TESTING,
	IF_OPER_DORMANT,
	IF_OPER_UP,
};

/* Link modes (IFLA_LINKMODE). */
enum {
	IF_LINK_MODE_DEFAULT,
	IF_LINK_MODE_DORMANT, /* the link goes up as dormant, user space
			       * sets it up (802.1X supplicants) */
	IF_LINK_MODE_TESTING,
};

#ifdef __cplusplus
}
#endif

#endif /* _LIKEOS_UAPI_IF_H */
