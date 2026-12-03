/* LikeOS net80211 -- rate control: the registry of rate control
 * algorithms (drivers may register their own), the per-station glue, and
 * our own algorithm "minstrel_ht" for drivers that leave rate selection
 * to the host (ath9k, rt2x00, rtlwifi, b43 ...).  Drivers with firmware
 * rate control (iwlwifi, mt76, rtw88/89, ath10k+) set
 * IEEE80211_HW_HAS_RATE_CONTROL and get none.
 *
 * The algorithm (in the spirit of the classic minstrel): every rate the
 * station and we share (legacy, HT MCS per stream count/width/guard
 * interval, VHT MCS per streams/width/GI) has a success probability kept
 * as an exponentially weighted average from the TX status reports, and
 * an expected throughput = probability x nominal rate.  An HT peer is
 * served with its MCS rates only, plus the CCK rates in 2.4 GHz when
 * the device can send them to HT peers (SUPPORTS_HT_CCK_RATES); legacy
 * OFDM rates are for non-HT peers.  Frames go out with a retry chain of
 * the best throughputs, the last entry the most reliable rate (as many
 * entries as the device takes, at most four: best, second, third, most
 * reliable); about one frame in sixteen samples another candidate (one that
 * could beat the current best) as its first rate.  Statistics are
 * recomputed every 50 ms (or after many reports).
 * Per-station state is protected by sta->rate_ctrl_lock (the TX path
 * and the status path may run on different CPUs).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Registry and per-station glue
 * ======================================================================== */

#define N80211_RC_MAX_ALGS 8
static const struct rate_control_ops *n80211_rc_algs[N80211_RC_MAX_ALGS];
static DEFINE_MUTEX(n80211_rc_mutex);

int ieee80211_rate_control_register(const struct rate_control_ops *ops)
{
	int i, free = -1;

	if (!ops->name)
		return -EINVAL;
	mutex_lock(&n80211_rc_mutex);
	for (i = 0; i < N80211_RC_MAX_ALGS; i++) {
		if (n80211_rc_algs[i] &&
		    !strcmp(n80211_rc_algs[i]->name, ops->name)) {
			mutex_unlock(&n80211_rc_mutex);
			return -EALREADY;
		}
		if (!n80211_rc_algs[i] && free < 0)
			free = i;
	}
	if (free < 0) {
		mutex_unlock(&n80211_rc_mutex);
		return -ENOSPC;
	}
	n80211_rc_algs[free] = ops;
	mutex_unlock(&n80211_rc_mutex);
	return 0;
}
EXPORT_SYMBOL(ieee80211_rate_control_register);

void ieee80211_rate_control_unregister(const struct rate_control_ops *ops)
{
	mutex_lock(&n80211_rc_mutex);
	for (int i = 0; i < N80211_RC_MAX_ALGS; i++)
		if (n80211_rc_algs[i] == ops)
			n80211_rc_algs[i] = NULL;
	mutex_unlock(&n80211_rc_mutex);
}
EXPORT_SYMBOL(ieee80211_rate_control_unregister);

static const struct rate_control_ops *n80211_rc_find(const char *name)
{
	const struct rate_control_ops *ops = NULL;

	mutex_lock(&n80211_rc_mutex);
	for (int i = 0; i < N80211_RC_MAX_ALGS; i++)
		if (n80211_rc_algs[i] && !strcmp(n80211_rc_algs[i]->name, name))
			ops = n80211_rc_algs[i];
	mutex_unlock(&n80211_rc_mutex);
	return ops;
}

int ieee80211_init_rate_ctrl_alg(struct ieee80211_local *local,
				 const char *name)
{
	const struct rate_control_ops *ops;
	struct rate_control_ref *ref;

	if (local->open_count)
		return -EBUSY;
	if (ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL))
		return 0;
	ops = n80211_rc_find(name ? name : "minstrel_ht");
	if (!ops)
		ops = n80211_rc_find("minstrel_ht");
	if (!ops)
		return -ENOENT;
	ref = kzalloc(sizeof(*ref), GFP_KERNEL);
	if (!ref)
		return -ENOMEM;
	ref->ops = ops;
	ref->priv = ops->alloc ? ops->alloc(&local->hw) : NULL;
	if (ops->alloc && !ref->priv) {
		kfree(ref);
		return -ENOMEM;
	}
	rate_control_deinitialize(local);
	local->rate_ctrl = ref;
	return 0;
}

void rate_control_deinitialize(struct ieee80211_local *local)
{
	struct rate_control_ref *ref = local->rate_ctrl;

	if (!ref)
		return;
	local->rate_ctrl = NULL;
	if (ref->ops->free)
		ref->ops->free(ref->priv);
	kfree(ref);
}

int rate_control_alloc_sta(struct sta_info *sta)
{
	struct rate_control_ref *ref = sta->local->rate_ctrl;

	if (!ref || !ref->ops->alloc_sta)
		return 0;
	sta->rate_ctrl_priv = ref->ops->alloc_sta(ref->priv, &sta->sta,
						  GFP_KERNEL);
	if (!sta->rate_ctrl_priv)
		return -ENOMEM;
	sta->rate_ctrl = ref;
	return 0;
}

