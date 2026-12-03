/* LikeOS -- wireless bring-up: the compat layer, the wireless core and the
 * drivers, started once the root filesystem is mounted (their firmware
 * lives there).
 *
 * wl_late_init() is called once by kernel/ke/init.c.  It starts a kernel
 * thread ("wl_init") and returns at once; the thread waits for the root
 * filesystem, sets up the compat layer (allocation reserve, tasklet
 * queues, RCU grace-period threads), applies wifi.<module>.<param>= from
 * the boot command line, then runs the core init functions and the
 * driver init functions of the tables below in order.  A failing entry is
 * logged and skipped: nothing here is fatal, nothing blocks boot.
 *
 * Adding a driver: its source has module_pci_driver(foo_driver) (or
 * module_init(foo_init)), which defines int wl_init_foo_driver(void)
 * (wl_init_foo_init).  Declare it below with WL_DECLARE_INIT and add a
 * WL_DRIVER line to wl_driver_table, and its sources to the driver's
 * WIFI_DRV_<name>_SRCS list in the Makefile.  Core components (the
 * wireless core, the SoftMAC stack) go into wl_core_table the same way;
 * they run before every driver.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
/* LikeOS headers first (see wl/types.h on `bool'). */
#include <kernel/ke/storage.h>
#include <kernel/dev/nic/wireless/wl_drivers.h>
#include <wl/compat.h>

struct wl_init_entry {
	const char *name;
	int (*init)(void);
};

#define WL_DECLARE_INIT(fn) int wl_init_##fn(void)
#define WL_ENTRY(fn) { .name = #fn, .init = wl_init_##fn }

/* ---- declarations of the init functions in the tables ---- */
WL_DECLARE_INIT(crypto80211); /* kernel/crypto: self-test, AES-NI */
WL_DECLARE_INIT(cfg80211); /* kernel/net/wireless: cfg80211, nl80211, rfkill */
WL_DECLARE_INIT(net80211); /* kernel/net/net80211: the SoftMAC stack */
WL_DECLARE_INIT(iwl_drv_init); /* iwlwifi: Intel (PCIe transport + op modes) */
WL_DECLARE_INIT(brcmfmac_module_init); /* brcmfmac: Broadcom full-MAC (PCIe) */
/* mt76: MediaTek (PCIe) */
WL_DECLARE_INIT(mt76x0e_driver); /* mt76x0e: MT7610E/MT7630E */
WL_DECLARE_INIT(mt76pci_driver); /* mt76x2e: MT7612E/MT7602E/MT7662E */
WL_DECLARE_INIT(mt7915_init); /* mt7915e: MT7915/MT7916/MT7981/MT7986 PCIe */
WL_DECLARE_INIT(mt7921_pci_driver); /* mt7921e: MT7921/MT7922/MT7920 */
WL_DECLARE_INIT(mt7925_pci_driver); /* mt7925e: MT7925 */
/* rtw88: Realtek 802.11ac (PCIe) */
WL_DECLARE_INIT(rtw_8822be_driver); /* rtw88_8822be: RTL8822BE */
WL_DECLARE_INIT(rtw_8822ce_driver); /* rtw88_8822ce: RTL8822CE */
WL_DECLARE_INIT(rtw_8821ce_driver); /* rtw88_8821ce: RTL8821CE */
WL_DECLARE_INIT(rtw_8723de_driver); /* rtw88_8723de: RTL8723DE */
WL_DECLARE_INIT(rtw_8814ae_driver); /* rtw88_8814ae: RTL8814AE */
/* rtw89: Realtek 802.11ax/be (PCIe) */
WL_DECLARE_INIT(rtw89_8851be_driver); /* rtw89_8851be: RTL8851BE */
WL_DECLARE_INIT(rtw89_8852ae_driver); /* rtw89_8852ae: RTL8852AE */
WL_DECLARE_INIT(rtw89_8852be_driver); /* rtw89_8852be: RTL8852BE */
WL_DECLARE_INIT(rtw89_8852bte_driver); /* rtw89_8852bte: RTL8852BE-VT */
WL_DECLARE_INIT(rtw89_8852ce_driver); /* rtw89_8852ce: RTL8852CE */
WL_DECLARE_INIT(rtw89_8922ae_driver); /* rtw89_8922ae: RTL8922AE */
WL_DECLARE_INIT(rtw89_8922de_driver); /* rtw89_8922de: RTL8922DE */
/* ath: Qualcomm Atheros (PCI/PCIe) */
WL_DECLARE_INIT(ath5k_pci_driver); /* ath5k: AR5210..AR2425 (802.11abg) */
WL_DECLARE_INIT(ath9k_init); /* ath9k: AR5008..AR9565, QCA9xxx (802.11n) */
WL_DECLARE_INIT(ath10k_pci_init); /* ath10k_pci: QCA988x/6174/9377/99x0/9984/9888 */
/* Qualcomm Wi-Fi 6/6E/7 (PCIe): the MHI bus, the IPC router with its MHI
 * transport, then ath11k and ath12k (in this order) */
