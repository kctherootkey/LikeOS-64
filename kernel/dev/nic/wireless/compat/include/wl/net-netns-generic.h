/* LikeOS wireless compat layer -- the per-namespace data of a driver (see
 * wl/net-net_namespace.h): one area per registered pernet_operations.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NET_NETNS_GENERIC_H
#define WL_NET_NETNS_GENERIC_H
#include <wl/net-net_namespace.h>

void *wl_net_generic(unsigned int id);
#define net_generic(net, id) ((void)(net), wl_net_generic(id))

#endif /* WL_NET_NETNS_GENERIC_H */