void rate_control_free_sta(struct sta_info *sta)
{
	struct rate_control_ref *ref = sta->rate_ctrl;

	if (!ref)
		return;
	if (ref->ops->free_sta && sta->rate_ctrl_priv)
		ref->ops->free_sta(ref->priv, &sta->sta, sta->rate_ctrl_priv);
	sta->rate_ctrl_priv = NULL;
	sta->rate_ctrl = NULL;
}

void rate_control_rate_init(struct link_sta_info *link_sta)
{
	struct sta_info *sta = link_sta->sta;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct rate_control_ref *ref = sta->rate_ctrl;
	struct ieee80211_supported_band *sband;
	struct ieee80211_chanctx_conf *chanctx_conf;
	struct cfg80211_chan_def chandef;

	ieee80211_sta_init_nss(link_sta);
	if (!ref)
		return;
	rcu_read_lock();
	chanctx_conf = rcu_dereference(sdata->vif.bss_conf.chanctx_conf);
	if (WARN_ON(!chanctx_conf)) {
		rcu_read_unlock();
		return;
	}
	chandef = chanctx_conf->def;
	rcu_read_unlock();
	sband = sta->local->hw.wiphy->bands[chandef.chan->band];
	if (!sband)
		return;
	spin_lock_bh(&sta->rate_ctrl_lock);
	ref->ops->rate_init(ref->priv, sband, &chandef, &sta->sta,
			    sta->rate_ctrl_priv);
	spin_unlock_bh(&sta->rate_ctrl_lock);
	set_sta_flag(sta, WLAN_STA_RATE_CONTROL);
}

void rate_control_rate_update(struct ieee80211_local *local,
			      struct ieee80211_supported_band *sband,
			      struct link_sta_info *link_sta, u32 changed)
{
	struct sta_info *sta = link_sta->sta;
	struct rate_control_ref *ref = sta->rate_ctrl;
	struct ieee80211_chanctx_conf *chanctx_conf;
	struct cfg80211_chan_def chandef;

	if (ref && ref->ops->rate_update &&
	    test_sta_flag(sta, WLAN_STA_RATE_CONTROL)) {
		rcu_read_lock();
		chanctx_conf = rcu_dereference(sta->sdata->vif.bss_conf.chanctx_conf);
		if (!chanctx_conf) {
			rcu_read_unlock();
			return;
		}
		chandef = chanctx_conf->def;
		rcu_read_unlock();
		spin_lock_bh(&sta->rate_ctrl_lock);
		ref->ops->rate_update(ref->priv, sband, &chandef, &sta->sta,
				      sta->rate_ctrl_priv, changed);
		spin_unlock_bh(&sta->rate_ctrl_lock);
	}
	if (sta->uploaded)
		drv_link_sta_rc_update(local, sta->sdata, link_sta->pub,
				       changed);
}

static bool rc_no_data_or_no_ack_use_min(struct ieee80211_tx_rate_control *txrc)
{
	struct sk_buff *skb = txrc->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	__le16 fc = hdr->frame_control;

	return (info->flags & (IEEE80211_TX_CTL_NO_ACK |
			       IEEE80211_TX_CTL_USE_MINRATE)) ||
	       !ieee80211_is_data(fc);
}

static s8 n80211_lowest_rate(struct ieee80211_supported_band *sband,
			     struct ieee80211_sta *sta, u32 mask)
{
	int i;

	for (i = 0; i < sband->n_bitrates; i++) {
		if (!(mask & BIT(i)))
			continue;
		if (sta && !(sta->deflink.supp_rates[sband->band] & BIT(i)))
			continue;
		return (s8)i;
	}
	return 0;
}

bool rate_control_send_low(struct ieee80211_sta *pubsta,
			   struct ieee80211_tx_rate_control *txrc)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(txrc->skb);
	struct ieee80211_supported_band *sband = txrc->sband;
	int mcast_rate;
	bool use_basic = false;

	if (!pubsta || rc_no_data_or_no_ack_use_min(txrc)) {
		struct ieee80211_hdr *hdr = (void *)txrc->skb->data;

		info->control.rates[0].idx =
			n80211_lowest_rate(sband, pubsta,
					   txrc->rate_idx_mask ?
						   txrc->rate_idx_mask : ~0u);
		info->control.rates[0].count =
			(info->flags & IEEE80211_TX_CTL_NO_ACK) ? 1 : 4;
		info->control.rates[0].flags = 0;
		/* multicast at the BSS's mcast rate, if one is set */
		if (txrc->bss_conf && is_multicast_ether_addr(hdr->addr1)) {
			mcast_rate = txrc->bss_conf->mcast_rate[sband->band];
			if (mcast_rate > 0 && mcast_rate <= sband->n_bitrates) {
				info->control.rates[0].idx = (s8)(mcast_rate - 1);
				use_basic = true;
			}
		}
		(void)use_basic;
		return true;
	}
	return false;
}

