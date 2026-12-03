/* Host test of the older PCI/PCIe drivers (host/test-wifi.sh legacy):
 * what the test units (lg_t_rtl.c, lg_t_rt2x.c, lg_t_b43.c: their
 * headers cannot share a file) offer each other and test_legacy.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_LG_TEST_H
#define HOST_WIFI_LG_TEST_H

struct wl_pci_driver;
struct ieee80211_hw;
struct net_device;

/* ---- test_legacy.c ---- */
unsigned int lgt_rand(void);
/* The fuzzers' iteration count: LG_FUZZ_ITERS (default `def'). */
int lgt_iters(int def);
/* A firmware file of the build host (LG_FW_DIR, decompressed by the
 * script) or bundled in res/firmware; NULL when neither has it. */
unsigned char *lgt_fw_read(const char *name, unsigned long *len);
void lgt_fw_free(void *p);
/* 1 when res/firmware/wifi.list names the file. */
int lgt_fw_listed(const char *name);
/* Register /lib/firmware/<name> for request_firmware(); data NULL drops
 * it.  lgt_fw_set_file() takes the file of the build host/bundle. */
void lgt_fw_set(const char *name, const void *data, unsigned long len);
int lgt_fw_set_file(const char *name);
/* The names of the host's and the bundle's firmware files under `dir'
 * starting with `prefix', "<dir>/<file>"; the count. */
int lgt_fw_list(const char *dir, const char *prefix, char ***names);
void lgt_fw_list_free(char **names, int n);
/* The PCI driver registered by a module_pci_driver()/module_init()
 * init function. */
const struct wl_pci_driver *lgt_pci_driver(int (*init)(void));
/* Groups chosen on the command line. */
int lgt_want(const char *group);
/* Fill with random bytes. */
void lgt_fill(void *buf, unsigned int len);
/* ASan: the bytes after a buffer's end are off limits while a parser
 * runs (an over-read reports as an error). */
void lgt_poison(const void *p, unsigned long len);
void lgt_unpoison(const void *p, unsigned long len);
/* The nl80211 client (glue tests). */
void lgt_nl_open(void);
int lgt_nl_scan(int ifindex, const unsigned int *freqs, int n_freqs);
int lgt_nl_wait_scan_done(int ms);
int lgt_nl_count_bss(int ifindex, const unsigned char *bssid);
/* The registered radio's first interface (NULL when not registered). */
struct net_device *lgt_first_netdev(struct ieee80211_hw *hw);
/* Frames the stack delivered to the network core. */
int lgt_netif_count(void);
/* A beacon of the test access point (BSSID lgt_ap) on `chan' (2.4 GHz)
 * into `f' (>= 128 bytes); the frame length. */
int lgt_beacon(unsigned char *f, int chan);
extern const unsigned char lgt_ap[6];
/* Replace a radio's driver operations before registration (a test copy
 * with the hardware-touching ones faked). */
struct ieee80211_ops;
void lgt_set_hw_ops(struct ieee80211_hw *hw, const struct ieee80211_ops *ops);
const struct ieee80211_ops *lgt_hw_ops(struct ieee80211_hw *hw);
/* Bring the interface up (dev_change_flags under RTNL). */
int lgt_ifup(struct net_device *nd);
int lgt_ifdown(struct net_device *nd);

/* ---- lg_stubs.c: the fake PCI configuration space ---- */
void lgt_pci_cfg_reset(unsigned char revision);

/* ---- lg_t_rtl.c ---- */
void rtlt_tables(void);
void rtlt_fw_real(void);
void rtlt_fw_fuzz(void);
void rtlt_rx_fuzz(void);
void rtlt_efuse_fuzz(void);
void rtlt_glue(void);
void rtlt_connect(void);

/* ---- lg_t_rt2x.c ---- */
void rt2xt_tables(void);
void rt2xt_fw_real(void);
void rt2xt_fw_fuzz(void);
void rt2xt_rx_fuzz(void);
void rt2xt_eeprom_fuzz(void);
void rt2xt_glue(void);
void rt2xt_connect(void);

/* ---- lg_t_b43.c ---- */
void b43t_tables(void);
void b43t_fw_fuzz(void);
void b43t_rx_fuzz(void);
void b43t_sprom_fuzz(void);
void b43t_glue(void);
void b43t_connect(void);

#endif /* HOST_WIFI_LG_TEST_H */
