/* Host test of the Qualcomm Atheros drivers (host/test-wifi.sh ath): what
 * the test units (ath_t_5k.c, ath_t_9k.c, ath_t_10k.c: their headers
 * cannot share a file) offer each other and test_ath.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_ATH_TEST_H
#define HOST_WIFI_ATH_TEST_H

struct wl_pci_driver;
struct ieee80211_hw;
struct net_device;
struct sk_buff;

/* ---- test_ath.c ---- */
unsigned int atht_rand(void);
/* The fuzzers' iteration count: ATH_FUZZ_ITERS (default `def'). */
int atht_iters(int def);
/* A firmware file of the build host (ATH_FW_DIR, decompressed by the
 * script) or bundled in res/firmware; NULL when neither has it. */
unsigned char *atht_fw_read(const char *name, unsigned long *len);
void atht_fw_free(void *p);
/* 1 when res/firmware/wifi.list names the file. */
int atht_fw_listed(const char *name);
/* Register /lib/firmware/<name> for request_firmware(); data NULL drops
 * it.  atht_fw_set_file() takes the file of the build host/bundle. */
void atht_fw_set(const char *name, const void *data, unsigned long len);
int atht_fw_set_file(const char *name);
/* The names of the host's and the bundle's firmware files under `dir'
 * starting with `prefix', "<dir>/<file>", sorted; the count. */
int atht_fw_list(const char *dir, const char *prefix, char ***names);
void atht_fw_list_free(char **names, int n);
/* The PCI driver registered by a module_pci_driver()/module_init()
 * function. */
const struct wl_pci_driver *atht_pci_driver(int (*init)(void));
/* Groups chosen on the command line. */
int atht_want(const char *group);
/* Fill with random bytes. */
void atht_fill(void *buf, unsigned int len);
/* ASan: the bytes after a buffer's end are off limits while a parser
 * runs (an over-read reports as an error). */
void atht_poison(const void *p, unsigned long len);
void atht_unpoison(const void *p, unsigned long len);
/* The nl80211 client (glue tests). */
void atht_nl_open(void);
int atht_nl_scan(int ifindex, const unsigned int *freqs, int n_freqs);
int atht_nl_wait_scan_done(int ms);
int atht_nl_count_bss(int ifindex, const unsigned char *bssid);
/* The registered radio's first interface (NULL when not registered). */
struct net_device *atht_first_netdev(struct ieee80211_hw *hw);
/* Frames the stack delivered to the network core. */
int atht_netif_count(void);
/* The groups that combine several drivers. */
void atht_tables(void);
void atht_regd(void);
void atht_rxdesc(void);

/* ---- ath_t_5k.c ---- */
void ath5kt_tables(void);
void ath5kt_rxdesc(void);

/* ---- ath_t_9k.c ---- */
void ath9kt_tables(void);
void ath9kt_rxdesc(void);
void ath9kt_regd(void);

/* ---- ath_t_9kc.c, ath_t_5kc.c ---- */
void ath9kt_connect(void);
void ath9kt_connect_noba(void);
void ath5kt_connect(void);

/* ---- ath_t_10k.c ---- */
void ath10kt_tables(void);
void ath10kt_fw_real(void);
void ath10kt_fw_fuzz(void);
void ath10kt_boot(void);
void ath10kt_glue(void);
void ath10kt_msgfuzz(void);
void ath10kt_connect(void);

#endif /* HOST_WIFI_ATH_TEST_H */
