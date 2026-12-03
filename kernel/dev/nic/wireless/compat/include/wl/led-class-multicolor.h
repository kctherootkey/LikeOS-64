/* LikeOS wireless compat layer -- multicolour LED class types
 * (led-class-multicolor.h).  LEDs are not driven here: drivers embed the
 * types in their structures, no LED is registered.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_LED_CLASS_MULTICOLOR_H
#define WL_LED_CLASS_MULTICOLOR_H

#include <wl/compat.h>

struct mc_subled {
	unsigned int color_index;
	unsigned int brightness;
	unsigned int intensity;
	unsigned int channel;
};

struct led_classdev_mc {
	struct led_classdev led_cdev;
	unsigned int num_colors;
	struct mc_subled *subled_info;
};

#endif /* WL_LED_CLASS_MULTICOLOR_H */
