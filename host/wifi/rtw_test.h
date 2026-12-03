/* Host test of the Realtek drivers (host/test-wifi.sh rtw): what the test
 * units (rtw_t_88.c, rtw_t_89.c: their headers cannot share a file) offer
 * each other and test_rtw.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_RTW_TEST_H
#define HOST_WIFI_RTW_TEST_H

struct wl_pci_driver;
struct ieee80211_hw;
struct net_device;
struct sk_buff;

/* ---- test_rtw.c ---- */
unsigned int rtwt_rand(void);
/* The fuzzers' iteration count: RTW_FUZZ_ITERS (default `def'). */
int rtwt_iters(int def);
/* A firmware file of the build host (RTW_FW_DIR, decompressed by the
 * script) or bundled in res/firmware; NULL when neither has it. */
unsigned char *rtwt_fw_read(const char *name, unsigned long *len);
void rtwt_fw_free(void *p);
/* 1 when res/firmware/wifi.list names the file. */
int rtwt_fw_listed(const char *name);
/* Register /lib/firmware/<name> for request_firmware(); data NULL drops
 * it.  rtwt_fw_set_file() takes the file of the build host/bundle. */
void rtwt_fw_set(const char *name, const void *data, unsigned long len);
int rtwt_fw_set_file(const char *name);
/* The names of the host's and the bundle's firmware files under `dir'
 * ("rtw88", "rtw89"), "<dir>/<file>", sorted; the count. */
int rtwt_fw_list(const char *dir, char ***names);
void rtwt_fw_list_free(char **names, int n);
/* The PCI driver registered by a module_pci_driver() init function. */
const struct wl_pci_driver *rtwt_pci_driver(int (*init)(void));
/* Groups chosen on the command line. */
int rtwt_want(const char *group);
/* Fill with random bytes. */
void rtwt_fill(void *buf, unsigned int len);
/* ASan: the bytes after a frame's end are off limits while a parser
 * runs (an over-read reports as an error). */
void rtwt_poison(const void *p, unsigned long len);
void rtwt_unpoison(const void *p, unsigned long len);
/* The nl80211 client (glue tests). */
void rtwt_nl_open(void);
int rtwt_nl_scan(int ifindex, const unsigned int *freqs, int n_freqs);
int rtwt_nl_wait_scan_done(int ms);
int rtwt_nl_count_bss(int ifindex, const unsigned char *bssid);
/* The registered radio's first interface (NULL when not registered). */
struct net_device *rtwt_first_netdev(struct ieee80211_hw *hw);
/* Frames the stack delivered to the network core. */
int rtwt_netif_count(void);

/* ---- rtw_t_88.c ---- */
void rtw88t_tables(void);
void rtw88t_fw_real(void);
void rtw88t_fw_fuzz(void);
void rtw88t_rx_fuzz(void);
void rtw88t_c2h_fuzz(void);
void rtw88t_glue(void);
void rtw88t_connect(void);

/* ---- rtw_t_89.c ---- */
void rtw89t_tables(void);
void rtw89t_fw_real(void);
void rtw89t_fw_fuzz(void);
void rtw89t_rx_fuzz(void);
void rtw89t_c2h_fuzz(void);
void rtw89t_glue(void);
void rtw89t_connect(void);

#endif /* HOST_WIFI_RTW_TEST_H */