static void rate_fixup_ratelist(struct ieee80211_tx_info *info,
				struct ieee80211_supported_band *sband,
				int max_rates, bool has_table)
{
	int i;

	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++) {
		struct ieee80211_tx_rate *r = &info->control.rates[i];

		if (i >= max_rates) {
			r->idx = -1;
			r->count = 0;
			continue;
		}
		if (r->idx < 0)
			continue;
		/* legacy indexes must exist in the band */
		if (!(r->flags & (IEEE80211_TX_RC_MCS |
				  IEEE80211_TX_RC_VHT_MCS)) &&
		    r->idx >= sband->n_bitrates) {
			r->idx = -1;
			r->count = 0;
		}
		if ((r->flags & IEEE80211_TX_RC_MCS) && r->idx > 76) {
			r->idx = -1;
			r->count = 0;
		}
		if (r->idx >= 0 && !r->count)
			r->count = 1;
	}
	/* never leave the first rate unset (unless the driver takes the
	 * station's rate table) */
	if (info->control.rates[0].idx < 0 && !has_table) {
		info->control.rates[0].idx = 0;
		info->control.rates[0].flags = 0;
		info->control.rates[0].count = 2;
	}
}

void rate_control_get_rate(struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta,
			   struct ieee80211_tx_rate_control *txrc)
{
	struct rate_control_ref *ref = sdata->local->rate_ctrl;
	struct ieee80211_sta *ista = NULL;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(txrc->skb);
	int i;

	if (!ref && !ieee80211_hw_check(&sdata->local->hw, HAS_RATE_CONTROL))
		return;
	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++) {
		info->control.rates[i].idx = -1;
		info->control.rates[i].flags = 0;
		info->control.rates[i].count = 0;
	}
	if (ieee80211_hw_check(&sdata->local->hw, HAS_RATE_CONTROL))
		return;
	if (sta && test_sta_flag(sta, WLAN_STA_RATE_CONTROL))
		ista = &sta->sta;
	if (ista && sta->rate_ctrl_priv && sta->rate_ctrl) {
		if (rate_control_send_low(ista, txrc))
			goto out;
		spin_lock_bh(&sta->rate_ctrl_lock);
		sta->rate_ctrl->ops->get_rate(sta->rate_ctrl->priv, ista,
					      sta->rate_ctrl_priv, txrc);
		spin_unlock_bh(&sta->rate_ctrl_lock);
	} else {
		rate_control_send_low(NULL, txrc);
	}
out:
	rate_fixup_ratelist(info, txrc->sband, sdata->local->hw.max_rates,
			    ista && rcu_access_pointer(ista->rates));
}

void rate_control_tx_status(struct ieee80211_local *local,
			    struct ieee80211_tx_status *st)
{
	struct sta_info *sta;
	struct rate_control_ref *ref;
	struct ieee80211_supported_band *sband;
	struct ieee80211_chanctx_conf *conf;

	if (!st->sta)
		return;
	sta = container_of_sta(st->sta);
	ref = sta->rate_ctrl;
	if (!ref || !test_sta_flag(sta, WLAN_STA_RATE_CONTROL))
		return;
	conf = rcu_dereference(sta->sdata->vif.bss_conf.chanctx_conf);
	if (!conf)
		return;
	sband = local->hw.wiphy->bands[conf->def.chan->band];
	if (!sband)
		return;
	spin_lock_bh(&sta->rate_ctrl_lock);
	if (ref->ops->tx_status_ext)
		ref->ops->tx_status_ext(ref->priv, sband, sta->rate_ctrl_priv,
					st);
	else if (st->skb && ref->ops->tx_status)
		ref->ops->tx_status(ref->priv, sband, st->sta,
				    sta->rate_ctrl_priv, st->skb);
	spin_unlock_bh(&sta->rate_ctrl_lock);
}

int rate_control_set_rates(struct ieee80211_hw *hw,
			   struct ieee80211_sta *pubsta,
			   struct ieee80211_sta_rates *rates)
{
	struct sta_info *sta = container_of_sta(pubsta);
	struct ieee80211_sta_rates *old;

	(void)hw;
	old = rcu_dereference_protected(pubsta->rates, true);
	rcu_assign_pointer(pubsta->rates, rates);
	if (old)
		kfree_rcu(old, rcu_head);
	if (sta->uploaded)
		drv_sta_rate_tbl_update(hw_to_local(hw), sta->sdata, pubsta);
	return 0;
}
EXPORT_SYMBOL(rate_control_set_rates);

void ieee80211_get_tx_rates(struct ieee80211_vif *vif,
			    struct ieee80211_sta *sta, struct sk_buff *skb,
			    struct ieee80211_tx_rate *dest, int max_rates)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_sta_rates *ratetbl = NULL;
	int i, n = min_t(int, max_rates, IEEE80211_TX_RATE_TABLE_SIZE);

	if (n <= 0)
		return;
	if (sta && !info->control.skip_table)
		ratetbl = rcu_dereference(sta->rates);
	/* Slot by slot: the frame's own rate where it has one (a probing
	 * rate from minstrel in slot 0, say), else the station's rate table
	 * at the same slot; the list ends at the first unused slot. */
	for (i = 0; i < n; i++) {
		if (i < IEEE80211_TX_MAX_RATES &&
		    info->control.rates[i].idx >= 0 &&
		    info->control.rates[i].count) {
			if (dest != info->control.rates)
				dest[i] = info->control.rates[i];
		} else if (ratetbl) {
			dest[i].idx = ratetbl->rate[i].idx;
			dest[i].flags = ratetbl->rate[i].flags;
			if (info->control.use_rts)
				dest[i].count = ratetbl->rate[i].count_rts;
			else if (info->control.use_cts_prot)
				dest[i].count = ratetbl->rate[i].count_cts;
			else
				dest[i].count = ratetbl->rate[i].count;
		} else {
			dest[i].idx = -1;
			dest[i].count = 0;
		}
		if (dest[i].idx < 0 || !dest[i].count)
			break;
	}
	for (; i < n; i++) {
		dest[i].idx = -1;
		dest[i].count = 0;
	}
	/* Nothing to send at (no table yet, a frame rate control left
	 * alone): the lowest rate of the band. */
	if (dest[0].idx < 0 && vif && info->band < NUM_NL80211_BANDS) {
		struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
		struct ieee80211_supported_band *sband =
			sdata->local->hw.wiphy->bands[info->band];

		if (sband && sband->n_bitrates) {
			dest[0].idx = n80211_lowest_rate(sband, sta, ~0u);
			dest[0].flags = 0;
			dest[0].count = (info->flags & IEEE80211_TX_CTL_NO_ACK) ?
						1 :
						max_t(int, 1,
						      sdata->local->hw.max_rate_tries);
		}
	}
}
EXPORT_SYMBOL(ieee80211_get_tx_rates);

