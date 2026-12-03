/* LikeOS wireless compat layer -- netlink and generic netlink for the
 * wireless API headers and drivers: the kernel's own netlink API
 * (kernel/net/netlink/netlink.h, genetlink.h), which already carries the
 * conventional names (nla_put_*, nlmsg_*, genlmsg_*, struct
 * netlink_ext_ack ...).  Served for the conventional netlink, net/netlink and
 * net/genetlink headers (rewritten to <wl/netlink.h>, <wl/genetlink.h>).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NETLINK_H
#define WL_NETLINK_H

#include <wl/compat.h>
#ifndef WL_HOST_NO_NET
#include <kernel/net/netlink/netlink.h>
#include <kernel/net/netlink/genetlink.h>
#endif

#ifndef GENLMSG_DEFAULT_SIZE
#define GENLMSG_DEFAULT_SIZE (NLMSG_DEFAULT_SIZE - GENL_HDRLEN)
#endif

#endif /* WL_NETLINK_H */