WL_DECLARE_INIT(mhi_init); /* mhi: the MHI bus */
WL_DECLARE_INIT(qrtr_proto_init); /* qrtr: IPC router + name service */
WL_DECLARE_INIT(qcom_mhi_qrtr_driver); /* qrtr_mhi: router over MHI "IPCR" */
WL_DECLARE_INIT(ath11k_pci_init); /* ath11k_pci: QCA6390/WCN6855/QCN9074/QCA2066/QCA6698AQ */
WL_DECLARE_INIT(ath12k_wifi7_init); /* ath12k_wifi7: WCN7850/QCN9274/QCC2072 */
/* rtlwifi: Realtek 802.11n/ac (PCI/PCIe), the core first (rate control) */
WL_DECLARE_INIT(rtl_core_module_init); /* rtlwifi: core + rate control "rtl_rc" */
WL_DECLARE_INIT(rtl92ce_driver); /* rtl8192ce: RTL8188CE/RTL8192CE */
WL_DECLARE_INIT(rtl92se_driver); /* rtl8192se: RTL8191SE/RTL8192SE */
WL_DECLARE_INIT(rtl92de_module_init); /* rtl8192de: RTL8192DE (dual MAC) */
WL_DECLARE_INIT(rtl8723e_driver); /* rtl8723ae: RTL8723AE */
WL_DECLARE_INIT(rtl8723be_driver); /* rtl8723be: RTL8723BE */
WL_DECLARE_INIT(rtl88ee_driver); /* rtl8188ee: RTL8188EE */
WL_DECLARE_INIT(rtl92ee_driver); /* rtl8192ee: RTL8192EE */
WL_DECLARE_INIT(rtl8821ae_driver); /* rtl8821ae: RTL8821AE/RTL8812AE */
/* rt2x00: Ralink (PCI/PCIe) */
WL_DECLARE_INIT(rt2800pci_driver); /* rt2800pci: RT2860..RT5592 */
WL_DECLARE_INIT(rt61pci_driver); /* rt61pci: RT2561/RT2561S/RT2661 */
WL_DECLARE_INIT(rt2500pci_driver); /* rt2500pci: RT2560 */
WL_DECLARE_INIT(rt2400pci_driver); /* rt2400pci: RT2460 */
/* b43: Broadcom SoftMAC on the ssb/bcma backplanes (PCI hosts) */
WL_DECLARE_INIT(ssb_modinit); /* ssb: bus + PCI host (b43 PCI bridge) */
WL_DECLARE_INIT(bcma_modinit); /* bcma: bus + PCI host */
WL_DECLARE_INIT(b43_init); /* b43: the 802.11 core driver on both buses */
WL_DECLARE_INIT(init_mac80211_hwsim); /* simulated radios (wifi.hwsim=N) */

/* The wireless core: cfg80211, the SoftMAC stack, ... (in this order). */
static const struct wl_init_entry wl_core_table[] = {
	WL_ENTRY(crypto80211),
	WL_ENTRY(cfg80211),
	WL_ENTRY(net80211),
	{ .name = NULL, .init = NULL },
};

