/*
 * likeos-compat.h - names libnl's core expects from the system headers that
 * the LikeOS C library does not (yet) carry.  Force-included into every
 * libnl object by Makefile.likeos.
 *
 * Kept local to this port on purpose: other ports test for these names
 * (#ifdef AF_BLUETOOTH ...) to switch on support for socket families LikeOS
 * does not implement, so adding them to <sys/socket.h> would change what
 * those programs build.  Here they only name entries in libnl's
 * family-to-string table (nl_af2str/nl_str2af) and two getaddrinfo() error
 * cases, with the established numbers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_LIBNL_COMPAT_H
#define LIKEOS_LIBNL_COMPAT_H

#include <sys/socket.h>
#include <netdb.h>
/* The protocol table of nl_ether_proto2str() needs ETH_P_*: the classic ARP
 * header pulls them in through the net-device header, the libc's ARP header
 * does not. */
#include <linux/if_ether.h>

/* Address families, with their established numbers. */
#ifndef AF_AX25
#define AF_AX25 3
#endif
#ifndef AF_IPX
#define AF_IPX 4
#endif
#ifndef AF_APPLETALK
#define AF_APPLETALK 5
#endif
#ifndef AF_NETROM
#define AF_NETROM 6
#endif
#ifndef AF_BRIDGE
#define AF_BRIDGE 7
#endif
#ifndef AF_ATMPVC
#define AF_ATMPVC 8
#endif
#ifndef AF_X25
#define AF_X25 9
#endif
#ifndef AF_ROSE
#define AF_ROSE 11
#endif
#ifndef AF_DECnet
#define AF_DECnet 12
#endif
#ifndef AF_NETBEUI
#define AF_NETBEUI 13
#endif
#ifndef AF_SECURITY
#define AF_SECURITY 14
#endif
#ifndef AF_KEY
#define AF_KEY 15
#endif
#ifndef AF_ASH
#define AF_ASH 18
#endif
#ifndef AF_ECONET
#define AF_ECONET 19
#endif
#ifndef AF_ATMSVC
#define AF_ATMSVC 20
#endif
#ifndef AF_SNA
#define AF_SNA 22
#endif
#ifndef AF_IRDA
#define AF_IRDA 23
#endif
#ifndef AF_PPPOX
#define AF_PPPOX 24
#endif
#ifndef AF_WANPIPE
#define AF_WANPIPE 25
#endif
#ifndef AF_LLC
#define AF_LLC 26
#endif
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif

/* getaddrinfo() errors the libc never returns; the numbers are the
 * established ones, which the libc's own EAI_* values leave free. */
#ifndef EAI_NODATA
#define EAI_NODATA (-5)
#endif
#ifndef EAI_ADDRFAMILY
#define EAI_ADDRFAMILY (-9)
#endif

#endif /* LIKEOS_LIBNL_COMPAT_H */
