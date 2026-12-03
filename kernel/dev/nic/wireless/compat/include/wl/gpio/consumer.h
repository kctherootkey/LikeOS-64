/* LikeOS wireless compat layer -- GPIO descriptors (gpio/consumer.h).
 *
 * There is no GPIO controller framework here: a driver asking for a
 * platform GPIO by index (ath9k on boards wiring extra pins to the SoC)
 * gets -ENOENT, optional lookups get NULL, and the value helpers do
 * nothing.  On PCI cards the drivers use the chip's own GPIO registers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_GPIO_CONSUMER_H
#define WL_GPIO_CONSUMER_H

#include <wl/compat.h>

struct gpio_desc;

enum gpiod_flags {
	GPIOD_ASIS = 0,
	GPIOD_IN = 1,
	GPIOD_OUT_LOW = 3,
	GPIOD_OUT_HIGH = 7,
	GPIOD_OUT_LOW_OPEN_DRAIN = 11,
	GPIOD_OUT_HIGH_OPEN_DRAIN = 15,
};

static inline struct gpio_desc *gpiod_get_index(struct device *dev,
						const char *con_id,
						unsigned int idx,
						enum gpiod_flags flags)
{
	(void)dev;
	(void)con_id;
	(void)idx;
	(void)flags;
	return ERR_PTR(-ENOENT);
}

static inline struct gpio_desc *gpiod_get(struct device *dev,
					  const char *con_id,
					  enum gpiod_flags flags)
{
	return gpiod_get_index(dev, con_id, 0, flags);
}

static inline struct gpio_desc *gpiod_get_optional(struct device *dev,
						   const char *con_id,
						   enum gpiod_flags flags)
{
	(void)dev;
	(void)con_id;
	(void)flags;
	return NULL;
}

static inline struct gpio_desc *devm_gpiod_get_optional(struct device *dev,
							const char *con_id,
							enum gpiod_flags flags)
{
	return gpiod_get_optional(dev, con_id, flags);
}

static inline void gpiod_put(struct gpio_desc *desc)
{
	(void)desc;
}

static inline int gpiod_get_value(const struct gpio_desc *desc)
{
	(void)desc;
	return 0;
}

static inline int gpiod_get_value_cansleep(const struct gpio_desc *desc)
{
	(void)desc;
	return 0;
}

static inline int gpiod_set_value(struct gpio_desc *desc, int value)
{
	(void)desc;
	(void)value;
	return 0;
}

static inline int gpiod_set_value_cansleep(struct gpio_desc *desc, int value)
{
	(void)desc;
	(void)value;
	return 0;
}

static inline int gpiod_direction_input(struct gpio_desc *desc)
{
	(void)desc;
	return -ENODEV;
}

static inline int gpiod_direction_output(struct gpio_desc *desc, int value)
{
	(void)desc;
	(void)value;
	return -ENODEV;
}

static inline int gpiod_set_consumer_name(struct gpio_desc *desc,
					  const char *name)
{
	(void)desc;
	(void)name;
	return 0;
}

#endif /* WL_GPIO_CONSUMER_H */
