/* Host test of the MediaTek drivers (host/test-wifi.sh mt76): what the
 * test units (mt76_t_*.c, one per driver family: their headers cannot
 * share a file) offer each other and test_mt76.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_MT76_TEST_H
#define HOST_WIFI_MT76_TEST_H

struct mt76_dev;
struct sk_buff;
struct napi_struct;
struct wl_pci_driver;
struct mt76_queue_ops;

/* ---- test_mt76.c ---- */
unsigned int mt76t_rand(void);
/* The fuzzer's iteration count: MT76_FUZZ_ITERS (default `def'). */
int mt76t_iters(int def);
/* A firmware file of the build host (MT76_FW_DIR, decompressed by the
 * script) or bundled in res/firmware; NULL when neither has it. */
unsigned char *mt76t_fw_read(const char *name, unsigned long *len);
void mt76t_fw_free(void *p);
/* 1 when res/firmware/wifi.list names the file. */
int mt76t_fw_listed(const char *name);
/* Register / drop /lib/firmware/<name> for request_firmware(). */
void mt76t_fw_set(const char *name, const void *data, unsigned long len);
/* The PCI driver registered by a module_pci_driver() init function. */
const struct wl_pci_driver *mt76t_pci_driver(int (*init)(void));
/* Groups chosen on the command line. */
int mt76t_want(const char *group);
/* The nl80211 client (glue tests). */
void mt76t_nl_open(void);
int mt76t_nl_scan(int ifindex, const unsigned int *freqs, int n_freqs);
int mt76t_nl_wait_scan_done(int ms);
int mt76t_nl_count_bss(int ifindex, const unsigned char *bssid);
/* The registered radio's first interface (NULL when not registered). */
struct ieee80211_hw;
struct net_device;
struct net_device *mt76t_first_netdev(struct ieee80211_hw *hw);
/* Frames the stack delivered to the network core. */
int mt76t_netif_count(void);
/* conn_sim's tx_hold (ctx: the struct mt76_dev): the transmit worker
 * parked while held */
void mt76t_tx_hold(void *ctx, bool hold);

/* ---- mt76_t_core.c ---- */
/* The fake register bus: a sparse register file (reads of unwritten
 * registers give 0 unless the hook answers), block copies counted and
 * checked against the 1 MB window of BAR0. */
void mt76t_bus_attach(struct mt76_dev *dev);
void mt76t_reg_reset(void);
void mt76t_reg_poke(unsigned int addr, unsigned int val);
extern unsigned int (*mt76t_rr_hook)(unsigned int addr, unsigned int val);
/* Block copies into BAR0 (the tables of the mt76x0/x2 chips: WCID
 * entries, keys), as the driver makes them. */
extern void (*mt76t_copy_hook)(unsigned int offset, const void *data, int len);
/* A register as the driver last wrote it (no read hook). */
unsigned int mt76t_reg_peek(unsigned int addr);
extern unsigned long long mt76t_copy_bytes;
extern int mt76t_copy_oob;

/* The fake MCU (connac framing, as the chips' firmware): every command is
 * framed by the driver's own mt76_connac2_mcu_fill_message(), checked and
 * logged; a command that waits gets a response event (the rxd header of
 * the chips, seq set) built by the default answers and the test's hook,
 * delivered by mt76t_deliver (default: straight to the response queue). */
struct mt76t_mcu_stats {
	int cmds;
	int scatter_chunks;
	unsigned long long scatter_bytes;
	unsigned long long dl_announced; /* lengths of download requests */
	int dl_requests;
	int dl_mismatch; /* a download whose scattered bytes differ */
	int fw_start, patch_finish, sem_get, sem_rel;
	int scan_req;
	unsigned int last_cmd;
	int bad_frames; /* commands with a broken header */
};
extern struct mt76t_mcu_stats mt76t_mcu;
/* Extra answers: `payload' is the response after the 36-byte event
 * header (offset 0 = byte 36 of the event; the header itself is at
 * payload - 36 and may be changed too); *len its length (default 16). */
