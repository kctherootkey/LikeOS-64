/* LikeOS wireless compat layer -- hardware random number generators
 * (hw_random.h).  There is no hwrng core to feed: the type is complete so
 * driver structures can embed it, registration fails with -ENODEV.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_HW_RANDOM_H
#define WL_HW_RANDOM_H

#include <wl/compat.h>

struct hwrng {
	const char *name;
	int (*init)(struct hwrng *rng);
	void (*cleanup)(struct hwrng *rng);
	int (*data_present)(struct hwrng *rng, int wait);
	int (*data_read)(struct hwrng *rng, u32 *data);
	int (*read)(struct hwrng *rng, void *data, size_t max, bool wait);
	unsigned long priv;
	unsigned short quality;
};

static inline int hwrng_register(struct hwrng *rng)
{
	(void)rng;
	return -ENODEV;
}

static inline void hwrng_unregister(struct hwrng *rng)
{
	(void)rng;
}

static inline int devm_hwrng_register(struct device *dev, struct hwrng *rng)
{
	(void)dev;
	(void)rng;
	return -ENODEV;
}

static inline void devm_hwrng_unregister(struct device *dev,
					 struct hwrng *rng)
{
	(void)dev;
	(void)rng;
}

#endif /* WL_HW_RANDOM_H */
