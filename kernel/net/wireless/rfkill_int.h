/* LikeOS wireless core -- rfkill: the interface between the switch core
 * (rfkill.c, the driver API of <wl/rfkill.h>) and the /dev/rfkill device
 * (rfkill_dev.c).  Plain types only: rfkill_dev.c is built without the
 * wireless compat headers.
 *
 * Locking: the core's mutex (rfkill_core_lock) serialises the device list,
 * every event and the reader list of the device.  Events are posted with
 * it held.  Order: core mutex -> rtnl -> wiphy->mtx (a user's soft block
 * reaches cfg80211, which takes rtnl).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_RFKILL_INT_H
#define LIKEOS_NET_WIRELESS_RFKILL_INT_H

#include <kernel/uapi/types.h>

/* the event record (struct rfkill_event_ext of the interface) */
struct rfkill_ev {
	uint32_t idx;
	uint8_t type;
	uint8_t op;
	uint8_t soft;
	uint8_t hard;
	uint8_t hard_block_reasons;
} __attribute__((packed));

#define RFKILL_EV_SIZE_V1 8
#define RFKILL_EV_SIZE_EXT 9

/* the operations of the interface */
#define RFKILL_EV_OP_ADD 0
#define RFKILL_EV_OP_DEL 1
#define RFKILL_EV_OP_CHANGE 2
#define RFKILL_EV_OP_CHANGE_ALL 3

/* core */
void rfkill_core_lock(void);
void rfkill_core_unlock(void);
/* Core lock held: an ADD event for every registered switch. */
void rfkill_core_snapshot(void (*fn)(void *ctx, const struct rfkill_ev *ev),
			  void *ctx);
/* A user's request (write to /dev/rfkill), core lock NOT held.  0 or
 * -EINVAL. */
int rfkill_core_user_change(uint8_t op, uint32_t idx, uint8_t type,
			    uint8_t soft);

/* device: with the core lock held, queue `ev' for every reader */
void rfkill_dev_post(const struct rfkill_ev *ev);
int rfkill_dev_init(void);

#endif /* LIKEOS_NET_WIRELESS_RFKILL_INT_H */
