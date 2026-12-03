/* LikeOS wireless compat layer -- watchdog devices.  There is no watchdog
 * framework here; the type exists for structures that embed one (the
 * Broadcom router SoC watchdog in bcm47xx_wdt.h, never registered on PCI
 * cards).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_WATCHDOG_H
#define WL_WATCHDOG_H

#include <wl/compat.h>

struct watchdog_device {
	unsigned int timeout;
	unsigned int min_timeout;
	unsigned int max_timeout;
	void *driver_data;
};

#endif /* WL_WATCHDOG_H */
