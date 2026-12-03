/* Host test of ath9k and the common Atheros library (host/test-wifi.sh
 * ath): the PCI table, receive descriptors from a hostile device through
 * the receive path's checks (ath9k/recv.c is part of this unit for its
 * static ath9k_rx_skb_preprocess), and the regulatory domain code of the
 * common library.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath9k/recv.c"
#include "kernel/dev/nic/wireless/ath/regd_common.h"
#include "ath_test.h"

int wl_init_ath9k_init(void);

/* ===========================================================================
 * PCI table
 * ======================================================================== */

void ath9kt_tables(void)
{
	const struct wl_pci_driver *drv = atht_pci_driver(wl_init_ath9k_init);
	const struct pci_device_id *id;
	int n = 0, sub = 0;

	T_ASSERT(drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		/* Atheros parts, some with a vendor's subsystem (PC OEM
		 * entries carrying feature flags in driver_data) */
		T_EQ(id->vendor, (u32)PCI_VENDOR_ID_ATHEROS);
		T_ASSERT(id->device >= 0x0023 && id->device <= 0x0037);
		T_EQ(id->driver_data & ~(kernel_ulong_t)0xffff, 0);
		if (id->subvendor != PCI_ANY_ID)
			sub++;
		n++;
	}
	T_ASSERT(n >= 100);
	kprintf("ath9k: %d PCI IDs (%d with a subsystem; no firmware)\n", n,
		sub);
}

/* ===========================================================================
 * Receive descriptors from a hostile device
 * ======================================================================== */

struct rxt {
	struct ath_softc *sc;
	struct ath_hw *ah;
	struct ieee80211_hw *hw;
	struct device dev;
};

static struct rxt *rxt_new(u32 mac_version, bool edma)
{
	struct rxt *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct ath_common *common;
	struct ath_hw *ah;

	T_ASSERT(t);
	device_initialize(&t->dev);
	dev_set_name(&t->dev, "ath9ktest");
	t->hw = ieee80211_alloc_hw(0, &ath9k_ops);
	T_ASSERT(t->hw);
	t->sc = kzalloc(sizeof(*t->sc), GFP_KERNEL);
	t->ah = ah = kzalloc(sizeof(*t->ah), GFP_KERNEL);
	T_ASSERT(t->sc && ah);
	t->sc->hw = t->hw;
	t->sc->sc_ah = ah;
	t->sc->dev = &t->dev;
	ah->dev = &t->dev;
	ah->hw = t->hw;
	ah->hw_version.macVersion = mac_version;
	ah->caps.hw_caps = ATH9K_HW_CAP_2GHZ | ATH9K_HW_CAP_5GHZ;
	if (edma) {
		ah->caps.hw_caps |= ATH9K_HW_CAP_EDMA;
		ah->caps.rx_status_len = sizeof(struct ar9003_rxs);
	}
	common = ath9k_hw_common(ah);
	common->ah = ah;
	common->hw = t->hw;
	common->priv = t->sc;
	common->rx_bufsize = roundup(IEEE80211_MAX_MPDU_LEN +
				     ah->caps.rx_status_len, 64);
	spin_lock_init(&t->sc->chan_lock);
	t->sc->cur_chan = &t->sc->chanctx[0];
	T_EQ(ath9k_cmn_init_channels_rates(common), 0);
	t->hw->wiphy->bands[NL80211_BAND_2GHZ] =
		&common->sbands[NL80211_BAND_2GHZ];
	t->hw->wiphy->bands[NL80211_BAND_5GHZ] =
		&common->sbands[NL80211_BAND_5GHZ];
	ah->curchan = &ah->channels[5];
	ah->curchan->chan = &common->sbands[NL80211_BAND_2GHZ].channels[5];
	ah->curchan->channel = ah->curchan->chan->center_freq;
	return t;
}

static void rxt_free(struct rxt *t)
{
	ieee80211_free_hw(t->hw);
	wl_devres_release_all(&t->dev);
	kfree(t->sc);
	kfree(t->ah);
	kfree(t);
}

/* What ath_rx_tasklet does with one completed buffer, up to the hand-off
 * to the stack: the descriptor checks, the length, the rate, padding. */
static int rx_frame(struct rxt *t, struct sk_buff *skb,
		    struct ath_rx_status *rs)
{
	struct ath_common *common = ath9k_hw_common(t->ah);
	struct ieee80211_rx_status rxs = {};
	bool decrypt_error = false;
	int ret;