extern void (*mt76t_answer)(struct mt76_dev *dev, int cmd,
			    const unsigned char *req, int req_len,
			    unsigned char *payload, int *len);
extern void (*mt76t_deliver)(struct mt76_dev *dev, struct sk_buff *skb);
/* The event header length (36: connac2, 44: mt7925) and the framing. */
extern int mt76t_rxd_len;
extern int (*mt76t_fill)(struct mt76_dev *dev, struct sk_buff *skb, int cmd,
			 int *wait_seq);
/* The ROM patch is in already (the patch semaphore says so). */
extern int mt76t_patch_is_dl;
/* Every command (but the firmware download) as the firmware gets it:
 * the connection tests' firmware models validate it. */
extern void (*mt76t_cmd_hook)(struct mt76_dev *dev, int cmd,
			      const unsigned char *req, int req_len);
/* A connac2 key element (STA_REC_KEY_V2) of an installation as the
 * firmware takes it: one key, or the integrity group key (BIP) in the
 * second entry with the station's CCMP key in the first, which must be the
 * CCMP key last installed on that station (`ccmp'/`has_ccmp': its record).
 * Returns 1 for a BIP pair, 0 for one key, -1 (with `why') when the
 * firmware would refuse it. */
int mt76t_check_sec(const void *tlv, int tl, unsigned char ccmp[16],
		    bool *has_ccmp, char *why, int why_len);
/* Silence: commands that wait get no answer (timeouts). */
extern int mt76t_mcu_mute;
void mt76t_mcu_reset_stats(void);
void mt76t_mcu_attach(struct mt76_dev *dev,
		      int (*parse)(struct mt76_dev *dev, int cmd,
				   struct sk_buff *skb, int seq));
/* An event buffer as the receive DMA hands it on: a 2 KB data area
 * (the chips' receive buffer), `len' bytes valid. */
struct sk_buff *mt76t_rx_buffer(const void *data, int len);

/* The connac2 firmware loaders on a device the caller made (patch and
 * RAM image names; NULL skips one).  0 or the loader's error. */
int mt76t_connac2_load(struct mt76_dev *dev, const char *patch,
		       const char *ram, const char *ram_wa);

/* A device without a chip driver (core operations, fake bus), and the
 * loaders' view of a response (seq, patch status byte). */
struct mt76_dev *mt76t_bare_dev(unsigned int size, unsigned int rev);
/* Queue operations of a device without rings (frames dropped). */
extern const struct mt76_queue_ops mt76t_fake_qops;
void mt76t_fake_queues(struct mt76_dev *dev);
void mt76t_bare_free(struct mt76_dev *dev);
int mt76t_parse_simple(struct mt76_dev *dev, int cmd, struct sk_buff *skb,
		       int seq);

/* NAPI contexts (the network core's NAPI is not part of the harness). */
int mt76t_napi_poll(struct napi_struct *n, int budget);

/* DMA rings with hostile hardware (group dma). */
void mt76t_dma_tests(void);

/* ---- mt76_t_7921.c / mt76_t_7925.c / mt76_t_7915.c / mt76_t_x02.c ---- */
void mt7921t_tables(void);
void mt7921t_fw_real(void);
void mt7921t_fw_fuzz(void);
void mt7921t_glue(void);
void mt7921t_rx_fuzz(void);
void mt7921t_mcu_fuzz(void);
void mt7921t_connect(void);
void mt7925t_tables(void);
void mt7925t_fw_real(void);
void mt7925t_fw_fuzz(void);
void mt7925t_rx_fuzz(void);
void mt7925t_mcu_fuzz(void);
void mt7925t_connect(void);
void mt7915t_tables(void);
void mt7915t_fw_real(void);
void mt7915t_rx_fuzz(void);
void mt7915t_connect(void);
void mt76x0t_connect(void);
void mt76x02t_tables(void);
void mt76x02t_fw_real(void);
void mt76x02t_fw_fuzz(void);
void mt76x02t_rx_fuzz(void);

#endif /* HOST_WIFI_MT76_TEST_H */
