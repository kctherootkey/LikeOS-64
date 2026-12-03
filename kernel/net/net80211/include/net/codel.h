/* LikeOS wireless API header -- the CoDel time type the SoftMAC driver
 * interface uses in struct ieee80211_tx_info (net80211's own queue
 * management lives in kernel/net/net80211/tx.c).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef __NET_SCHED_CODEL_H
#define __NET_SCHED_CODEL_H

#include <wl/types.h>

/* time in units of 1024 ns, as the classic CoDel code keeps it */
typedef u32 codel_time_t;
typedef s32 codel_tdiff_t;
#define CODEL_SHIFT 10
#define MS2TIME(a) ((codel_time_t)(((u64)(a) * 1000000ULL) >> CODEL_SHIFT))

#endif
