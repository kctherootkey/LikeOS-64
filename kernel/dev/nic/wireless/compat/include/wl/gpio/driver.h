/* LikeOS wireless compat layer -- GPIO controllers (gpio/driver.h).
 *
 * There is no GPIO controller framework here.  The Broadcom backplane
 * buses (ssb, bcma) embed a controller in their chipcommon state for
 * router SoCs; their GPIO drivers are not built, so only the type
 * exists and registration fails cleanly.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_GPIO_DRIVER_H
#define WL_GPIO_DRIVER_H

#include <wl/compat.h>

struct irq_domain;

struct gpio_chip {
	const char *label;
	struct device *parent;
	void *owner;
	int base;
	u16 ngpio;
	bool can_sleep;
	int (*request)(struct gpio_chip *gc, unsigned int offset);
	void (*free)(struct gpio_chip *gc, unsigned int offset);
	int (*get)(struct gpio_chip *gc, unsigned int offset);
	int (*set)(struct gpio_chip *gc, unsigned int offset, int value);
	int (*direction_input)(struct gpio_chip *gc, unsigned int offset);
	int (*direction_output)(struct gpio_chip *gc, unsigned int offset,
				int value);
	int (*to_irq)(struct gpio_chip *gc, unsigned int offset);
};

static inline int gpiochip_add_data(struct gpio_chip *gc, void *data)
{
	(void)gc;
	(void)data;
	return -ENODEV;
}
static inline void gpiochip_remove(struct gpio_chip *gc)
{
	(void)gc;
}

#endif /* WL_GPIO_DRIVER_H */