void sta_set_rate_info_tx(struct sta_info *sta,
			  const struct ieee80211_tx_rate *rate,
			  struct rate_info *rinfo)
{
	memset(rinfo, 0, sizeof(*rinfo));
	rinfo->flags = 0;
	if (rate->flags & IEEE80211_TX_RC_MCS) {
		rinfo->flags |= RATE_INFO_FLAGS_MCS;
		rinfo->mcs = rate->idx;
	} else if (rate->flags & IEEE80211_TX_RC_VHT_MCS) {
		rinfo->flags |= RATE_INFO_FLAGS_VHT_MCS;
		rinfo->mcs = ieee80211_rate_get_vht_mcs(rate);
		rinfo->nss = ieee80211_rate_get_vht_nss(rate);
	} else {
		struct ieee80211_supported_band *sband;
		struct ieee80211_chanctx_conf *conf;

		rcu_read_lock();
		conf = rcu_dereference(sta->sdata->vif.bss_conf.chanctx_conf);
		sband = conf ? sta->local->hw.wiphy->bands[conf->def.chan->band] :
			       NULL;
		if (sband && rate->idx >= 0 && rate->idx < sband->n_bitrates)
			rinfo->legacy = sband->bitrates[rate->idx].bitrate;
		rcu_read_unlock();
	}
	if (rate->flags & IEEE80211_TX_RC_40_MHZ_WIDTH)
		rinfo->bw = RATE_INFO_BW_40;
	else if (rate->flags & IEEE80211_TX_RC_80_MHZ_WIDTH)
		rinfo->bw = RATE_INFO_BW_80;
	else if (rate->flags & IEEE80211_TX_RC_160_MHZ_WIDTH)
		rinfo->bw = RATE_INFO_BW_160;
	else
		rinfo->bw = RATE_INFO_BW_20;
	if (rate->flags & IEEE80211_TX_RC_SHORT_GI)
		rinfo->flags |= RATE_INFO_FLAGS_SHORT_GI;
}

/* ===========================================================================
 * minstrel_ht
 * ======================================================================== */

#define MINSTREL_MAX_RATES 160
#define MINSTREL_SCALE 1024 /* probability 1.0 */
#define MINSTREL_EWMA_WEIGHT 75 /* % of the old value */
#define MINSTREL_UPDATE_MS 50
#define MINSTREL_UPDATE_ATTEMPTS 2048
#define MINSTREL_SAMPLE_INTERVAL 16
#define MINSTREL_FRAC(v) ((v) * MINSTREL_SCALE)

enum minstrel_kind {
	MINSTREL_LEGACY,
	MINSTREL_HT,
	MINSTREL_VHT,
};

struct minstrel_rate {
	u8 kind;
	u8 idx; /* legacy index, HT MCS (0..31), VHT MCS (0..9) */
	u8 nss; /* VHT */
	u8 bw; /* 0 = 20, 1 = 40, 2 = 80, 3 = 160 */
	u8 sgi;
	u32 nominal; /* 100 kbit/s */
	u32 attempts, success; /* since the last update */
	u64 att_hist, succ_hist;
	u32 prob; /* EWMA, MINSTREL_SCALE = 1.0 */
	u32 tp; /* expected throughput, 100 kbit/s */
	unsigned long last_sample;
	bool has_stats;
};

struct minstrel_sta {
	struct minstrel_rate r[MINSTREL_MAX_RATES];
	int n;
	int max_tp, max_tp2, max_tp3, max_prob;
	unsigned long last_update;
	u32 attempts_since_update;
	u32 frame_count;
	u32 sample_seed;
	u16 sample_idx;
	bool use_table;
	struct ieee80211_hw *hw;
};

struct minstrel_priv {
	struct ieee80211_hw *hw;
	unsigned int max_retry;
};

/* HT MCS 0..7, 20 MHz long GI, one stream, in 100 kbit/s */
static const u16 minstrel_ht20_rates[8] = { 65, 130, 195, 260, 390, 520, 585, 650 };
/* 40 MHz long GI, one stream */
static const u16 minstrel_ht40_rates[8] = { 135, 270, 405, 540, 810, 1080, 1215, 1350 };
/* VHT MCS 0..9, one stream, long GI: 20/40/80/160 MHz */
static const u16 minstrel_vht_rates[4][10] = {
	{ 65, 130, 195, 260, 390, 520, 585, 650, 780, 0 },
	{ 135, 270, 405, 540, 810, 1080, 1215, 1350, 1620, 1800 },
	{ 293, 585, 878, 1170, 1755, 2340, 2633, 2925, 3510, 3900 },
	{ 585, 1170, 1755, 2340, 3510, 4680, 5265, 5850, 7020, 7800 },
};

