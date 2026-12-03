/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BCMA_SOC_H_
#define WL_BCMA_SOC_H_
/* LikeOS: self-contained (the compat header test includes each header
 * alone with -Wextra; the inline stubs of features switched off here only
 * name their parameters) */
#include <wl/compat.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <wl/bcma/bcma.h>

struct bcma_soc {
	struct bcma_bus bus;
	struct device *dev;
};

int __init bcma_host_soc_register(struct bcma_soc *soc);
int __init bcma_host_soc_init(struct bcma_soc *soc);

int bcma_bus_register(struct bcma_bus *bus);

#pragma GCC diagnostic pop /* LikeOS */
#endif /* WL_BCMA_SOC_H_ */
