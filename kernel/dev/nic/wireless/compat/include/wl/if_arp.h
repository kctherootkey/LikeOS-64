/* LikeOS wireless compat layer -- the ARP header (if_arp.h); the ARPHRD_*
 * device types come from wl/compat.h.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_IF_ARP_H
#define WL_IF_ARP_H

#include <wl/compat.h>

#ifndef ARPOP_REQUEST
#define ARPOP_REQUEST 1
#define ARPOP_REPLY 2
#endif

struct arphdr {
	__be16 ar_hrd;
	__be16 ar_pro;
	unsigned char ar_hln;
	unsigned char ar_pln;
	__be16 ar_op;
} __packed;

#endif /* WL_IF_ARP_H */