static void minstrel_add(struct minstrel_sta *ms, u8 kind, u8 idx, u8 nss,
			 u8 bw, u8 sgi, u32 nominal)
{
	struct minstrel_rate *r;

	if (ms->n >= MINSTREL_MAX_RATES || !nominal)
		return;
	r = &ms->r[ms->n++];
	memset(r, 0, sizeof(*r));
	r->kind = kind;
	r->idx = idx;
	r->nss = nss;
	r->bw = bw;
	r->sgi = sgi;
	r->nominal = sgi ? nominal * 10 / 9 : nominal;
	/* untested rates start at a modest guess: half of them work */
	r->prob = MINSTREL_FRAC(1) / 2;
	r->tp = r->nominal * r->prob / MINSTREL_SCALE;
}

static void minstrel_build(struct minstrel_sta *ms,
			   struct ieee80211_supported_band *sband,
			   struct cfg80211_chan_def *chandef,
			   struct ieee80211_sta *sta)
{
	struct ieee80211_link_sta *ls = &sta->deflink;
	u32 supp = ls->supp_rates[sband->band];
	int i, bw_max;
	bool ht40;

	ms->n = 0;
	for (i = 0; i < sband->n_bitrates && i < 32; i++) {
		bool cck = sband->band == NL80211_BAND_2GHZ &&
			   !(sband->bitrates[i].flags & IEEE80211_RATE_ERP_G);

		if (!(supp & BIT(i)))
			continue;
		/* an HT peer: CCK only, where the device sends it to HT
		 * peers; no OFDM legacy rates */
		if (ls->ht_cap.ht_supported && sband->ht_cap.ht_supported &&
		    (!cck || !ieee80211_hw_check(ms->hw, SUPPORTS_HT_CCK_RATES)))
			continue;
		minstrel_add(ms, MINSTREL_LEGACY, (u8)i, 1, 0, 0,
			     sband->bitrates[i].bitrate);
	}
	if (ls->ht_cap.ht_supported && sband->ht_cap.ht_supported) {
		ht40 = ls->bandwidth >= IEEE80211_STA_RX_BW_40 &&
		       chandef->width >= NL80211_CHAN_WIDTH_40 &&
		       chandef->width != NL80211_CHAN_WIDTH_20_NOHT;
		for (i = 0; i < 32; i++) {
			u8 nss = (u8)(i / 8 + 1);
			u32 base;

			if (!(ls->ht_cap.mcs.rx_mask[i / 8] & BIT(i % 8)))
				continue;
			if (!(sband->ht_cap.mcs.rx_mask[i / 8] & BIT(i % 8)))
				continue;
			base = minstrel_ht20_rates[i % 8] * nss;
			minstrel_add(ms, MINSTREL_HT, (u8)i, nss, 0, 0, base);
			if (ls->ht_cap.cap & IEEE80211_HT_CAP_SGI_20)
				minstrel_add(ms, MINSTREL_HT, (u8)i, nss, 0, 1,
					     base);
			if (ht40) {
				base = minstrel_ht40_rates[i % 8] * nss;
				minstrel_add(ms, MINSTREL_HT, (u8)i, nss, 1, 0,
					     base);
				if (ls->ht_cap.cap & IEEE80211_HT_CAP_SGI_40)
					minstrel_add(ms, MINSTREL_HT, (u8)i, nss,
						     1, 1, base);
			}
		}
	}
	if (ls->vht_cap.vht_supported && sband->vht_cap.vht_supported) {
		u16 map = le16_to_cpu(ls->vht_cap.vht_mcs.rx_mcs_map);

		switch (ls->bandwidth) {
		case IEEE80211_STA_RX_BW_160:
		case IEEE80211_STA_RX_BW_320:
			bw_max = 3;
			break;
		case IEEE80211_STA_RX_BW_80:
			bw_max = 2;
			break;
		case IEEE80211_STA_RX_BW_40:
			bw_max = 1;
			break;
		default:
			bw_max = 0;
			break;
		}
		if (chandef->width == NL80211_CHAN_WIDTH_20 ||
		    chandef->width == NL80211_CHAN_WIDTH_20_NOHT)
			bw_max = 0;
		else if (chandef->width == NL80211_CHAN_WIDTH_40)
			bw_max = min(bw_max, 1);
		else if (chandef->width == NL80211_CHAN_WIDTH_80)
			bw_max = min(bw_max, 2);
		/* the widest width only, plus 20 MHz as fallback */
		for (int nss = 1; nss <= 4; nss++) {
			int cap = (map >> (2 * (nss - 1))) & 3;
			int max_mcs;

			if (cap == IEEE80211_VHT_MCS_NOT_SUPPORTED)
				continue;
			max_mcs = cap == IEEE80211_VHT_MCS_SUPPORT_0_7 ? 7 :
				  cap == IEEE80211_VHT_MCS_SUPPORT_0_8 ? 8 : 9;
			for (int bw = 0; bw <= bw_max; bw++) {
				if (bw != 0 && bw != bw_max)
					continue;
				for (int mcs = 0; mcs <= max_mcs; mcs++) {
					u32 base = minstrel_vht_rates[bw][mcs] *
						   (u32)nss;
					bool sgi = (bw == 2 &&
						    (ls->vht_cap.cap &
						     IEEE80211_VHT_CAP_SHORT_GI_80)) ||
						   (bw == 3 &&
						    (ls->vht_cap.cap &
						     IEEE80211_VHT_CAP_SHORT_GI_160));

					minstrel_add(ms, MINSTREL_VHT, (u8)mcs,
						     (u8)nss, (u8)bw, 0, base);
					if (sgi)
						minstrel_add(ms, MINSTREL_VHT,
							     (u8)mcs, (u8)nss,
							     (u8)bw, 1, base);
				}
			}
		}
	}
	if (!ms->n)
		minstrel_add(ms, MINSTREL_LEGACY, 0, 1, 0, 0,
			     sband->n_bitrates ? sband->bitrates[0].bitrate : 10);
}

