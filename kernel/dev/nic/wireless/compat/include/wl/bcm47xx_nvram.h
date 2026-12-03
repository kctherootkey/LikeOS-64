/* LikeOS wireless compat layer -- the NVRAM of Broadcom router SoCs
 * (BCM47xx/BCM53xx).  Not present on this system: every lookup fails,
 * drivers fall back to their NVRAM files.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BCM47XX_NVRAM_H
#define WL_BCM47XX_NVRAM_H

#include <wl/compat.h>

static inline int bcm47xx_nvram_getenv(const char *name, char *val,
				       size_t val_len)
{
	(void)name;
	(void)val;
	(void)val_len;
	return -ENOTSUPP;
}
static inline int bcm47xx_nvram_gpio_pin(const char *name)
{
	(void)name;
	return -ENOTSUPP;
}
static inline char *bcm47xx_nvram_get_contents(size_t *val_len)
{
	(void)val_len;
	return NULL;
}
static inline void bcm47xx_nvram_release_contents(char *nvram)
{
	(void)nvram;
}

#endif /* WL_BCM47XX_NVRAM_H */