	ret = ath9k_rx_skb_preprocess(t->sc, skb, rs, &rxs, &decrypt_error,
				      0);
	if (ret)
		return 0;
	if (rs->rs_more) {
		/* a fragment: what the tasklet keeps for the next buffer */
		T_ASSERT(rs->rs_datalen <=
			 common->rx_bufsize - t->ah->caps.rx_status_len);
		return 0;
	}
	T_ASSERT(rs->rs_datalen + t->ah->caps.rx_status_len <=
		 skb_tailroom(skb) + skb->len);
	skb_put(skb, rs->rs_datalen + t->ah->caps.rx_status_len);
	skb_pull(skb, t->ah->caps.rx_status_len);
	ath9k_cmn_rx_skb_postprocess(common, skb, rs, &rxs, decrypt_error);
	T_ASSERT(skb->len <= rs->rs_datalen);
	if (rxs.encoding == RX_ENC_LEGACY)
		T_ASSERT(rxs.rate_idx <
			 t->hw->wiphy->bands[rxs.band]->n_bitrates);
	T_ASSERT(rxs.band == NL80211_BAND_2GHZ);
	return 1;
}

static void rx_fuzz_edma(void)
{
	struct rxt *t = rxt_new(AR_SREV_VERSION_9300, true);
	struct ath_common *common = ath9k_hw_common(t->ah);
	int iters = atht_iters(100000), frames = 0, w0, i;

	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		struct sk_buff *skb = dev_alloc_skb(common->rx_bufsize);
		struct ar9003_rxs *rxsp;
		struct ath_rx_status rs = {};
		int ret;

		T_ASSERT(skb && skb_tailroom(skb) >= common->rx_bufsize);
		/* the device writes the status words at the head of the
		 * buffer, the frame behind them */
		atht_fill(skb->data, common->rx_bufsize);
		rxsp = (void *)skb->data;
		if (atht_rand() % 8) {
			rxsp->status11 |= AR_RxDone;
			rxsp->ds_info = (rxsp->ds_info & ~AR_DescId) |
					(0x168c << AR_DescId_S);
			rxsp->ds_info &= ~(AR_TxRxDesc | AR_CtrlStat);
		}
		if (!(atht_rand() % 3))
			rxsp->status11 |= AR_RxFrameOK;
		if (atht_rand() % 2)
			rxsp->status2 = (rxsp->status2 & ~AR_DataLen) |
					(atht_rand() % 1600);
		/* mostly a rate the band has (OFDM 6 Mbit/s, or an MCS) */
		if (atht_rand() % 4)
			rxsp->status1 = (rxsp->status1 & ~AR_RxRate) |
					((atht_rand() % 2 ? 0x0b : 0x80 |
					  (atht_rand() % 16)) << AR_RxRate_S);
		t->sc->cur_chan->rxfilter = atht_rand();
		ret = ath9k_hw_process_rxdesc_edma(t->ah, &rs, skb->data);
		if (!ret)
			frames += rx_frame(t, skb, &rs);
		else
			T_ASSERT(ret == -EINPROGRESS || ret == -EINVAL);
		dev_kfree_skb(skb);
	}
	kprintf("ath9k: AR9003 receive status fuzz: %d buffers, %d frames passed, %d warnings\n",
		iters, frames, g_test_warnings - w0);
	g_test_warnings = w0;
	rxt_free(t);
}

static void rx_fuzz_legacy(void)
{
	struct rxt *t = rxt_new(AR_SREV_VERSION_9280, false);
	struct ath_common *common = ath9k_hw_common(t->ah);
	struct ath_desc *ds = kzalloc(sizeof(*ds), GFP_KERNEL);
	int iters = atht_iters(100000), frames = 0, w0, i;

	T_ASSERT(ds);
	t->ah->hw_version.macRev = 2;
	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		struct sk_buff *skb = dev_alloc_skb(common->rx_bufsize);
		struct ar5416_desc *ads = AR5416DESC(ds);
		struct ath_rx_status rs = {};

		T_ASSERT(skb);
		atht_fill(skb->data, common->rx_bufsize);
		atht_fill(ds, sizeof(*ds));
		if (atht_rand() % 8)
			ads->ds_rxstatus8 |= AR_RxDone;
		if (!(atht_rand() % 3))
			ads->ds_rxstatus8 |= AR_RxFrameOK;
		if (atht_rand() % 2)
			ads->ds_rxstatus1 = (ads->ds_rxstatus1 & ~AR_DataLen) |
					    (atht_rand() % 1600);
		if (atht_rand() % 4)
			ads->ds_rxstatus0 = (ads->ds_rxstatus0 & ~AR_RxRate) |
					    ((atht_rand() % 2 ? 0x0b : 0x80 |
					      (atht_rand() % 16)) << AR_RxRate_S);
		t->sc->cur_chan->rxfilter = atht_rand();
		if (!ath9k_hw_rxprocdesc(t->ah, ds, &rs))
			frames += rx_frame(t, skb, &rs);
		dev_kfree_skb(skb);
	}
	kprintf("ath9k: AR9002 receive status fuzz: %d descriptors, %d frames passed, %d warnings\n",
		iters, frames, g_test_warnings - w0);
	g_test_warnings = w0;
	kfree(ds);
	rxt_free(t);
}

void ath9kt_rxdesc(void)
{
	rx_fuzz_edma();
	rx_fuzz_legacy();
}

