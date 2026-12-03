/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BCMA_DRIVER_ARM_C9_H_
#define WL_BCMA_DRIVER_ARM_C9_H_
/* LikeOS: self-contained (the compat header test includes each header
 * alone with -Wextra; the inline stubs of features switched off here only
 * name their parameters) */
#include <wl/compat.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

/* DMU (Device Management Unit) */
#define BCMA_DMU_CRU_USB2_CONTROL			0x0164
#define  BCMA_DMU_CRU_USB2_CONTROL_USB_PLL_NDIV_MASK	0x00000FFC
#define  BCMA_DMU_CRU_USB2_CONTROL_USB_PLL_NDIV_SHIFT	2
#define  BCMA_DMU_CRU_USB2_CONTROL_USB_PLL_PDIV_MASK	0x00007000
#define  BCMA_DMU_CRU_USB2_CONTROL_USB_PLL_PDIV_SHIFT	12
#define BCMA_DMU_CRU_CLKSET_KEY				0x0180
#define BCMA_DMU_CRU_STRAPS_CTRL			0x02A0
#define  BCMA_DMU_CRU_STRAPS_CTRL_USB3			0x00000010
#define  BCMA_DMU_CRU_STRAPS_CTRL_4BYTE			0x00008000

#pragma GCC diagnostic pop /* LikeOS */
#endif /* WL_BCMA_DRIVER_ARM_C9_H_ */
