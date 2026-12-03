/* Host test of ath5k (host/test-wifi.sh ath): the PCI table and the
 * receive path's handling of hostile status words.  ath5k/base.c is part
 * of this unit for its static helpers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath5k/base.c"
#include "ath_test.h"

int wl_init_ath5k_pci_driver(void);

/* ===========================================================================
 * PCI table
 * ======================================================================== */

void ath5kt_tables(void)
{
	const struct wl_pci_driver *drv =
		atht_pci_driver(wl_init_ath5k_pci_driver);
	const struct pci_device_id *id;
	int n = 0;

	T_ASSERT(drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		T_ASSERT(id->vendor == PCI_VENDOR_ID_ATHEROS ||
			 id->vendor == PCI_VENDOR_ID_3COM ||
			 id->vendor == PCI_VENDOR_ID_3COM_2);
		T_EQ(id->subvendor, (u32)PCI_ANY_ID);
		n++;
	}
	T_EQ(n, 21);
	kprintf("ath5k: %d PCI IDs (no firmware)\n", n);
}

/* ===========================================================================
 * Receive status words from a hostile device
 * ======================================================================== */

static void rx_one(struct ath5k_hw *ah, struct ath5k_desc *ds,
		   struct sk_buff *skb, int *frames)
{
	struct ath5k_rx_status rs;
	int ret, rix;

	ret = ah->ah_proc_rx_desc(ah, ds, &rs);
	if (ret == -EINPROGRESS)
		return;
	T_EQ(ret, 0);
	/* the status fields stay inside what the hardware words can hold
	 * and what the receive path indexes with them */
	T_ASSERT(rs.rs_datalen < 4096);
	T_ASSERT(rs.rs_rate < AR5K_MAX_RATES);
	T_ASSERT(rs.rs_keyix == AR5K_RXKEYIX_INVALID ||
		 rs.rs_keyix < AR5K_KEYTABLE_SIZE_5211);
	if (!ath5k_receive_frame_ok(ah, &rs))
		return;
	/* the receive tasklet: a length beyond the buffer is dropped (the
	 * buffer keeps its place on the ring) */
	if (rs.rs_datalen > skb_tailroom(skb))
		return;
	skb_put(skb, rs.rs_datalen);
	atht_fill(skb->data, skb->len);
	ath5k_remove_padding(skb);
	T_ASSERT(skb->len <= rs.rs_datalen);
	rix = ath5k_hw_to_driver_rix(ah, rs.rs_rate);
	T_ASSERT(rix >= 0 && rix < 12);
	(void)ath5k_rx_decrypted(ah, skb, &rs);
	(*frames)++;
}

static void rx_fuzz(int version, const char *name)
{
	struct ath5k_hw *ah = kzalloc(sizeof(*ah), GFP_KERNEL);
	struct ieee80211_supported_band sband = {};
	struct ieee80211_channel chan = {};
	struct ath5k_desc *ds = kzalloc(sizeof(*ds), GFP_KERNEL);
	struct ath_common *common;
	int iters = atht_iters(100000), frames = 0, w0, i;

	T_ASSERT(ah && ds);
	common = ath5k_hw_common(ah);
	common->priv = ah;
	common->rx_bufsize = roundup(IEEE80211_MAX_FRAME_LEN, 32);
	ah->ah_version = version;
	T_EQ(ath5k_hw_init_desc_functions(ah), 0);
	/* the receive rate table of the G band (the 5211 maps 4-bit codes
	 * as ath5k_setup_bands does) */
	sband.band = NL80211_BAND_2GHZ;
	sband.bitrates = &ah->rates[NL80211_BAND_2GHZ][0];
	memcpy(sband.bitrates, ath5k_rates, sizeof(ath5k_rates[0]) * 12);
	sband.n_bitrates = 12;
	ath5k_setup_rate_idx(ah, &sband);
	chan.band = NL80211_BAND_2GHZ;
	chan.center_freq = 2437;
	ah->curchan = &chan;
	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		struct sk_buff *skb = dev_alloc_skb(common->rx_bufsize);
		u32 *w = (u32 *)&ds->ud.ds_rx.rx_stat;

		T_ASSERT(skb);
		atht_fill(ds, sizeof(*ds));
		/* mostly done descriptors, some still owned by the device */
		if (atht_rand() % 8)
			w[1] |= AR5K_5212_RX_DESC_STATUS1_DONE |
				AR5K_5210_RX_DESC_STATUS1_DONE;
		/* a third of the frames without errors */
		if (!(atht_rand() % 3))
			w[1] |= AR5K_5212_RX_DESC_STATUS1_FRAME_RECEIVE_OK |
				AR5K_5210_RX_DESC_STATUS1_FRAME_RECEIVE_OK;
		/* mostly a rate code the band has (6 Mbit/s OFDM) */
		if (atht_rand() % 4) {
			w[0] &= ~AR5K_5212_RX_DESC_STATUS0_RECEIVE_RATE;
			w[0] |= AR5K_REG_SM(ATH5K_RATE_CODE_6M,
					    AR5K_5212_RX_DESC_STATUS0_RECEIVE_RATE);
		}
		rx_one(ah, ds, skb, &frames);
		dev_kfree_skb(skb);
	}
	kprintf("ath5k: %s receive status fuzz: %d descriptors, %d frames passed, %d warnings (unknown rate codes)\n",
		name, iters, frames, g_test_warnings - w0);
	g_test_warnings = w0;
	kfree(ds);
	kfree(ah);
}

void ath5kt_rxdesc(void)
{
	rx_fuzz(AR5K_AR5210, "AR5210");
	rx_fuzz(AR5K_AR5211, "AR5211");
	rx_fuzz(AR5K_AR5212, "AR5212");
}
