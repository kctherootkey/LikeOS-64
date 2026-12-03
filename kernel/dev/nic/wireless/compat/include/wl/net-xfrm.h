/* LikeOS wireless compat layer -- IPsec state of a buffer: the network
 * core has no transform framework, so there is nothing to reset.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NET_XFRM_H
#define WL_NET_XFRM_H
#include <wl/compat.h>
#define secpath_reset(skb) do { (void)(skb); } while (0)
#endif /* WL_NET_XFRM_H */
