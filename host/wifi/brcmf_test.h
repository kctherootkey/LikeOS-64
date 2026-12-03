/* Host test of the Broadcom full-MAC driver (host/test-wifi.sh brcmf): what
 * the wrapper units offer the test.
 *
 *   brcmf_t_pcie.c    pcie.c included whole: the PCI and firmware tables,
 *                     the firmware request a probe makes, and a simulated
 *                     PCIe device -- TCM with the shared area and the ring
 *                     information a real dongle publishes, the rings and
 *                     index buffer the driver sets up over it (the
 *                     driver's own ring code), the device side of every
 *                     ring;
 *   brcmf_t_msgbuf.c  msgbuf.c included whole: the dongle -- a thread
 *                     that consumes what the driver submits (ioctl
 *                     requests, buffer posts, flow rings, transmit posts)
 *                     and completes it through the driver's completion
 *                     rings, firmware behaviour supplied by the test;
 *   brcmf_t_fw.c      firmware.c included whole: the NVRAM parser.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_BRCMF_TEST_H
#define HOST_WIFI_BRCMF_TEST_H

struct device;
struct brcmft_dev;

/* ---- brcmf_t_pcie.c: tables ---- */
int brcmft_pci_ids(void);
/* Entry i of the PCI device table (0, or -ENOENT past the end). */
int brcmft_pci_id(int i, unsigned short *vendor, unsigned short *device,
		  unsigned short *subvendor, unsigned short *subdevice,
		  int *fwvid);
int brcmft_fwmaps(void);
int brcmft_fwmap(int i, unsigned int *chip, unsigned int *revmask,
		 const char **fw_base);
/* The firmware request a probe of chip/rev makes on a board named `board'
 * (NULL: none): the four file names (code, NVRAM, CLM, TX cap) and the
 * board type the request carries.  0, or -ENOENT for an unknown chip. */
#define BRCMFT_NAME_LEN 256
int brcmft_fw_names(unsigned int chip, unsigned int rev, const char *board,
		    char names[4][BRCMFT_NAME_LEN], char *board_out,
		    unsigned int board_len);
/* The board name the platform identification gives (brcmf_get_module_param
 * on the simulated SMBIOS of the test), NULL when none. */
const char *brcmft_board_name(unsigned int chip, unsigned int rev);
/* Run the whole asynchronous firmware request of chip/rev (probe path);
 * returns the error its callback saw and the names it got. */
int brcmft_fw_load(unsigned int chip, unsigned int rev, const char *board,
		   int *have_code, int *have_nvram, int *have_clm,
		   unsigned int *nvram_len);

/* ---- brcmf_t_pcie.c: the simulated device ---- */
struct brcmft_bus_cfg {
	unsigned int chip, chiprev;
	unsigned char version; /* shared area version, 5..7 */
	unsigned short max_flowrings;
	unsigned short max_rxbufpost;
	unsigned int rx_dataoffset;
	int dma_idx; /* indices in host memory (else in TCM) */
	/* hostile dongle: 1 ring information outside the TCM window, 2 a
	 * console whose write index lies outside its buffer, 3 too few
	 * completion rings */
	int hostile;
};
struct brcmft_dev *brcmft_dev_new(const struct brcmft_bus_cfg *cfg);
struct device *brcmft_dev_device(struct brcmft_dev *d);
/* brcmf_alloc() + brcmf_attach(): the driver brings the dongle up. */
int brcmft_dev_attach(struct brcmft_dev *d);
/* brcmf_detach() + brcmf_free() + the bus's teardown. */
void brcmft_dev_free(struct brcmft_dev *d);
/* Rings, device side.  H2D: 0 control submit, 1 rx post submit,
 * 100 + k flow ring k.  D2H: 2 control complete, 3 tx complete, 4 rx
 * complete. */
#define BRCMFT_FLOWRING(k) (100 + (k))
/* The next submitted item (1), none (0); brcmft_h2d_done() consumes it. */
int brcmft_h2d_peek(struct brcmft_dev *d, int ring, void **item,
		    unsigned int *item_len);
