/* LikeOS wireless compat layer -- the UDP header (udp.h).
 *
 * udp_hdr() is the transport header as the stack set it; a driver that
 * looks at frames it did not build checks that it was set and lies inside
 * the frame (skb_transport_header_was_set(), skb_headlen()).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_UDP_H
#define WL_UDP_H

#include <wl/compat.h>

struct udphdr {
	__be16 source;
	__be16 dest;
	__be16 len;
	__sum16 check;
} __packed;

static inline struct udphdr *udp_hdr(const struct sk_buff *skb)
{
	return (struct udphdr *)skb_transport_header(skb);
}

#endif /* WL_UDP_H */
