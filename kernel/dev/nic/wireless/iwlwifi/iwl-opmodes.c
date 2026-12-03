// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * LikeOS -- the op modes of the Intel wireless driver.
 *
 * The op modes (dvm for the 1000..6000 series, mvm for 7260..AX211, mld
 * for BE200 and newer) are linked into the kernel.  Each has a
 * module_init() function, which the compat layer turns into
 * wl_init_<function>(); it registers the op mode with
 * iwl_opmode_register().  iwl_drv_init() runs this table before the PCI
 * driver binds, so the op mode a device's firmware asks for is there
 * when the firmware has loaded; a device whose op mode is not in the
 * table is unbound with "op mode ... not available".
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/module.h>
#include "iwl-drv.h"

struct iwl_opmode_init {
	const char *name;
	int (*init)(void);
};

/* module_init() of each op mode: dvm/main.c iwl_init, mvm/ops.c
 * iwl_mvm_init, mld/mld.c iwl_mld_init. */
int wl_init_iwl_init(void);
int wl_init_iwl_mvm_init(void);
int wl_init_iwl_mld_init(void);

static const struct iwl_opmode_init iwl_opmode_inits[] = {
	{ .name = "iwldvm", .init = wl_init_iwl_init },
	{ .name = "iwlmvm", .init = wl_init_iwl_mvm_init },
	{ .name = "iwlmld", .init = wl_init_iwl_mld_init },
	{ .name = NULL, .init = NULL },
};

void iwl_opmodes_init(void)
{
	const struct iwl_opmode_init *o;

	for (o = iwl_opmode_inits; o->name; o++) {
		int ret = o->init();

		if (ret)
			pr_err("iwlwifi: op mode %s: init failed (%d)\n",
			       o->name, ret);
	}
}