/* The drivers (after the core). */
static const struct wl_init_entry wl_driver_table[] = {
	WL_ENTRY(iwl_drv_init),
	WL_ENTRY(brcmfmac_module_init),
	WL_ENTRY(mt76x0e_driver),
	WL_ENTRY(mt76pci_driver),
	WL_ENTRY(mt7915_init),
	WL_ENTRY(mt7921_pci_driver),
	WL_ENTRY(mt7925_pci_driver),
	WL_ENTRY(rtw_8822be_driver),
	WL_ENTRY(rtw_8822ce_driver),
	WL_ENTRY(rtw_8821ce_driver),
	WL_ENTRY(rtw_8723de_driver),
	WL_ENTRY(rtw_8814ae_driver),
	WL_ENTRY(rtw89_8851be_driver),
	WL_ENTRY(rtw89_8852ae_driver),
	WL_ENTRY(rtw89_8852be_driver),
	WL_ENTRY(rtw89_8852bte_driver),
	WL_ENTRY(rtw89_8852ce_driver),
	WL_ENTRY(rtw89_8922ae_driver),
	WL_ENTRY(rtw89_8922de_driver),
	WL_ENTRY(ath5k_pci_driver),
	WL_ENTRY(ath9k_init),
	WL_ENTRY(ath10k_pci_init),
	WL_ENTRY(mhi_init),
	WL_ENTRY(qrtr_proto_init),
	WL_ENTRY(qcom_mhi_qrtr_driver),
	WL_ENTRY(ath11k_pci_init),
	WL_ENTRY(ath12k_wifi7_init),
	WL_ENTRY(rtl_core_module_init),
	WL_ENTRY(rtl92ce_driver),
	WL_ENTRY(rtl92se_driver),
	WL_ENTRY(rtl92de_module_init),
	WL_ENTRY(rtl8723e_driver),
	WL_ENTRY(rtl8723be_driver),
	WL_ENTRY(rtl88ee_driver),
	WL_ENTRY(rtl92ee_driver),
	WL_ENTRY(rtl8821ae_driver),
	WL_ENTRY(rt2800pci_driver),
	WL_ENTRY(rt61pci_driver),
	WL_ENTRY(rt2500pci_driver),
	WL_ENTRY(rt2400pci_driver),
	WL_ENTRY(ssb_modinit),
	WL_ENTRY(bcma_modinit),
	WL_ENTRY(b43_init),
	WL_ENTRY(init_mac80211_hwsim),
	{ .name = NULL, .init = NULL },
};

#define WL_INIT_STACK (32 * 1024)
static u8 wl_init_started;

static void wl_run_table(const struct wl_init_entry *t, const char *what)
{
	for (; t->name; t++) {
		int rc = t->init();

		if (rc)
			kprintf("wifi: %s %s: init failed with error %d (skipped)\n",
				what, t->name, rc);
	}
}

static void wl_init_thread(void *arg)
{
	unsigned int waited = 0;
	int rc;

	(void)arg;
	/* The firmware is on the root filesystem, which may be found late
	 * (a disk that registers asynchronously). */
	while (!storage_root_fs_type()) {
		msleep(100);
		if (++waited == 600)
			kprintf("wifi: still waiting for the root filesystem\n");
	}
	wl_device_init();
	rc = wl_alloc_init();
	if (!rc)
		rc = wl_sched_init();
	if (!rc)
		rc = wl_rcu_init();
	if (rc) {
		kprintf("wifi: compat layer setup failed (%d): wireless disabled\n",
			rc);
		return;
	}
	wl_params_apply(storage_boot_cmdline());
	wl_run_table(wl_core_table, "core");
	wl_run_table(wl_driver_table, "driver");
}

void wl_late_init(void)
{
	void *stack;
	task_t *t;

	if (wl_init_started)
		return;
	wl_init_started = 1;
	/* A guarded stack (a fault at an overflow, not silently overwritten
	 * memory): every driver's probe runs on it, with the interrupts that
	 * come in meanwhile on top.  The thread ends after the bring-up; its
	 * stack is not given back (one per boot). */
	stack = mm_alloc_guarded_kstack(WL_INIT_STACK);
	if (!stack) {
		kprintf("wifi: no stack for the bring-up thread: wireless disabled\n");
		return;
	}
	t = sched_add_task(wl_init_thread, NULL, stack, WL_INIT_STACK);
	if (!t) {
		mm_free_guarded_kstack(stack, WL_INIT_STACK);
		kprintf("wifi: cannot start the bring-up thread: wireless disabled\n");
		return;
	}
	wl_snprintf(t->comm, sizeof(t->comm), "wl_init");
}
