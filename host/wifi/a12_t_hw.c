/* Host test of ath12k (host/test-wifi.sh ath1x): PCI table -> hardware
 * parameters -> firmware files.  ath12k/wifi7/hw.c is part of this unit
 * for its static parameter table.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath12k/wifi7/hw.c"
#include "ath1x_test.h"

int wl_init_ath12k_wifi7_init(void);

const void *a12t_hw_params(int rev)
{
	for (size_t i = 0; i < ARRAY_SIZE(ath12k_wifi7_hw_params); i++)
		if (ath12k_wifi7_hw_params[i].hw_rev == (enum ath12k_hw_rev)rev)
			return &ath12k_wifi7_hw_params[i];
	return NULL;
}

/* The chips behind the PCI IDs (pci.c picks by device ID and the SoC
 * version); QCN9274 hw1.0 has no released firmware (not listed). */
static const struct {
	u16 device;
	enum ath12k_hw_rev rev;
	bool fw2; /* firmware-2.bin holds amss + m3 */
} a12_pci_chips[] = {
	{ 0x1107, ATH12K_HW_WCN7850_HW20, false },
	{ 0x1109, ATH12K_HW_QCN9274_HW20, true },
	{ 0x1112, ATH12K_HW_QCC2072_HW10, true },
};

static void need_file(const char *dir, const char *file)
{
	char name[160];
	unsigned long len = 0;
	void *d;

	snprintf(name, sizeof(name), "ath12k/%s/%s", dir, file);
	if (!atht_fw_listed(name))
		kprintf("ath12k: %s not in wifi.list\n", name);
	T_ASSERT(atht_fw_listed(name));
	d = atht_fw_read(name, &len);
	if (!d)
		kprintf("ath12k: %s neither bundled nor on the build host\n",
		       name);
	T_ASSERT(d && len > 0);
	atht_fw_free(d);
}

void a12t_tables(void)
{
	const struct wl_pci_driver *drv =
		atht_pci_driver(wl_init_ath12k_wifi7_init);
	const struct pci_device_id *id;
	int nid = 0, nchips = 0;

	T_ASSERT(drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		bool any = false;

		T_EQ(id->vendor, PCI_VENDOR_ID_QCOM);
		nid++;
		for (size_t c = 0; c < ARRAY_SIZE(a12_pci_chips); c++) {
			const struct ath12k_hw_params *hw;

			if (a12_pci_chips[c].device != id->device)
				continue;
			any = true;
			hw = a12t_hw_params(a12_pci_chips[c].rev);
			T_ASSERT(hw && hw->fw.dir);
			if (a12_pci_chips[c].fw2) {
				need_file(hw->fw.dir, ATH12K_FW_API2_FILE);
			} else {
				need_file(hw->fw.dir, ATH12K_AMSS_FILE);
				need_file(hw->fw.dir, ATH12K_M3_FILE);
			}
			need_file(hw->fw.dir, ATH12K_BOARD_API2_FILE);
			nchips++;
		}
		T_ASSERT(any);
	}
	T_EQ(nid, 3);
	T_EQ(nchips, (int)ARRAY_SIZE(a12_pci_chips));
	/* the hw1.0 QCN9274 has parameters but no firmware upstream */
	T_ASSERT(a12t_hw_params(ATH12K_HW_QCN9274_HW10));
	kprintf("ath12k: %d PCI IDs -> %d chips, firmware listed + present\n",
	       nid, nchips);
}