/* ===========================================================================
 * Regulatory domains (the common library, ath/regd.c)
 * ======================================================================== */

static int regd_init(struct rxt *t, u16 rd)
{
	struct ath_common *common = ath9k_hw_common(t->ah);

	memset(&common->regulatory, 0, sizeof(common->regulatory));
	common->regulatory.current_rd = rd;
	return ath_regd_init(&common->regulatory, t->hw->wiphy, NULL);
}

void ath9kt_regd(void)
{
	struct rxt *t = rxt_new(AR_SREV_VERSION_9300, true);
	struct ath_regulatory *reg = &ath9k_hw_common(t->ah)->regulatory;
	struct ieee80211_channel *ch12;
	int i, ok = 0, world = 0;

	/* every country code of the EEPROM table maps to its regulatory
	 * domain pair and ISO name */
	for (i = 0; i < (int)ARRAY_SIZE(allCountries); i++) {
		const struct country_code_to_enum_rd *c = &allCountries[i];
		char a2[3];

		/* CTRY_DEFAULT with the country flag is 0x8000: sanitized to
		 * the world domain (checked below) */
		if (c->regDmnEnum == NO_ENUMRD || c->countryCode == CTRY_DEFAULT)
			continue;
		T_EQ(regd_init(t, COUNTRY_ERD_FLAG | c->countryCode), 0);
		T_ASSERT(reg->regpair);
		T_EQ(reg->regpair->reg_domain, c->regDmnEnum);
		T_ASSERT(reg->alpha2[0] == c->isoName[0] &&
			 reg->alpha2[1] == c->isoName[1]);
		T_EQ(reg->country_code, c->countryCode);
		a2[0] = c->isoName[0];
		a2[1] = c->isoName[1];
		a2[2] = 0;
		T_ASSERT(ath_regd_find_country_by_name(a2) != (u16)-1);
		ok++;
	}
	/* direct regulatory domain pair values (no country) */
	for (i = 0; i < (int)ARRAY_SIZE(regDomainPairs); i++) {
		u16 rd = regDomainPairs[i].reg_domain;

		if (rd == NO_ENUMRD)
			continue;
		if (regd_init(t, rd))
			continue; /* e.g. pairs only reachable via a country */
		T_ASSERT(reg->regpair && reg->regpair->reg_domain == rd);
		if (ath_is_world_regd(reg))
			world++;
		ok++;
	}
	T_ASSERT(world >= 5);
	/* well-known values: 0x0 (the default: US), 0x64 (world, the
	 * Atheros default), 0x8000 (sanitized to 0x64), Germany, Japan */
	T_EQ(regd_init(t, 0x0), 0);
	T_ASSERT(reg->alpha2[0] == 'U' && reg->alpha2[1] == 'S');
	T_EQ(regd_init(t, 0x64), 0);
	T_ASSERT(ath_is_world_regd(reg));
	/* world 0x64 has no rule for channels 12/13 (channels 1-11 only):
	 * channel 12 fits that rule with 10 MHz but not with 20 MHz, so it
	 * is off */
	ch12 = &t->hw->wiphy->bands[NL80211_BAND_2GHZ]->channels[11];
	T_EQ(ch12->center_freq, 2467);
	T_ASSERT(ch12->flags & IEEE80211_CHAN_DISABLED);
	T_EQ(regd_init(t, COUNTRY_ERD_FLAG), 0);
	T_EQ(reg->current_rd, 0x64);
	T_EQ(regd_init(t, COUNTRY_ERD_FLAG | CTRY_GERMANY), 0);
	T_ASSERT(reg->alpha2[0] == 'D' && reg->alpha2[1] == 'E');
	T_EQ(regd_init(t, COUNTRY_ERD_FLAG | CTRY_JAPAN), 0);
	T_ASSERT(reg->alpha2[0] == 'J' && reg->alpha2[1] == 'P');
	/* values no table knows are refused */
	T_EQ(regd_init(t, COUNTRY_ERD_FLAG | 0x3ffe), -EINVAL);
	T_EQ(regd_init(t, 0x7ffe), -EINVAL);
	/* every 16-bit EEPROM value: 0 or -EINVAL, and a printable alpha2
	 * when accepted */
	for (i = 0; i < 0x10000; i++) {
		int r = regd_init(t, (u16)i);

		T_ASSERT(r == 0 || r == -EINVAL);
		if (!r) {
			T_ASSERT(reg->regpair);
			T_ASSERT(reg->alpha2[0] >= '0' && reg->alpha2[0] <= 'Z');
			T_ASSERT(reg->alpha2[1] >= '0' && reg->alpha2[1] <= 'Z');
			(void)ath_regd_get_band_ctl(reg, NL80211_BAND_2GHZ);
			(void)ath_regd_get_band_ctl(reg, NL80211_BAND_5GHZ);
		}
	}
	kprintf("ath: regulatory: %d country/regdomain values mapped, %d world domains, 65536 EEPROM values checked\n",
		ok, world);
	rxt_free(t);
}