static void minstrel_pick(struct minstrel_sta *ms)
{
	int i, best = 0, second = -1, third = -1, reliable = 0;

	for (i = 0; i < ms->n; i++) {
		struct minstrel_rate *r = &ms->r[i];

		if (r->tp > ms->r[best].tp)
			best = i;
		if (r->prob > ms->r[reliable].prob ||
		    (r->prob == ms->r[reliable].prob &&
		     r->tp > ms->r[reliable].tp))
			reliable = i;
	}
	for (i = 0; i < ms->n; i++) {
		if (i == best)
			continue;
		if (second < 0 || ms->r[i].tp > ms->r[second].tp)
			second = i;
	}
	for (i = 0; i < ms->n; i++) {
		if (i == best || i == second)
			continue;
		if (third < 0 || ms->r[i].tp > ms->r[third].tp)
			third = i;
	}
	ms->max_tp = best;
	ms->max_tp2 = second < 0 ? best : second;
	ms->max_tp3 = third < 0 ? ms->max_tp2 : third;
	ms->max_prob = reliable;
}

static void minstrel_update_stats(struct minstrel_sta *ms)
{
	int i;

	for (i = 0; i < ms->n; i++) {
		struct minstrel_rate *r = &ms->r[i];

		if (r->attempts) {
			u32 cur = (u32)((u64)r->success * MINSTREL_SCALE /
					r->attempts);

			if (cur > MINSTREL_SCALE)
				cur = MINSTREL_SCALE;
			if (!r->has_stats)
				r->prob = cur;
			else
				r->prob = (r->prob * MINSTREL_EWMA_WEIGHT +
					   cur * (100 - MINSTREL_EWMA_WEIGHT)) /
					  100;
			r->has_stats = true;
			r->att_hist += r->attempts;
			r->succ_hist += r->success;
			r->attempts = 0;
			r->success = 0;
		}
		/* below 10% success a rate is worth nothing */
		if (r->prob < MINSTREL_SCALE / 10)
			r->tp = 0;
		else
			r->tp = (u32)((u64)r->nominal * r->prob / MINSTREL_SCALE);
	}
	minstrel_pick(ms);
	ms->attempts_since_update = 0;
	ms->last_update = jiffies;
}

static void minstrel_set_txrate(struct minstrel_sta *ms, int i,
				struct ieee80211_tx_rate *rate, u8 count)
{
	struct minstrel_rate *r = &ms->r[i];

	rate->count = count;
	rate->flags = 0;
	switch (r->kind) {
	case MINSTREL_LEGACY:
		rate->idx = (s8)r->idx;
		break;
	case MINSTREL_HT:
		rate->idx = (s8)r->idx;
		rate->flags |= IEEE80211_TX_RC_MCS;
		break;
	case MINSTREL_VHT:
		ieee80211_rate_set_vht(rate, r->idx, r->nss);
		rate->flags |= IEEE80211_TX_RC_VHT_MCS;
		break;
	}
	if (r->sgi)
		rate->flags |= IEEE80211_TX_RC_SHORT_GI;
	switch (r->bw) {
	case 1:
		rate->flags |= IEEE80211_TX_RC_40_MHZ_WIDTH;
		break;
	case 2:
		rate->flags |= IEEE80211_TX_RC_80_MHZ_WIDTH;
		break;
	case 3:
		rate->flags |= IEEE80211_TX_RC_160_MHZ_WIDTH;
		break;
	default:
		break;
	}
}

