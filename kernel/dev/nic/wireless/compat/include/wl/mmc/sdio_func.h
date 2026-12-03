/* LikeOS wireless compat layer -- SDIO functions.  There is no SDIO bus
 * here: the type exists for code that names it (the Broadcom backplane
 * buses keep an SDIO host pointer); nothing is ever probed on it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_MMC_SDIO_FUNC_H
#define WL_MMC_SDIO_FUNC_H

#include <wl/compat.h>

struct sdio_func {
	struct device dev;
	unsigned int num;
	u16 vendor;
	u16 device;
};

#endif /* WL_MMC_SDIO_FUNC_H */