void brcmft_h2d_done(struct brcmft_dev *d, int ring);
/* Forget the device's read position of a flow ring (it was created). */
void brcmft_flowring_reset(struct brcmft_dev *d, int k);
int brcmft_max_flowrings(struct brcmft_dev *d);
/* Put a completion (0) or -EBUSY when the ring is full. */
int brcmft_d2h_put(struct brcmft_dev *d, int ring, const void *item,
		   unsigned int len);
/* Hostile: publish an arbitrary write index for a completion ring. */
void brcmft_d2h_set_widx(struct brcmft_dev *d, int ring, unsigned short w);
void brcmft_d2h_restore_widx(struct brcmft_dev *d, int ring);
/* Hostile: publish an arbitrary read index for a submission ring. */
void brcmft_h2d_set_ridx(struct brcmft_dev *d, int ring, unsigned short r);
void brcmft_h2d_restore_ridx(struct brcmft_dev *d, int ring);
/* The interrupt: the driver processes its completion rings. */
void brcmft_irq(struct brcmft_dev *d);
/* Hostile TCM: overwrite a 32-bit word of the shared area. */
void brcmft_tcm_write32(struct brcmft_dev *d, unsigned int off,
			unsigned int v);

/* ---- brcmf_t_msgbuf.c: the dongle ---- */
struct brcmft_fw {
	/* An ioctl: buf holds max(inlen, outlen) bytes (the request, the
	 * reply goes back in place); *retlen = reply length.  Returns the
	 * firmware status (0 or a negative BCME_ code). */
	int (*ioctl)(void *ctx, int ifidx, unsigned int cmd, unsigned char *buf,
		     unsigned int inlen, unsigned int outlen,
		     unsigned int *retlen);
	/* A transmitted Ethernet frame. */
	void (*tx)(void *ctx, int ifidx, const unsigned char *frame,
		   unsigned int len);
	void *ctx;
};
void brcmft_dongle_start(struct brcmft_dev *d, const struct brcmft_fw *fw);
void brcmft_dongle_stop(void);
/* Start the thread again after brcmft_dongle_stop(), keeping what the
 * driver posted (buffers, open flow rings). */
void brcmft_dongle_resume(struct brcmft_dev *d, const struct brcmft_fw *fw);
/* Queue for delivery by the dongle thread (in order): an event (the whole
 * Ethernet frame with the vendor header), a received data frame, or a raw
 * completion item (hostile tests).  0 or -ENOMEM. */
int brcmft_send_event(int ifidx, const void *frame, unsigned int len);
int brcmft_send_rx(int ifidx, const void *frame, unsigned int len);
int brcmft_send_raw(int ring, const void *item, unsigned int len);
/* Wait until everything queued was delivered (and the driver ran its
 * interrupt for it), up to ms; 0 or -ETIME. */
int brcmft_dongle_flush(int ms);
/* Counters. */
struct brcmft_stats {
	unsigned long ioctls, tx_frames, events, rx_frames, raw, flow_creates,
		flow_deletes, dropped_no_buffer;
};
void brcmft_dongle_stats(struct brcmft_stats *s);
/* A raw completion of a random message type with random fields (hostile
 * device; for the fuzzer): fills item (up to len bytes) and returns the
 * completion ring it goes to. */
int brcmft_random_completion(unsigned int (*rnd)(void), void *item,
			     unsigned int len);

/* ---- brcmf_t_fw.c: the NVRAM parser ---- */
/* brcmf_fw_nvram_strip(): the stripped blob (kfree via brcmft_nvram_free)
 * or NULL. */
void *brcmft_nvram_strip(const unsigned char *data, unsigned long len,
			 unsigned int *new_len, unsigned short domain_nr,
			 unsigned short bus_nr);
void brcmft_nvram_free(void *p);

#endif /* HOST_WIFI_BRCMF_TEST_H */