static int minstrel_find(struct minstrel_sta *ms,
			 const struct ieee80211_tx_rate *rate)
{
	int i;
	u8 kind, idx, nss = 1, bw = 0, sgi;

	if (rate->idx < 0)
		return -1;
	if (rate->flags & IEEE80211_TX_RC_VHT_MCS) {
		kind = MINSTREL_VHT;
		idx = ieee80211_rate_get_vht_mcs(rate);
		nss = ieee80211_rate_get_vht_nss(rate);
	} else if (rate->flags & IEEE80211_TX_RC_MCS) {
		kind = MINSTREL_HT;
		idx = (u8)rate->idx;
	} else {
		kind = MINSTREL_LEGACY;
		idx = (u8)rate->idx;
	}
	if (rate->flags & IEEE80211_TX_RC_40_MHZ_WIDTH)
		bw = 1;
	else if (rate->flags & IEEE80211_TX_RC_80_MHZ_WIDTH)
		bw = 2;
	else if (rate->flags & IEEE80211_TX_RC_160_MHZ_WIDTH)
		bw = 3;
	sgi = !!(rate->flags & IEEE80211_TX_RC_SHORT_GI);
	for (i = 0; i < ms->n; i++) {
		struct minstrel_rate *r = &ms->r[i];

		if (r->kind == kind && r->idx == idx && r->bw == bw &&
		    r->sgi == sgi && (kind != MINSTREL_VHT || r->nss == nss))
			return i;
	}
	return -1;
}

static void minstrel_update_table(struct minstrel_priv *mp,
				  struct minstrel_sta *ms,
				  struct ieee80211_sta *sta)
{
	struct ieee80211_sta_rates *rates;
	struct ieee80211_tx_rate tmp;
	int tp[3] = { ms->max_tp, ms->max_tp2, ms->max_tp3 };
	int max_rates = min_t(int, mp->hw->max_rates, IEEE80211_TX_RATE_TABLE_SIZE);
	int chain[IEEE80211_TX_RATE_TABLE_SIZE], n = 0;

	if (!ms->use_table)
		return;
	/* the best throughputs, the last entry kept for the most
	 * reliable rate */
	chain[n++] = ms->max_tp;
	for (; n < max_rates - 1; n++)
		chain[n] = tp[n];
	if (n < max_rates)
		chain[n++] = ms->max_prob;
	rates = kzalloc(sizeof(*rates), GFP_ATOMIC);
	if (!rates)
		return;
	for (int i = 0; i < IEEE80211_TX_RATE_TABLE_SIZE; i++) {
		if (i >= n) {
			rates->rate[i].idx = -1;
			continue;
		}
		minstrel_set_txrate(ms, chain[i], &tmp, 2);
		rates->rate[i].idx = tmp.idx;
		rates->rate[i].flags = tmp.flags;
		rates->rate[i].count = (u8)min_t(unsigned int, 2, mp->max_retry);
		rates->rate[i].count_cts = rates->rate[i].count;
		rates->rate[i].count_rts = rates->rate[i].count;
	}
	rate_control_set_rates(mp->hw, sta, rates);
}

static void *minstrel_ht_alloc(struct ieee80211_hw *hw)
{
	struct minstrel_priv *mp = kzalloc(sizeof(*mp), GFP_ATOMIC);

	if (!mp)
		return NULL;
	mp->hw = hw;
	mp->max_retry = hw->max_rate_tries ? hw->max_rate_tries : 7;
	return mp;
}

static void minstrel_ht_free(void *priv)
{
	kfree(priv);
}

static void *minstrel_ht_alloc_sta(void *priv, struct ieee80211_sta *sta,
				   gfp_t gfp)
{
	struct minstrel_priv *mp = priv;
	struct minstrel_sta *ms = kzalloc(sizeof(*ms), gfp);

	(void)sta;
	if (!ms)
		return NULL;
	ms->hw = mp->hw;
	ms->sample_seed = get_random_u32() | 1;
	return ms;
}

static void minstrel_ht_free_sta(void *priv, struct ieee80211_sta *sta,
				 void *priv_sta)
{
	(void)priv;
	(void)sta;
	kfree(priv_sta);
}

static void minstrel_ht_rate_init(void *priv,
				  struct ieee80211_supported_band *sband,
				  struct cfg80211_chan_def *chandef,
				  struct ieee80211_sta *sta, void *priv_sta)
{
	struct minstrel_priv *mp = priv;
	struct minstrel_sta *ms = priv_sta;

	minstrel_build(ms, sband, chandef, sta);
	ms->use_table = ieee80211_hw_check(mp->hw, SUPPORTS_RC_TABLE);
	ms->last_update = jiffies;
	minstrel_pick(ms);
	minstrel_update_table(mp, ms, sta);
}

static void minstrel_ht_rate_update(void *priv,
				    struct ieee80211_supported_band *sband,
				    struct cfg80211_chan_def *chandef,
				    struct ieee80211_sta *sta, void *priv_sta,
				    u32 changed)
{
	(void)changed;
	minstrel_ht_rate_init(priv, sband, chandef, sta, priv_sta);
}

static void minstrel_ht_tx_status_ext(void *priv,
				      struct ieee80211_supported_band *sband,
				      void *priv_sta,
				      struct ieee80211_tx_status *st)
{
	struct minstrel_priv *mp = priv;
	struct minstrel_sta *ms = priv_sta;
	struct ieee80211_tx_info *info = st->info;
	bool acked = info->flags & IEEE80211_TX_STAT_ACK;
	int last = -1, i, j;
	u32 frames = 1, acked_frames = acked ? 1 : 0;

