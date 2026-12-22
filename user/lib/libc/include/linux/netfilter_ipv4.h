/*
 * <linux/netfilter_ipv4.h> -- the IPv4 packet-filter socket option names.
 *
 * There is no packet filter here: getsockopt(SOL_IP, SO_ORIGINAL_DST)
 * fails with ENOPROTOOPT.  The name is defined for transparent proxies that
 * ask for the pre-redirect destination where it exists.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_NETFILTER_IPV4_H
#define _LINUX_NETFILTER_IPV4_H

#define SO_ORIGINAL_DST 80

#endif /* _LINUX_NETFILTER_IPV4_H */
