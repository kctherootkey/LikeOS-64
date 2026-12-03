/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BCM47XX_WDT_H_
#define WL_BCM47XX_WDT_H_
/* LikeOS: self-contained (the compat header test includes each header
 * alone with -Wextra; the inline stubs of features switched off here only
 * name their parameters) */
#include <wl/compat.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <wl/timer.h>
#include <wl/types.h>
#include <wl/watchdog.h>


struct bcm47xx_wdt {
	u32 (*timer_set)(struct bcm47xx_wdt *, u32);
	u32 (*timer_set_ms)(struct bcm47xx_wdt *, u32);
	u32 max_timer_ms;

	void *driver_data;

	struct watchdog_device wdd;

	struct timer_list soft_timer;
	atomic_t soft_ticks;
};

static inline void *bcm47xx_wdt_get_drvdata(struct bcm47xx_wdt *wdt)
{
	return wdt->driver_data;
}
#pragma GCC diagnostic pop /* LikeOS */
#endif /* WL_BCM47XX_WDT_H_ */