	(void)sband;
	if (!ms || !ms->n)
		return;
	if (info->flags & IEEE80211_TX_STAT_AMPDU) {
		frames = info->status.ampdu_len ? info->status.ampdu_len : 1;
		acked_frames = info->status.ampdu_ack_len;
		if (acked_frames > frames)
			acked_frames = frames;
	}
	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++) {
		if (info->status.rates[i].idx < 0 ||
		    !info->status.rates[i].count)
			break;
		last = i;
	}
	for (i = 0; i <= last; i++) {
		j = minstrel_find(ms, &info->status.rates[i]);
		if (j < 0)
			continue;
		ms->r[j].attempts += info->status.rates[i].count * frames;
		ms->attempts_since_update += info->status.rates[i].count;
		if (i == last)
			ms->r[j].success += acked_frames;
	}
	if (time_after(jiffies, ms->last_update +
					msecs_to_jiffies(MINSTREL_UPDATE_MS)) ||
	    ms->attempts_since_update >= MINSTREL_UPDATE_ATTEMPTS) {
		int old = ms->max_tp;

		minstrel_update_stats(ms);
		if (old != ms->max_tp && st->sta)
			minstrel_update_table(mp, ms, st->sta);
	}
}

static u32 minstrel_rand(struct minstrel_sta *ms)
{
	ms->sample_seed = ms->sample_seed * 1103515245u + 12345u;
	return ms->sample_seed >> 8;
}

static void minstrel_ht_get_rate(void *priv, struct ieee80211_sta *sta,
				 void *priv_sta,
				 struct ieee80211_tx_rate_control *txrc)
{
	struct minstrel_priv *mp = priv;
	struct minstrel_sta *ms = priv_sta;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(txrc->skb);
	struct ieee80211_tx_rate *rates = info->control.rates;
	u8 tries = (u8)min_t(unsigned int, 2, mp->max_retry);
	int first = ms->max_tp;

	(void)sta;
	if (!ms->n)
		return;
	if (ms->max_tp >= ms->n)
		minstrel_pick(ms);
	ms->frame_count++;
	/* sample a candidate that could do better, now and then */
	if (!(info->flags & IEEE80211_TX_CTL_NO_ACK) &&
	    ms->frame_count % MINSTREL_SAMPLE_INTERVAL == 0 && ms->n > 1) {
		int cand = (int)(minstrel_rand(ms) % (u32)ms->n);
		struct minstrel_rate *r = &ms->r[cand];

		/* only rates whose nominal rate beats the current best's
		 * expected throughput, not sampled in the last 100 ms */
		if (r->nominal > ms->r[ms->max_tp].tp && cand != ms->max_tp &&
		    time_after(jiffies, r->last_sample + msecs_to_jiffies(100))) {
			r->last_sample = jiffies;
			first = cand;
			info->flags |= IEEE80211_TX_CTL_RATE_CTRL_PROBE;
		}
	}
	{
		/* the chain: the first rate (best, or the sample), the
		 * next best throughputs, the last entry the most reliable
		 * rate */
		int tp[4] = { ms->max_tp, ms->max_tp2, ms->max_tp3, ms->max_tp3 };
		int max_rates = min_t(int, mp->hw->max_rates, IEEE80211_TX_RATE_TABLE_SIZE);
		int i = 0, k = first == ms->max_tp ? 1 : 0;

		minstrel_set_txrate(ms, first, &rates[i++], tries);
		for (; i < max_rates - 1; i++)
			minstrel_set_txrate(ms, tp[k++], &rates[i], tries);
		if (i < max_rates)
			minstrel_set_txrate(ms, ms->max_prob, &rates[i++], tries);
		if (i < IEEE80211_TX_MAX_RATES)
			rates[i].idx = -1;
	}
	if (ms->use_table && first == ms->max_tp) {
		/* the driver uses the station's table */
		rates[0].idx = -1;
		info->control.skip_table = 0;
	}
}

static u32 minstrel_ht_get_expected_throughput(void *priv_sta)
{
	struct minstrel_sta *ms = priv_sta;

	if (!ms || !ms->n)
		return 0;
	/* kbit/s */
	return ms->r[ms->max_tp].tp * 100;
}

static const struct rate_control_ops n80211_minstrel_ht = {
	.name = "minstrel_ht",
	/* the stack opens A-MPDU sessions for its stations (agg_tx.c) */
	.capa = RATE_CTRL_CAPA_AMPDU_TRIGGER,
	.alloc = minstrel_ht_alloc,
	.free = minstrel_ht_free,
	.alloc_sta = minstrel_ht_alloc_sta,
	.free_sta = minstrel_ht_free_sta,
	.rate_init = minstrel_ht_rate_init,
	.rate_update = minstrel_ht_rate_update,
	.tx_status_ext = minstrel_ht_tx_status_ext,
	.get_rate = minstrel_ht_get_rate,
	.get_expected_throughput = minstrel_ht_get_expected_throughput,
};

int rc80211_minstrel_init(void)
{
	return ieee80211_rate_control_register(&n80211_minstrel_ht);
}

void rc80211_minstrel_exit(void)
{
	ieee80211_rate_control_unregister(&n80211_minstrel_ht);
}

/* for the host tests: the chosen best rate of a station */
int n80211_minstrel_best(struct ieee80211_sta *pubsta,
			 struct ieee80211_tx_rate *out)
{
	struct sta_info *sta = container_of_sta(pubsta);
	struct minstrel_sta *ms = sta->rate_ctrl_priv;

	if (!ms || !ms->n || sta->rate_ctrl->ops != &n80211_minstrel_ht)
		return -ENOENT;
	minstrel_set_txrate(ms, ms->max_tp, out, 1);
	return ms->n;
}
