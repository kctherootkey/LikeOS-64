/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_SSB_EMBEDDED_H_
#define WL_SSB_EMBEDDED_H_
/* LikeOS: self-contained (the compat header test includes each header
 * alone with -Wextra; the inline stubs of features switched off here only
 * name their parameters) */
#include <wl/compat.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <wl/types.h>
#include <wl/ssb/ssb.h>


extern int ssb_watchdog_timer_set(struct ssb_bus *bus, u32 ticks);

/* Generic GPIO API */
u32 ssb_gpio_in(struct ssb_bus *bus, u32 mask);
u32 ssb_gpio_out(struct ssb_bus *bus, u32 mask, u32 value);
u32 ssb_gpio_outen(struct ssb_bus *bus, u32 mask, u32 value);
u32 ssb_gpio_control(struct ssb_bus *bus, u32 mask, u32 value);
u32 ssb_gpio_intmask(struct ssb_bus *bus, u32 mask, u32 value);
u32 ssb_gpio_polarity(struct ssb_bus *bus, u32 mask, u32 value);

#pragma GCC diagnostic pop /* LikeOS */
#endif /* WL_SSB_EMBEDDED_H_ */
