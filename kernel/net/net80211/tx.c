/* LikeOS net80211 -- the transmit path.
 *
 *   net device xmit (Ethernet frame from the network core, interrupts on
 *   or the NET_TX softirq; one CPU at a time per device)
 *     -> fast xmit: an authorized station with a cached 802.11 header
 *        (ieee80211_fast_tx, RCU): the Ethernet header is replaced by the
 *        cached one in place
 *     -> slow path: 802.3 -> 802.11 encapsulation, port control (only
 *        EAPOL before the supplicant authorizes), QoS/TID from the DSCP
 *     -> enqueue on the intermediate TX queue of station+TID (or the
 *        interface's queue)
 *     -> the driver's wake_tx_queue; it pulls with ieee80211_tx_dequeue(),
 *        which numbers the frame (under the TXQ's lock: the sequence
 *        numbers of a TID follow the order frames reach the driver, so
 *        an A-MPDU session's starting number is exact, agg_tx.c), marks
 *        it for A-MPDU when the TID has a session, selects the key and
 *        encrypts (software path, or only the IV/MIC room the hardware
 *        wants) and runs rate control, so the PN order is the queue
 *        order.
 *   Management frames of the MLME go straight to the driver's tx() (or a
 *   management TXQ when the driver asks for one).
 * The only locks a data frame takes are its TXQ's lock and, when queues
 * are scheduled, the per-AC scheduler lock; no allocation beyond the skb
 * itself (a header copy only when the skb is shared or short of
 * headroom).  Back pressure: the net device queue stops while the
 * interface has more than N80211_TX_BACKLOG_HIGH frames queued.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Helpers
 * ======================================================================== */

static struct ieee80211_channel *n80211_tx_chan(struct ieee80211_sub_if_data *s)
{
	struct ieee80211_chanctx_conf *conf;

	conf = rcu_dereference(s->vif.bss_conf.chanctx_conf);
	if (conf)
		return conf->def.chan;
	return s->local->hw.conf.chandef.chan;
}

static void n80211_backlog_inc(struct ieee80211_sub_if_data *sdata)
{
	int n = atomic_inc_return(&sdata->num_tx_queued);

	if (n >= N80211_TX_BACKLOG_HIGH && sdata->dev &&
	    !READ_ONCE(sdata->netif_stopped_backlog)) {
		WRITE_ONCE(sdata->netif_stopped_backlog, true);
		netif_stop_queue(sdata->dev);
	}
}

void ieee80211_txq_backlog_dec(struct ieee80211_sub_if_data *sdata,
			       unsigned int n)
{
	int left = atomic_sub_return((int)n, &sdata->num_tx_queued);

	if (left < 0) {
		atomic_set(&sdata->num_tx_queued, 0);
		left = 0;
	}
	if (left <= N80211_TX_BACKLOG_LOW && sdata->dev &&
	    READ_ONCE(sdata->netif_stopped_backlog)) {
		WRITE_ONCE(sdata->netif_stopped_backlog, false);
		netif_wake_queue(sdata->dev);
	}
}

/* The TID of a data frame: DSCP / VLAN priority, downgraded to an AC the
 * AP does not require admission control for. */
u16 ieee80211_select_queue(struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta, sk_buff_t *skb)
{
	struct mac80211_qos_map *qos_map;
	bool qos = sta && sta->sta.wme;

	if (!qos || sdata->local->hw.queues < IEEE80211_NUM_ACS) {
		skb->priority = 0;
		return IEEE80211_AC_BE;
	}
	if (skb->protocol == sdata->control_port_protocol) {
		skb->priority = 7;
		return ieee80211_downgrade_queue(sdata, sta, skb);
	}
	qos_map = rcu_dereference(sdata->qos_map);
	skb->priority = cfg80211_classify8021d(skb, qos_map ?
						   &qos_map->qos_map : NULL);
	return ieee80211_downgrade_queue(sdata, sta, skb);
}

u16 ieee80211_downgrade_queue(struct ieee80211_sub_if_data *sdata,
			      struct sta_info *sta, sk_buff_t *skb)
{
	u8 tid = skb->priority & IEEE80211_QOS_CTL_TAG1D_MASK;
	int ac = ieee802_1d_to_ac[tid];

	(void)sta;
	/* in case we are a client verify acm is not set for this ac */
	while (sdata->wmm_acm & BIT(tid)) {
		switch (ac) {
		case IEEE80211_AC_VO:
			tid = 5;
			break;
		case IEEE80211_AC_VI:
			tid = 3;
			break;
		case IEEE80211_AC_BE:
			tid = 1;
			break;
		default:
			goto out;
		}
		ac = ieee802_1d_to_ac[tid];
	}
out:
	skb->priority = tid;
	return (u16)ac;
}

u16 ieee80211_select_queue_80211(struct ieee80211_sub_if_data *sdata,
				 sk_buff_t *skb, struct ieee80211_hdr *hdr)
{
	u8 *p;

	(void)sdata;
	if (!ieee80211_is_data_qos(hdr->frame_control)) {
		skb->priority = 7;
		return ieee802_1d_to_ac[skb->priority];
	}
	p = ieee80211_get_qos_ctl(hdr);
	skb->priority = *p & IEEE80211_QOS_CTL_TID_MASK;
	return (u16)ieee80211_ac_from_tid((int)skb->priority);
}

void ieee80211_set_qos_hdr(struct ieee80211_sub_if_data *sdata, sk_buff_t *skb)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	u8 *p;
	u8 ack_policy, tid;

	if (!ieee80211_is_data_qos(hdr->frame_control))
		return;
	p = ieee80211_get_qos_ctl(hdr);
	tid = skb->priority & IEEE80211_QOS_CTL_TAG1D_MASK;
	/* preserve EOSP bit */
	ack_policy = *p & IEEE80211_QOS_CTL_EOSP;
	if (is_multicast_ether_addr(hdr->addr1) ||
	    sdata->noack_map & BIT(tid)) {
		ack_policy |= IEEE80211_QOS_CTL_ACK_POLICY_NOACK;
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_NO_ACK;
	}
	/* qos header is 2 bytes */
	*p++ = ack_policy | tid;
	*p = 0;
}

/* ===========================================================================
 * Fast xmit
 * ======================================================================== */

void ieee80211_clear_fast_xmit(struct sta_info *sta)
{
	struct ieee80211_fast_tx *fast_tx;

	spin_lock_bh(&sta->lock);
	fast_tx = rcu_dereference_protected(sta->fast_tx,
					    lockdep_is_held(&sta->lock));
	RCU_INIT_POINTER(sta->fast_tx, NULL);
	spin_unlock_bh(&sta->lock);
	if (fast_tx)
		kfree_rcu(fast_tx, rcu_head);
}

static void __ieee80211_check_fast_xmit(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_fast_tx build = {}, *fast_tx = NULL, *old;
	struct ieee80211_hdr *hdr = (void *)build.hdr;
	struct ieee80211_chanctx_conf *chanctx_conf;
	__le16 fc;

	/* Locking here protects both the pointer itself, and against
	 * concurrent invocations winning data access races to, e.g., the
	 * key pointer that is used. Without it, the invocation via
	 * setting the key and the invocation via a station change could
	 * race. */
	spin_lock_bh(&sta->lock);
	if (!test_sta_flag(sta, WLAN_STA_AUTHORIZED))
		goto out;
	if (sta->removed)
		goto out;
	if ((sdata->vif.type != NL80211_IFTYPE_STATION &&
	     sdata->vif.type != NL80211_IFTYPE_AP &&
	     sdata->vif.type != NL80211_IFTYPE_AP_VLAN) || sta->sta.tdls)
		goto out;
	if (!ieee80211_sdata_running(sdata) || !sdata->dev)
		goto out;
	/* software fragmentation needs the slow path's MSDU handling */
	if (local->hw.wiphy->frag_threshold != (u32)-1 &&
	    !ieee80211_hw_check(&local->hw, SUPPORTS_TX_FRAG))
		goto out;

	rcu_read_lock();
	chanctx_conf = rcu_dereference(sdata->vif.bss_conf.chanctx_conf);
	if (!chanctx_conf) {
		rcu_read_unlock();
		goto out;
	}
	build.band = (u8)chanctx_conf->def.chan->band;
	rcu_read_unlock();

	fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA);
	build.hdr_len = 24;
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN && sdata->wdev.use_4addr) {
		/* WDS: RA TA DA SA */
		fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS | IEEE80211_FCTL_TODS);
		memcpy(hdr->addr1, sta->sta.addr, ETH_ALEN);
		memcpy(hdr->addr2, sdata->vif.addr, ETH_ALEN);
		build.da_offs = offsetof(struct ieee80211_hdr, addr3);
		build.sa_offs = offsetof(struct ieee80211_hdr, addr4);
		build.hdr_len = 30;
	} else if (sdata->vif.type == NL80211_IFTYPE_AP ||
		   sdata->vif.type == NL80211_IFTYPE_AP_VLAN) {
		/* From-DS: DA BSSID SA */
		fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS);
		memcpy(hdr->addr2, sdata->vif.addr, ETH_ALEN);
		build.da_offs = offsetof(struct ieee80211_hdr, addr1);
		build.sa_offs = offsetof(struct ieee80211_hdr, addr3);
	} else if (sdata->u.mgd.use_4addr) {
		/* a 4-address client: RA TA DA SA */
		fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS | IEEE80211_FCTL_TODS);
		memcpy(hdr->addr1, sdata->deflink.mgd.bssid, ETH_ALEN);
		memcpy(hdr->addr2, sdata->vif.addr, ETH_ALEN);
		build.da_offs = offsetof(struct ieee80211_hdr, addr3);
		build.sa_offs = offsetof(struct ieee80211_hdr, addr4);
		build.hdr_len = 30;
	} else {
		/* To-DS: BSSID SA DA */
		fc |= cpu_to_le16(IEEE80211_FCTL_TODS);
		memcpy(hdr->addr1, sdata->deflink.mgd.bssid, ETH_ALEN);
		memcpy(hdr->addr2, sdata->vif.addr, ETH_ALEN);
		build.da_offs = offsetof(struct ieee80211_hdr, addr3);
		build.sa_offs = offsetof(struct ieee80211_hdr, addr2);
	}
	if (sta->sta.wme) {
		build.hdr_len += 2;
		fc |= cpu_to_le16(IEEE80211_STYPE_QOS_DATA);
	}

	/* We store the key here so there's no point in using rcu_dereference()
	 * but that's fine because the code that changes the pointers will
	 * call this function after doing so. For a single CPU that would be
	 * enough, for multiple see the comment above. */
	build.key = rcu_access_pointer(sta->ptk[sta->ptk_idx < NUM_DEFAULT_KEYS ?
						       sta->ptk_idx : 0]);
	if (!build.key)
		build.key = rcu_access_pointer(sdata->default_unicast_key);
	if (build.key) {
		bool gen_iv, iv_spc;

		gen_iv = build.key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_IV;
		iv_spc = build.key->conf.flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE;
		/* don't handle software crypto that needs per-frame extra
		 * work beyond CCMP/GCMP, or keys that were taken away */
		if (build.key->flags & KEY_FLAG_TAINTED)
			goto out;
		switch (build.key->conf.cipher) {
		case WLAN_CIPHER_SUITE_CCMP:
		case WLAN_CIPHER_SUITE_CCMP_256:
		case WLAN_CIPHER_SUITE_GCMP:
		case WLAN_CIPHER_SUITE_GCMP_256:
			break;
		default:
			/* TKIP (Michael MIC) and WEP take the slow path */
			goto out;
		}
		(void)gen_iv;
		(void)iv_spc;
		fc |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);
	}
	hdr->frame_control = fc;
	memcpy(build.hdr + build.hdr_len, rfc1042_header, sizeof(rfc1042_header));
	/* the ethertype is copied from the frame */

	fast_tx = kmemdup(&build, sizeof(build), GFP_ATOMIC);
	/* if the kmemdup fails, continue w/o fast_tx */
 out:
	/* we might have raced against another call to this function */
	old = rcu_dereference_protected(sta->fast_tx,
					lockdep_is_held(&sta->lock));
	rcu_assign_pointer(sta->fast_tx, fast_tx);
	if (old)
		kfree_rcu(old, rcu_head);
	spin_unlock_bh(&sta->lock);
}

void ieee80211_check_fast_xmit(struct sta_info *sta)
{
	__ieee80211_check_fast_xmit(sta);
}

void ieee80211_check_fast_xmit_all(struct ieee80211_local *local)
{
	struct sta_info *sta;

	rcu_read_lock();
	list_for_each_entry_rcu(sta, &local->sta_list, list)
		ieee80211_check_fast_xmit(sta);
	rcu_read_unlock();
}

void ieee80211_check_fast_xmit_iface(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	rcu_read_lock();
	list_for_each_entry_rcu(sta, &local->sta_list, list) {
		if (sdata != sta->sdata &&
		    (!sta->sdata->bss || sta->sdata->bss != sdata->bss))
			continue;
		ieee80211_check_fast_xmit(sta);
	}
	rcu_read_unlock();
}

/* ===========================================================================
 * TX queues
 * ======================================================================== */

static struct txq_info *ieee80211_get_txq(struct ieee80211_sub_if_data *sdata,
					  struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_txq *txq = NULL;

	if ((info->flags & IEEE80211_TX_CTL_SEND_AFTER_DTIM) ||
	    (info->control.flags & IEEE80211_TX_CTRL_PS_RESPONSE))
		return NULL;
	/* a frame that must not wait for a dozing station goes direct */
	if (unlikely(sta && (info->flags & IEEE80211_TX_CTL_NO_PS_BUFFER) &&
		     ieee80211_ps_txq_blocked(sta)))
		return NULL;
	if (!(info->flags & IEEE80211_TX_CTL_HW_80211_ENCAP) &&
	    unlikely(!ieee80211_is_data_present(hdr->frame_control))) {
		if ((!ieee80211_is_mgmt(hdr->frame_control) ||
		     ieee80211_is_bufferable_mmpdu(skb) ||
		     sdata->vif.type == NL80211_IFTYPE_STATION) &&
		    sta && sta->uploaded) {
			/* This will be NULL if the driver didn't set the
			 * opt-in hardware flag. */
			txq = sta->sta.txq[IEEE80211_NUM_TIDS];
		}
	} else if (sta) {
		u8 tid = skb->priority & IEEE80211_QOS_CTL_TID_MASK;

		if (!sta->uploaded)
			return NULL;
		txq = sta->sta.txq[tid];
	} else {
		/* an AP VLAN has no queue of its own: its AP's */
		txq = n80211_vlan_ap(sdata)->vif.txq;
	}
	if (!txq)
		return NULL;
	return to_txq_info(txq);
}

/* Sequence number (QoS data: per station and TID): at dequeue under the
 * TXQ's lock, or right before the driver for frames without a TXQ. */
static void ieee80211_tx_assign_seq(struct ieee80211_sub_if_data *sdata,
				    struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	u8 *qc;
	int tid;

	if (unlikely(info->control.flags & IEEE80211_TX_CTRL_NO_SEQNO))
		return;
	if (unlikely(ieee80211_is_ctl(hdr->frame_control)))
		return;
	if (ieee80211_hdrlen(hdr->frame_control) < 24)
		return;
	if (ieee80211_is_qos_nullfunc(hdr->frame_control))
		return;
	if (info->flags & IEEE80211_TX_CTL_INJECTED &&
	    !(info->flags & IEEE80211_TX_CTL_ASSIGN_SEQ))
		return;
	/* Packet injection may want to control the sequence number. */
	if (!ieee80211_is_data_qos(hdr->frame_control) || !sta ||
	    is_multicast_ether_addr(hdr->addr1)) {
		/* driver should assign sequence number? */
		info->flags |= IEEE80211_TX_CTL_ASSIGN_SEQ;
		/* for pure STA mode without beacons, we can do it */
		hdr->seq_ctrl = cpu_to_le16((u16)(atomic_add_return(0x10,
						&sdata->sequence_number) - 0x10) &
					    IEEE80211_SCTL_SEQ);
		return;
	}
	qc = ieee80211_get_qos_ctl(hdr);
	tid = *qc & IEEE80211_QOS_CTL_TID_MASK;
	hdr->seq_ctrl = cpu_to_le16(sta->tid_seq[tid]);
	sta->tid_seq[tid] = (u16)((sta->tid_seq[tid] + 0x10) & IEEE80211_SCTL_SEQ);
}

static void ieee80211_txq_enqueue(struct ieee80211_local *local,
				  struct txq_info *txqi, sk_buff_t *skb)
{
	struct ieee80211_sub_if_data *sdata = txqi->sdata;

	spin_lock_bh(&txqi->lock);
	if (unlikely(skb_queue_len(&txqi->queue) >= N80211_TXQ_LIMIT_FRAMES)) {
		txqi->drops++;
		spin_unlock_bh(&txqi->lock);
		N80211_STAT_INC(tx_dropped);
		sdata->tx_dropped++;
		ieee80211_free_txskb(&local->hw, skb);
		return;
	}
	IEEE80211_SKB_CB(skb)->control.enqueue_time =
		(codel_time_t)(ktime_get_ns() >> CODEL_SHIFT);
	__skb_queue_tail(&txqi->queue, skb);
	txqi->backlog_packets++;
	txqi->backlog_bytes += skb->len;
	spin_unlock_bh(&txqi->lock);
	n80211_backlog_inc(sdata);
	/* a dozing station of our AP: its TIM bit (ps.c) */
	if (unlikely(txqi->txq.sta &&
		     ieee80211_ps_txq_blocked(container_of_sta(txqi->txq.sta)))) {
		sta_info_recalc_tim(container_of_sta(txqi->txq.sta));
		return;
	}
	schedule_and_wake_txq(local, txqi);
}

/* ===========================================================================
 * Key selection and the late (dequeue) handlers
 * ======================================================================== */

static struct ieee80211_key *
ieee80211_tx_select_key(struct ieee80211_sub_if_data *sdata,
			struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct ieee80211_link_data *link = &sdata->deflink;
	struct ieee80211_key *key = NULL;

	if (unlikely(info->flags & IEEE80211_TX_INTFL_DONT_ENCRYPT))
		return NULL;
	if (sta && !is_multicast_ether_addr(hdr->addr1) &&
	    sta->ptk_idx < NUM_DEFAULT_KEYS &&
	    (key = rcu_dereference(sta->ptk[sta->ptk_idx])))
		;
	else if (ieee80211_is_group_privacy_action(skb) &&
		 (key = rcu_dereference(link->default_multicast_key)))
		;
	else if (ieee80211_is_mgmt(hdr->frame_control) &&
		 is_multicast_ether_addr(hdr->addr1) &&
		 ieee80211_is_robust_mgmt_frame(skb) &&
		 (key = rcu_dereference(link->default_mgmt_key)))
		;
	else if (is_multicast_ether_addr(hdr->addr1) &&
		 (key = rcu_dereference(link->default_multicast_key)))
		;
	else if (!is_multicast_ether_addr(hdr->addr1) &&
		 (key = rcu_dereference(sdata->default_unicast_key)))
		;
	else
		key = NULL;
	if (!key)
		return NULL;
	if (unlikely(key->flags & KEY_FLAG_TAINTED))
		return ERR_PTR(-EINVAL);

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
	case WLAN_CIPHER_SUITE_TKIP:
		if (!ieee80211_is_data_present(hdr->frame_control))
			return NULL;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (!ieee80211_is_data_present(hdr->frame_control) &&
		    !ieee80211_use_mfp(hdr->frame_control, sta, skb) &&
		    !ieee80211_is_group_privacy_action(skb))
			return NULL;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		if (!ieee80211_is_mgmt(hdr->frame_control))
			return NULL;
		break;
	default:
		break;
	}
	return key;
}

bool ieee80211_use_mfp(__le16 fc, struct sta_info *sta, sk_buff_t *skb)
{
	if (!ieee80211_is_mgmt(fc))
		return false;
	if (sta == NULL || !test_sta_flag(sta, WLAN_STA_MFP))
		return false;
	if (!ieee80211_is_robust_mgmt_frame(skb))
		return false;
	return true;
}

static int n80211_tx_make_writable(sk_buff_t *skb, unsigned int tail);

/* Encrypt (or prepare for the hardware) and pick the rates: the handlers
 * that need the frame's final position in the queue. 0, or -errno (the
 * frame is to be dropped). */
static int ieee80211_tx_late(struct ieee80211_local *local,
			     struct ieee80211_sub_if_data *sdata,
			     struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_key *key;
	int ret;

	if (info->flags & IEEE80211_TX_CTL_HW_80211_ENCAP)
		return 0;
	key = ieee80211_tx_select_key(sdata, sta, skb);
	if (IS_ERR(key))
		return PTR_ERR(key);
	info->control.hw_key = NULL;
	if (key) {
		/* software crypto: a key the hardware does not have, or a
		 * management frame of a key whose driver wants those done in
		 * software (IEEE80211_KEY_FLAG_SW_MGMT_TX) */
		bool sw = !(key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE) ||
			  (ieee80211_is_mgmt(hdr->frame_control) &&
			   (key->conf.flags & IEEE80211_KEY_FLAG_SW_MGMT_TX));

		if (!sw)
			info->control.hw_key = &key->conf;
		else if (key->flags & KEY_FLAG_CIPHER_SCHEME_HW)
			return -EINVAL; /* no software path */
		/* what writes the payload or behind it (in-place software
		 * encryption, a Michael MIC or its room) gets a private
		 * linear frame: never the payload a clone shares */
		if (sw || (key->conf.cipher == WLAN_CIPHER_SUITE_TKIP &&
			   (key->conf.flags & (IEEE80211_KEY_FLAG_GENERATE_MMIC |
					       IEEE80211_KEY_FLAG_PUT_MIC_SPACE)))) {
			if (n80211_tx_make_writable(skb,
						    IEEE80211_ENCRYPT_TAILROOM))
				return -ENOMEM;
			hdr = (void *)skb->data;
		}
		if (!n80211_key_is_bip(key))
			hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);
		if (key->conf.cipher == WLAN_CIPHER_SUITE_TKIP) {
			ret = ieee80211_tx_michael_mic_add(key, skb, info);
			if (ret)
				return ret;
		}
		ret = ieee80211_crypto_encrypt_skb(local, key, skb);
		if (ret)
			return ret;
	}
	/* rate control for drivers that leave it to the host */
	if (!ieee80211_hw_check(&local->hw, HAS_RATE_CONTROL)) {
		struct ieee80211_tx_rate_control txrc;
		struct ieee80211_channel *chan = n80211_tx_chan(sdata);

		if (!chan)
			return -ENOLINK;
		memset(&txrc, 0, sizeof(txrc));
		txrc.hw = &local->hw;
		txrc.sband = local->hw.wiphy->bands[chan->band];
		txrc.bss_conf = &sdata->vif.bss_conf;
		txrc.skb = skb;
		txrc.reported_rate.idx = -1;
		txrc.rate_idx_mask = sdata->rc_rateidx_mask[chan->band];
		txrc.rate_idx_mcs_mask = sdata->rc_rateidx_mcs_mask[chan->band];
		txrc.bss = sdata->vif.type == NL80211_IFTYPE_STATION;
		txrc.short_preamble = sdata->vif.bss_conf.use_short_preamble;
		if (txrc.sband)
			rate_control_get_rate(sdata, sta, &txrc);
	}
	return 0;
}

/* ===========================================================================
 * The driver's side of the TXQs
 * ======================================================================== */

static sk_buff_t *__ieee80211_tx_dequeue(struct ieee80211_hw *hw,
					 struct ieee80211_txq *txq,
					 bool ps_release)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct txq_info *txqi = to_txq_info(txq);
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(txq->vif);
	struct ieee80211_sub_if_data *tx_sdata;
	struct sta_info *sta = txq->sta ? container_of_sta(txq->sta) : NULL;
	struct ieee80211_tx_info *info;
	bool from_queue;
	sk_buff_t *skb;

	/* a dozing station's frames wait for its wake-up, PS-Poll or
	 * service period (ps.c releases them with ps_release) */
	if (unlikely(sta && !ps_release && ieee80211_ps_txq_blocked(sta)))
		return NULL;
begin:
	spin_lock_bh(&txqi->lock);
	if (unlikely(test_bit(IEEE80211_TXQ_STOP, &txqi->flags) &&
		     skb_queue_empty(&txqi->frags))) {
		spin_unlock_bh(&txqi->lock);
		return NULL;
	}
	from_queue = false;
	skb = __skb_dequeue(&txqi->frags);
	if (!skb) {
		skb = __skb_dequeue(&txqi->queue);
		if (skb) {
			from_queue = true;
			txqi->backlog_packets--;
			txqi->backlog_bytes -= skb->len;
			ieee80211_tx_assign_seq(sdata, sta, skb);
			ieee80211_agg_tx_mark(txqi, skb);
			/* above the fragmentation threshold: the first
			 * fragment goes now, the others wait in txqi->frags */
			if (unlikely(ieee80211_tx_fragment(sdata, txqi, skb))) {
				spin_unlock_bh(&txqi->lock);
				ieee80211_txq_backlog_dec(sdata, 1);
				ieee80211_free_txskb(&local->hw, skb);
				goto begin;
			}
		}
	}
	spin_unlock_bh(&txqi->lock);
	if (!skb)
		return NULL;
	/* the backlog counts MSDUs (fragments are not counted) */
	if (from_queue)
		ieee80211_txq_backlog_dec(sdata, 1);

	/* deficit round robin by bytes (the airtime of the frame) */
	txqi->deficit -= (s32)skb->len;
	if (sta)
		sta->airtime[txq->ac].deficit -= (s32)skb->len;

	info = IEEE80211_SKB_CB(skb);
	rcu_read_lock();
	/* a frame of one of the AP's VLANs (no station: a group frame):
	 * the VLAN's keys and rates (until the driver sees the AP's vif) */
	tx_sdata = sdata;
	if (!sta && info->control.vif && info->control.vif != &sdata->vif) {
		struct ieee80211_sub_if_data *v =
			vif_to_sdata(info->control.vif);

		if (v->vif.type == NL80211_IFTYPE_AP_VLAN &&
		    v->bss == &sdata->u.ap)
			tx_sdata = v;
	}
	if (unlikely(!ieee80211_sdata_running(sdata) ||
		     !ieee80211_sdata_running(tx_sdata) ||
		     (sta && sta->removed))) {
		rcu_read_unlock();
		ieee80211_free_txskb(&local->hw, skb);
		goto begin;
	}
	if (ieee80211_tx_late(local, tx_sdata, sta, skb)) {
		rcu_read_unlock();
		N80211_STAT_INC(tx_dropped);
		sdata->tx_dropped++;
		ieee80211_free_txskb(&local->hw, skb);
		goto begin;
	}
	rcu_read_unlock();
	info->control.vif = &sdata->vif;
	/* airtime queue limit: the frame's airtime is in flight now */
	if (local->airtime_flags & AIRTIME_USE_AQL) {
		u16 est = ieee80211_aql_estimate(local, sdata, sta, skb);

		if (est) {
			est = ieee80211_info_set_tx_time_est(info, est);
			ieee80211_sta_update_pending_airtime(local, sta, txq->ac,
							     est, false);
		}
	}
	N80211_STAT_INC(tx_frames);
	return skb;
}

struct sk_buff *ieee80211_tx_dequeue(struct ieee80211_hw *hw,
				     struct ieee80211_txq *txq)
{
	return __ieee80211_tx_dequeue(hw, txq, false);
}
EXPORT_SYMBOL(ieee80211_tx_dequeue);

/* the frames of a dozing station released by ps.c */
sk_buff_t *ieee80211_tx_dequeue_ps(struct ieee80211_hw *hw,
				   struct ieee80211_txq *txq)
{
	return __ieee80211_tx_dequeue(hw, txq, true);
}

void __ieee80211_schedule_txq(struct ieee80211_hw *hw,
			      struct ieee80211_txq *txq, bool force)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct txq_info *txqi = to_txq_info(txq);
	bool has_queue;

	/* a dozing station's TXQs are not scheduled (ps.c releases them) */
	if (txq->sta && ieee80211_ps_txq_blocked(container_of_sta(txq->sta)))
		return;
	spin_lock_bh(&local->active_txq_lock[txq->ac]);
	has_queue = force || !skb_queue_empty(&txqi->queue) ||
		    !skb_queue_empty(&txqi->frags);
	if (list_empty(&txqi->schedule_order) && has_queue) {
		/* a queue that waited gets its quantum back */
		if (txqi->deficit < 0)
			txqi->deficit = 0;
		list_add_tail(&txqi->schedule_order,
			      &local->active_txqs[txq->ac]);
	}
	spin_unlock_bh(&local->active_txq_lock[txq->ac]);
}
EXPORT_SYMBOL(__ieee80211_schedule_txq);

void ieee80211_txq_schedule_start(struct ieee80211_hw *hw, u8 ac)
{
	struct ieee80211_local *local = hw_to_local(hw);

	if (WARN_ON_ONCE(ac >= IEEE80211_NUM_ACS))
		return;
	spin_lock_bh(&local->active_txq_lock[ac]);
	local->schedule_round[ac]++;
	spin_unlock_bh(&local->active_txq_lock[ac]);
}
EXPORT_SYMBOL(ieee80211_txq_schedule_start);

struct ieee80211_txq *ieee80211_next_txq(struct ieee80211_hw *hw, u8 ac)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_txq *ret = NULL;
	struct txq_info *txqi, *tmp;
	int guard = 0;

	if (WARN_ON_ONCE(ac >= IEEE80211_NUM_ACS))
		return NULL;
	spin_lock_bh(&local->active_txq_lock[ac]);
again:
	list_for_each_entry_safe(txqi, tmp, &local->active_txqs[ac],
				 schedule_order) {
		if (txqi->schedule_round == local->schedule_round[ac])
			continue; /* already served this round */
		/* too much of the station's airtime is in flight (AQL):
		 * it stays scheduled for a later round */
		if ((local->airtime_flags & AIRTIME_USE_AQL) &&
		    !ieee80211_txq_airtime_check(hw, &txqi->txq))
			continue;
		if (txqi->deficit < 0) {
			/* give it its quantum; it goes to the back */
			txqi->deficit += N80211_AIRTIME_QUANTUM *
					 (s32)local->hw.weight_multiplier;
			list_move_tail(&txqi->schedule_order,
				       &local->active_txqs[ac]);
			if (++guard < 64)
				goto again;
			continue;
		}
		txqi->schedule_round = local->schedule_round[ac];
		list_del_init(&txqi->schedule_order);
		ret = &txqi->txq;
		break;
	}
	spin_unlock_bh(&local->active_txq_lock[ac]);
	return ret;
}
EXPORT_SYMBOL(ieee80211_next_txq);

/* Airtime queue limit (AQL, for drivers that announce
 * NL80211_EXT_FEATURE_AQL): a station may have its low limit of estimated
 * airtime in flight, the high limit while the radio as a whole is below
 * its threshold.  Group frames (no station) are not limited. */
bool ieee80211_txq_airtime_check(struct ieee80211_hw *hw,
				 struct ieee80211_txq *txq)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct sta_info *sta;
	s32 pending;

	if (!(local->airtime_flags & AIRTIME_USE_AQL) || !txq->sta)
		return true;
	sta = container_of_sta(txq->sta);
	pending = atomic_read(&sta->airtime_pending[txq->ac]);
	if (pending < (s32)local->aql_txq_limit_low[txq->ac])
		return true;
	if (atomic_read(&local->aql_total_pending_airtime) <
		    (s32)local->aql_threshold &&
	    pending < (s32)local->aql_txq_limit_high[txq->ac])
		return true;
	return false;
}
EXPORT_SYMBOL(ieee80211_txq_airtime_check);

bool ieee80211_txq_may_transmit(struct ieee80211_hw *hw,
				struct ieee80211_txq *txq)
{
	struct txq_info *txqi = to_txq_info(txq);

	(void)hw;
	return txqi->deficit >= 0;
}
EXPORT_SYMBOL(ieee80211_txq_may_transmit);

u32 ieee80211_txq_aql_pending(struct ieee80211_hw *hw,
			      struct ieee80211_txq *txq)
{
	(void)hw;
	if (!txq->sta)
		return 0;
	return (u32)atomic_read(&container_of_sta(txq->sta)->airtime_pending[txq->ac]);
}
EXPORT_SYMBOL(ieee80211_txq_aql_pending);

void ieee80211_txq_get_depth(struct ieee80211_txq *txq,
			     unsigned long *frame_cnt,
			     unsigned long *byte_cnt)
{
	struct txq_info *txqi = to_txq_info(txq);
	u32 frag_cnt = 0, frag_bytes = 0;
	sk_buff_t *skb;

	spin_lock_bh(&txqi->lock);
	skb_queue_walk(&txqi->frags, skb) {
		frag_cnt++;
		frag_bytes += skb->len;
	}
	if (frame_cnt)
		*frame_cnt = txqi->backlog_packets + frag_cnt;
	if (byte_cnt)
		*byte_cnt = txqi->backlog_bytes + frag_bytes;
	spin_unlock_bh(&txqi->lock);
}
EXPORT_SYMBOL(ieee80211_txq_get_depth);

static bool ieee80211_hw_queue_stopped(struct ieee80211_local *local, int q)
{
	if (q < 0 || q >= local->hw.queues)
		return false;
	return READ_ONCE(local->queue_stop_reasons[q]) != 0;
}

/* For drivers that only implement tx(): push the TXQ's frames to it. */
void ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw,
				    struct ieee80211_txq *txq)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_txq *queue;
	u8 ac = txq->ac;

	ieee80211_txq_schedule_start(hw, ac);
	while ((queue = ieee80211_next_txq(hw, ac))) {
		struct ieee80211_sub_if_data *sdata = vif_to_sdata(queue->vif);
		struct ieee80211_tx_control control = {
			.sta = queue->sta,
		};
		int q = sdata->vif.hw_queue[queue->ac];
		sk_buff_t *skb;

		while (!ieee80211_hw_queue_stopped(local, q) &&
		       (skb = ieee80211_tx_dequeue(hw, queue)))
			drv_tx(local, &control, skb);
		ieee80211_return_txq(hw, queue, false);
	}
	ieee80211_txq_schedule_end(hw, ac);
}
EXPORT_SYMBOL(ieee80211_handle_wake_tx_queue);

/* Queues were woken: schedule every TXQ with frames again. */
void ieee80211_wake_txqs(struct tasklet_struct *t)
{
	struct ieee80211_local *local = from_tasklet(local, t,
						     wake_txqs_tasklet);
	struct ieee80211_sub_if_data *sdata;
	struct sta_info *sta;
	int i;

	rcu_read_lock();
	list_for_each_entry_rcu(sta, &local->sta_list, list) {
		if (!ieee80211_sdata_running(sta->sdata) ||
		    ieee80211_ps_txq_blocked(sta))
			continue;
		for (i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++) {
			struct txq_info *txqi;

			if (!sta->sta.txq[i])
				continue;
			txqi = to_txq_info(sta->sta.txq[i]);
			if (skb_queue_empty(&txqi->queue) &&
			    skb_queue_empty(&txqi->frags) &&
			    !test_and_clear_bit(IEEE80211_TXQ_DIRTY, &txqi->flags))
				continue;
			if (ieee80211_hw_queue_stopped(local,
						       sta->sdata->vif.hw_queue[txqi->txq.ac]))
				continue;
			schedule_and_wake_txq(local, txqi);
		}
	}
	list_for_each_entry_rcu(sdata, &local->interfaces, list) {
		struct txq_info *txqi;

		if (!ieee80211_sdata_running(sdata) || !sdata->vif.txq)
			continue;
		txqi = to_txq_info(sdata->vif.txq);
		if (skb_queue_empty(&txqi->queue) &&
		    !test_and_clear_bit(IEEE80211_TXQ_DIRTY, &txqi->flags))
			continue;
		schedule_and_wake_txq(local, txqi);
	}
	rcu_read_unlock();
}

void ieee80211_txq_flush_sta(struct ieee80211_local *local,
			     struct sta_info *sta)
{
	for (int i = 0; i < (int)ARRAY_SIZE(sta->sta.txq); i++)
		if (sta->sta.txq[i])
			ieee80211_txq_purge(local, to_txq_info(sta->sta.txq[i]));
}

void ieee80211_txq_flush_vif(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.txq)
		ieee80211_txq_purge(sdata->local, to_txq_info(sdata->vif.txq));
}

void ieee80211_txq_set_params(struct ieee80211_local *local, int radio_idx)
{
	(void)local;
	(void)radio_idx;
}

/* A VLAN goes down: its group frames waiting in the AP's queue go. */
void ieee80211_txq_remove_vlan(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_sub_if_data *ap;
	struct txq_info *txqi;
	struct sk_buff_head freeq;
	sk_buff_t *skb, *tmp;
	unsigned int n = 0;

	if (WARN_ON(sdata->vif.type != NL80211_IFTYPE_AP_VLAN) || !sdata->bss)
		return;
	ap = container_of(sdata->bss, struct ieee80211_sub_if_data, u.ap);
	if (!ap->vif.txq)
		return;
	txqi = to_txq_info(ap->vif.txq);
	__skb_queue_head_init(&freeq);
	spin_lock_bh(&txqi->lock);
	skb_queue_walk_safe(&txqi->queue, skb, tmp) {
		if (IEEE80211_SKB_CB(skb)->control.vif != &sdata->vif)
			continue;
		__skb_unlink(skb, &txqi->queue);
		txqi->backlog_packets--;
		txqi->backlog_bytes -= skb->len;
		__skb_queue_tail(&freeq, skb);
		n++;
	}
	spin_unlock_bh(&txqi->lock);
	if (n)
		ieee80211_txq_backlog_dec(ap, n);
	ieee80211_purge_tx_queue_internal(&local->hw, &freeq);
}

/* ===========================================================================
 * Frames that bypass the TXQs (management, frames held while queues stop)
 * ======================================================================== */

void ieee80211_add_pending_skb(struct ieee80211_local *local, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	int queue = info->hw_queue;
	unsigned long flags;

	if (queue >= local->hw.queues)
		queue = 0;
	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	if (skb_queue_len(&local->pending[queue]) >= 256) {
		spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
		ieee80211_free_txskb(&local->hw, skb);
		return;
	}
	__skb_queue_tail(&local->pending[queue], skb);
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
}

/* An injected frame of a monitor interface the driver does not know
 * (the radio's own monitor of a driver without WANT_MONITOR_VIF, or the
 * monitor interface itself): the driver gets it without a vif. */
static void n80211_tx_driver_vif(struct ieee80211_tx_info *info)
{
	struct ieee80211_sub_if_data *s;

	if (!info->control.vif)
		return;
	s = vif_to_sdata(info->control.vif);
	/* an AP VLAN's frame goes out on its AP's vif */
	if (s->vif.type == NL80211_IFTYPE_AP_VLAN) {
		info->control.vif = &get_bss_sdata(s)->vif;
		return;
	}
	if (s->vif.type == NL80211_IFTYPE_MONITOR &&
	    !(s->flags & IEEE80211_SDATA_IN_DRIVER))
		info->control.vif = NULL;
}

static void ieee80211_tx_direct(struct ieee80211_local *local,
				struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_tx_control control = {
		.sta = sta && sta->uploaded ? &sta->sta : NULL,
	};
	int q = info->hw_queue;

	if (ieee80211_hw_queue_stopped(local, q) ||
	    !skb_queue_empty(&local->pending[q < local->hw.queues ? q : 0])) {
		ieee80211_add_pending_skb(local, skb);
		return;
	}
	N80211_STAT_INC(tx_frames);
	n80211_tx_driver_vif(info);
	drv_tx(local, &control, skb);
}

void ieee80211_tx_pending(struct tasklet_struct *t)
{
	struct ieee80211_local *local = from_tasklet(local, t,
						     tx_pending_tasklet);
	unsigned long flags;
	int i;

	rcu_read_lock();
	spin_lock_irqsave(&local->queue_stop_reason_lock, flags);
	for (i = 0; i < local->hw.queues; i++) {
		/* If queue is stopped by something other than due to
		 * pending frames, or we have no pending frames, proceed to
		 * next queue. */
		if (local->queue_stop_reasons[i] ||
		    skb_queue_empty(&local->pending[i]))
			continue;
		while (!skb_queue_empty(&local->pending[i]) &&
		       !local->queue_stop_reasons[i]) {
			sk_buff_t *skb = __skb_dequeue(&local->pending[i]);
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
			struct ieee80211_tx_control control = { .sta = NULL };
			struct ieee80211_sub_if_data *sdata;

			if (WARN_ON(!info->control.vif)) {
				ieee80211_free_txskb(&local->hw, skb);
				continue;
			}
			sdata = vif_to_sdata(info->control.vif);
			spin_unlock_irqrestore(&local->queue_stop_reason_lock,
					       flags);
			{
				struct ieee80211_hdr *hdr = (void *)skb->data;
				struct sta_info *sta = sta_info_get(sdata,
								    hdr->addr1);

				if (sta && sta->uploaded)
					control.sta = &sta->sta;
			}
			n80211_tx_driver_vif(info);
			drv_tx(local, &control, skb);
			spin_lock_irqsave(&local->queue_stop_reason_lock,
					  flags);
		}
	}
	spin_unlock_irqrestore(&local->queue_stop_reason_lock, flags);
	rcu_read_unlock();
}

void ieee80211_clear_tx_pending(struct ieee80211_local *local)
{
	sk_buff_t *skb;
	int i;

	for (i = 0; i < local->hw.queues; i++) {
		while ((skb = skb_dequeue(&local->pending[i])) != NULL)
			ieee80211_free_txskb(&local->hw, skb);
	}
}

/* ===========================================================================
 * Building and sending frames
 * ======================================================================== */

/* What a frame's transmission may write besides its headers (the
 * ieee80211_skb_resize() argument): nothing (a frame the hardware or
 * nobody encrypts), or the MIC/ICV behind the payload and the payload
 * itself (software encryption) -- of a management frame always, of a
 * data frame while a key of the interface needs it. */
enum n80211_encrypt {
	N80211_ENCRYPT_NO,
	N80211_ENCRYPT_MGMT,
	N80211_ENCRYPT_DATA,
};

/* Make the frame fit what transmitting it writes: `head_need' bytes of
 * headroom (the 802.11 header, IV and the driver's room) that are this
 * skb's alone, and with software encryption possible, a private linear
 * frame with room for the MIC/ICV.  A frame whose payload is shared --
 * TCP's segments, whose clones go out while the original waits for its
 * acknowledgement in the retransmit queue -- keeps sharing it when only
 * its headroom is written: it is copied when its headers are shared
 * (skb_header_cloned), its room is short, the payload or tailroom may be
 * written (software encryption), or the driver may write them (no
 * SUPPORTS_CLONED_SKBS).  0 or -ENOMEM (the frame is unchanged). */
static int ieee80211_skb_resize(struct ieee80211_sub_if_data *sdata,
				sk_buff_t *skb, unsigned int head_need,
				enum n80211_encrypt encrypt)
{
	struct ieee80211_local *local = sdata->local;
	bool enc_tailroom = encrypt == N80211_ENCRYPT_MGMT ||
			    (encrypt == N80211_ENCRYPT_DATA &&
			     sdata->crypto_tx_tailroom_needed_cnt);
	unsigned int tail_need = enc_tailroom ? IEEE80211_ENCRYPT_TAILROOM : 0;
	unsigned int head_add, tail_add;

	/* software encryption works on one buffer */
	if (enc_tailroom && skb_is_nonlinear(skb) && skb_linearize(skb))
		return -ENOMEM;
	if (skb_header_cloned(skb) ||
	    (skb_cloned(skb) &&
	     (!ieee80211_hw_check(&local->hw, SUPPORTS_CLONED_SKBS) ||
	      enc_tailroom)))
		local->tx_expand_skb_head_cloned++;
	else if (skb_headroom(skb) < head_need ||
		 (tail_need && skb_tailroom(skb) < tail_need))
		local->tx_expand_skb_head++;
	else
		return 0;
	head_add = skb_headroom(skb) < head_need ?
			   head_need - skb_headroom(skb) : 0;
	tail_add = tail_need && skb_tailroom(skb) < tail_need ?
			   tail_need - skb_tailroom(skb) : 0;
	return pskb_expand_head(skb, head_add, tail_add, GFP_ATOMIC);
}

/* Before the payload or the room behind it is written (software
 * encryption, a Michael MIC, MIC space): the frame linear, private and
 * with `tail' bytes of tailroom.  ieee80211_skb_resize() saw to that
 * already for frames it knew would be encrypted; this catches the rest
 * (a key that left the hardware meanwhile, a driver's software
 * fallback).  0 or -ENOMEM. */
static int n80211_tx_make_writable(sk_buff_t *skb, unsigned int tail)
{
	if (skb_linearize_cow(skb))
		return -ENOMEM;
	if (skb_tailroom(skb) < tail &&
	    pskb_expand_head(skb, 0, tail - skb_tailroom(skb), GFP_ATOMIC))
		return -ENOMEM;
	return 0;
}

static void ieee80211_tx_info_init(struct ieee80211_sub_if_data *sdata,
				   sk_buff_t *skb, u16 ac, u32 info_flags,
				   u32 ctrl_flags)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_channel *chan = n80211_tx_chan(sdata);

	memset(info, 0, sizeof(*info));
	info->flags = info_flags;
	info->control.flags = ctrl_flags;
	info->control.vif = &sdata->vif;
	info->band = chan ? chan->band : NL80211_BAND_2GHZ;
	info->hw_queue = sdata->vif.hw_queue[ac];
	skb->queue_mapping = ac;
}

/* 802.3 -> 802.11 (the slow path).  Returns the frame or NULL (consumed). */
sk_buff_t *ieee80211_build_hdr_8023(struct ieee80211_sub_if_data *sdata,
				    sk_buff_t *skb, u32 info_flags,
				    struct sta_info *sta, u32 ctrl_flags,
				    u64 *cookie)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_hdr hdr;
	u16 ethertype, hdrlen, ac;
	__le16 fc;
	const u8 *encaps_data;
	int encaps_len, skip_header_bytes;
	bool wme_sta = false, authorized = false;
	bool multicast;
	int ack_id = 0;
	struct ethhdr eth;

	if (unlikely(skb->len < ETH_HLEN))
		goto free;
	memcpy(&eth, skb->data, ETH_HLEN);
	/* convert Ethernet header to proper 802.11 header (based on
	 * operation mode) */
	ethertype = (u16)((skb->data[12] << 8) | skb->data[13]);
	fc = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA);

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (!sta)
			goto free;
		if (sdata->u.mgd.use_4addr &&
		    cpu_to_be16(ethertype) != sdata->control_port_protocol) {
			/* a 4-address client: RA TA DA SA */
			fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS |
					  IEEE80211_FCTL_TODS);
			memcpy(hdr.addr1, sdata->deflink.mgd.bssid, ETH_ALEN);
			memcpy(hdr.addr2, sdata->vif.addr, ETH_ALEN);
			memcpy(hdr.addr3, skb->data, ETH_ALEN);
			memcpy(hdr.addr4, skb->data + ETH_ALEN, ETH_ALEN);
			hdrlen = 30;
			break;
		}
		fc |= cpu_to_le16(IEEE80211_FCTL_TODS);
		/* BSSID SA DA */
		memcpy(hdr.addr1, sdata->deflink.mgd.bssid, ETH_ALEN);
		memcpy(hdr.addr2, skb->data + ETH_ALEN, ETH_ALEN);
		memcpy(hdr.addr3, skb->data, ETH_ALEN);
		hdrlen = 24;
		break;
	case NL80211_IFTYPE_AP_VLAN:
		if (sdata->wdev.use_4addr) {
			/* WDS: RA TA DA SA */
			if (!sta)
				goto free;
			fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS |
					  IEEE80211_FCTL_TODS);
			memcpy(hdr.addr1, sta->sta.addr, ETH_ALEN);
			memcpy(hdr.addr2, sdata->vif.addr, ETH_ALEN);
			memcpy(hdr.addr3, skb->data, ETH_ALEN);
			memcpy(hdr.addr4, skb->data + ETH_ALEN, ETH_ALEN);
			hdrlen = 30;
			break;
		}
		fallthrough;
	case NL80211_IFTYPE_AP:
		fc |= cpu_to_le16(IEEE80211_FCTL_FROMDS);
		/* DA BSSID SA */
		memcpy(hdr.addr1, skb->data, ETH_ALEN);
		memcpy(hdr.addr2, sdata->vif.addr, ETH_ALEN);
		memcpy(hdr.addr3, skb->data + ETH_ALEN, ETH_ALEN);
		hdrlen = 24;
		/* nobody associated (on this AP or VLAN) to send group
		 * frames to */
		if (is_multicast_ether_addr(hdr.addr1) &&
		    !ieee80211_vif_get_num_mcast_if(sdata) &&
		    !(info_flags & IEEE80211_TX_CTL_INJECTED))
			goto free;
		break;
	default:
		goto free; /* mesh, IBSS, OCB: not offered */
	}

	multicast = is_multicast_ether_addr(hdr.addr1);
	if (sta) {
		authorized = test_sta_flag(sta, WLAN_STA_AUTHORIZED);
		wme_sta = sta->sta.wme;
	}
	/* receiver does QoS (which also means we do) use it */
	if (wme_sta) {
		fc |= cpu_to_le16(IEEE80211_STYPE_QOS_DATA);
		hdrlen += 2;
	}

	/* Drop unicast frames to unauthorised stations unless they are
	 * EAPOL frames from the local station. */
	if (unlikely(!ieee80211_vif_is_mesh(&sdata->vif) &&
		     (sdata->vif.type != NL80211_IFTYPE_OCB) &&
		     !multicast && !authorized &&
		     (cpu_to_be16(ethertype) != sdata->control_port_protocol ||
		      !ether_addr_equal(sdata->vif.addr, skb->data + ETH_ALEN)))) {
		local->tx_handlers_drop_unauth_port++;
		goto free;
	}

	if (ethertype == ETH_P_AARP || ethertype == ETH_P_IPX) {
		encaps_data = bridge_tunnel_header;
		encaps_len = sizeof(bridge_tunnel_header);
		skip_header_bytes = ETH_HLEN - 2;
	} else if (ethertype >= ETH_P_802_3_MIN) {
		encaps_data = rfc1042_header;
		encaps_len = sizeof(rfc1042_header);
		skip_header_bytes = ETH_HLEN - 2;
	} else {
		encaps_data = NULL;
		encaps_len = 0;
		skip_header_bytes = ETH_HLEN;
	}

	/* a copy of the 802.3 frame for its TX status report */
	if (cookie)
		ack_id = ieee80211_store_ack_skb(sdata, skb, *cookie,
						 ctrl_flags &
							 IEEE80211_TX_CTRL_PORT_CTRL_PROTO);

	/* the QoS TID before the header goes away (DSCP/VLAN parse) */
	skb->protocol = cpu_to_be16(ethertype);
	ac = ieee80211_select_queue(sdata, sta, skb);

	skb_pull(skb, (u32)skip_header_bytes);
	if (ieee80211_skb_resize(sdata, skb,
				 hdrlen + (unsigned int)encaps_len +
					 local->tx_headroom +
					 IEEE80211_ENCRYPT_HEADROOM,
				 (info_flags & IEEE80211_TX_INTFL_DONT_ENCRYPT) ?
					 N80211_ENCRYPT_NO :
					 N80211_ENCRYPT_DATA)) {
		goto free;
	}
	if (encaps_data)
		memcpy(skb_push(skb, (u32)encaps_len), encaps_data,
		       (size_t)encaps_len);
	if (ieee80211_is_data_qos(fc)) {
		__le16 *qos_control;

		qos_control = (__le16 *)skb_push(skb, 2);
		memcpy(skb_push(skb, hdrlen - 2), &hdr, hdrlen - 2);
		/* Maybe we could actually set some fields here, for now
		 * just initialize to zero and let ieee80211_set_qos_hdr
		 * set the TID. */
		*qos_control = 0;
	} else {
		memcpy(skb_push(skb, hdrlen), &hdr, hdrlen);
	}
	skb_reset_mac_header(skb);
	{
		struct ieee80211_hdr *h = (void *)skb->data;

		h->frame_control = fc;
		h->duration_id = 0;
		h->seq_ctrl = 0;
	}
	ieee80211_tx_info_init(sdata, skb, ac, info_flags, ctrl_flags);
	ieee80211_set_qos_hdr(sdata, skb);
	if (multicast)
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_NO_ACK;
	/* without an ack slot there is no status for it: sent anyway */
	ieee80211_ack_skb_to_info(skb, ack_id);
	return skb;
 free:
	kfree_skb(skb);
	return NULL;
}

/* Queue a complete 802.11 frame of an interface (with or without a
 * station) on its TXQ or straight to the driver. */
void ieee80211_xmit_frame(struct ieee80211_sub_if_data *sdata,
			  struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_local *local = sdata->local;
	struct txq_info *txqi;

	/* group frames of an AP (and of its VLANs) wait for the DTIM
	 * while stations doze */
	if (unlikely(!sta && sdata->bss &&
		     (n80211_is_ap(sdata) ||
		      sdata->vif.type == NL80211_IFTYPE_AP_VLAN) &&
		     skb->len >= 10 &&
		     is_multicast_ether_addr(((struct ieee80211_hdr *)skb->data)->addr1) &&
		     atomic_read(&sdata->bss->ps.num_sta_ps))) {
		bool consumed;

		ieee80211_ps_mc_buffer_or_flag(sdata, skb, &consumed);
		if (consumed)
			return;
	}
	txqi = ieee80211_get_txq(sdata, sta, skb);
	if (txqi) {
		ieee80211_txq_enqueue(local, txqi, skb);
		return;
	}
	/* no TXQ for a dozing station: held (ps.c) */
	if (unlikely(sta && ieee80211_ps_buffer_frame(sdata, sta, skb)))
		return;
	/* no TXQ: the late handlers now, then the driver */
	ieee80211_tx_assign_seq(sdata, sta, skb);
	rcu_read_lock();
	if (ieee80211_tx_late(local, sdata, sta, skb)) {
		rcu_read_unlock();
		N80211_STAT_INC(tx_dropped);
		ieee80211_free_txskb(&local->hw, skb);
		return;
	}
	ieee80211_tx_direct(local, sta, skb);
	rcu_read_unlock();
}

static bool ieee80211_xmit_fast(struct ieee80211_sub_if_data *sdata,
				struct sta_info *sta,
				struct ieee80211_fast_tx *fast_tx,
				sk_buff_t *skb)
{
	struct ieee80211_local *local = sdata->local;
	u16 ethertype = (u16)((skb->data[12] << 8) | skb->data[13]);
	/* header + SNAP replace the two addresses (the ethertype stays) */
	int extra_head = fast_tx->hdr_len + (int)sizeof(rfc1042_header) -
			 (ETH_HLEN - 2);
	struct ieee80211_hdr *hdr = (void *)fast_tx->hdr;
	struct ethhdr eth;
	struct txq_info *txqi;
	u16 ac;
	u8 tid;

	if (ethertype < ETH_P_802_3_MIN)
		return false;
	/* control port protocol needs a lot of special handling */
	if (cpu_to_be16(ethertype) == sdata->control_port_protocol)
		return false;
	/* only RFC 1042 SNAP */
	if (ethertype == ETH_P_AARP || ethertype == ETH_P_IPX)
		return false;
	skb->protocol = cpu_to_be16(ethertype);
	ac = ieee80211_select_queue(sdata, sta, skb);
	tid = skb->priority & IEEE80211_QOS_CTL_TAG1D_MASK;
	if (!sta->uploaded || !sta->sta.txq[tid])
		return false;

	/* after this point (skb is modified) we cannot return false.
	 * Page fragments stay where the driver takes them (NETIF_F_SG);
	 * a frame that a key in software encrypts at dequeue gets the room
	 * and the private payload for that now. */
	if (skb_is_nonlinear(skb) &&
	    ((skb_has_frag_list(skb) &&
	      !(sdata->vif.netdev_features & NETIF_F_FRAGLIST)) ||
	     (skb_shinfo(skb)->nr_frags &&
	      !(sdata->vif.netdev_features & NETIF_F_SG))) &&
	    __skb_linearize(skb)) {
		kfree_skb(skb);
		return true;
	}
	if (ieee80211_skb_resize(sdata, skb,
				 (unsigned int)max_t(int, extra_head, 0) +
					 local->tx_headroom +
					 IEEE80211_ENCRYPT_HEADROOM,
				 fast_tx->key && !(fast_tx->key->flags &
						   KEY_FLAG_UPLOADED_TO_HARDWARE) ?
					 N80211_ENCRYPT_DATA :
					 N80211_ENCRYPT_NO)) {
		kfree_skb(skb);
		return true;
	}
	memcpy(&eth, skb->data, ETH_HLEN - 2);
	hdr = (void *)skb_push(skb, (u32)extra_head);
	memcpy(skb->data, fast_tx->hdr, fast_tx->hdr_len);
	memcpy(skb->data + fast_tx->da_offs, eth.h_dest, ETH_ALEN);
	memcpy(skb->data + fast_tx->sa_offs, eth.h_source, ETH_ALEN);
	/* the SNAP header in front of the ethertype the frame kept */
	memcpy(skb->data + fast_tx->hdr_len, rfc1042_header,
	       sizeof(rfc1042_header));
	(void)hdr;
	sta->deflink.tx_stats.bytes[ac] += skb->len;
	sta->deflink.tx_stats.packets[ac]++;
	if (sdata->dev) {
		sdata->dev->tx_packets++;
		sdata->dev->tx_bytes += skb->len;
	}
	ieee80211_tx_info_init(sdata, skb, ac,
			       IEEE80211_TX_CTL_FIRST_FRAGMENT |
				       IEEE80211_TX_CTL_DONTFRAG,
			       IEEE80211_TX_CTRL_FAST_XMIT);
	if (fast_tx->band != IEEE80211_SKB_CB(skb)->band)
		IEEE80211_SKB_CB(skb)->band = fast_tx->band;
	ieee80211_set_qos_hdr(sdata, skb);
	N80211_STAT_INC(tx_fast);
	ieee80211_aggr_check(sdata, sta, skb);
	txqi = to_txq_info(sta->sta.txq[tid]);
	ieee80211_txq_enqueue(local, txqi, skb);
	return true;
}

/* The sta a frame of the interface goes to (RCU). */
int ieee80211_lookup_ra_sta(struct ieee80211_sub_if_data *sdata,
			    sk_buff_t *skb, struct sta_info **sta_out)
{
	struct sta_info *sta;

	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		sta = sta_info_get(sdata, sdata->deflink.mgd.bssid);
		if (sta) {
			*sta_out = sta;
			return 0;
		}
		return -ENOLINK;
	case NL80211_IFTYPE_AP_VLAN:
		/* a WDS VLAN sends everything to its one station */
		sta = rcu_dereference(sdata->u.vlan.sta);
		if (sta) {
			*sta_out = sta;
			return 0;
		}
		if (sdata->wdev.use_4addr)
			return -ENOLINK;
		fallthrough;
	case NL80211_IFTYPE_AP:
		/* group frames have no station; unknown unicast targets are
		 * dropped by the port check (build_hdr_8023); a station of
		 * the AP or of one of its VLANs is the BSS's */
		if (skb->len < ETH_ALEN || is_multicast_ether_addr(skb->data)) {
			*sta_out = NULL;
			return 0;
		}
		*sta_out = sta_info_get_bss(sdata, skb->data);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

void __ieee80211_subif_start_xmit(sk_buff_t *skb, struct net_device *dev,
				  u32 info_flags, u32 ctrl_flags, u64 *cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct sta_info *sta = NULL;
	struct ieee80211_fast_tx *fast_tx;

	/* the Ethernet header is read in place (a frame forwarded from
	 * the receive path may be in pieces after it) */
	if (unlikely(!ieee80211_sdata_running(sdata) ||
		     !pskb_may_pull(skb, ETH_HLEN))) {
		kfree_skb(skb);
		return;
	}
	rcu_read_lock();
	if (ieee80211_lookup_ra_sta(sdata, skb, &sta)) {
		sdata->tx_dropped++;
		N80211_STAT_INC(tx_dropped);
		kfree_skb(skb);
		goto out;
	}
	/* the stack's client power save wakes for data (ps.c) */
	if (unlikely(READ_ONCE(sdata->local->ps_sdata) == sdata))
		ieee80211_ps_client_tx(sdata);
	if (sta && !cookie && !info_flags && !ctrl_flags &&
	    (fast_tx = rcu_dereference(sta->fast_tx)) &&
	    ieee80211_xmit_fast(sdata, sta, fast_tx, skb))
		goto out;

	/* the slow path may fragment the frame, encrypt it in software,
	 * copy it for a status report: one buffer */
	if (skb_linearize(skb)) {
		kfree_skb(skb);
		sdata->tx_dropped++;
		N80211_STAT_INC(tx_dropped);
		goto out;
	}
	skb = ieee80211_build_hdr_8023(sdata, skb, info_flags, sta, ctrl_flags,
				       cookie);
	if (!skb) {
		sdata->tx_dropped++;
		N80211_STAT_INC(tx_dropped);
		goto out;
	}
	{
		struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
		int ac = skb->queue_mapping;

		info->flags |= IEEE80211_TX_CTL_FIRST_FRAGMENT;
		if (sta && ac < IEEE80211_NUM_ACS) {
			sta->deflink.tx_stats.bytes[ac] += skb->len;
			sta->deflink.tx_stats.packets[ac]++;
		}
		dev->tx_packets++;
		dev->tx_bytes += skb->len;
	}
	if (sta)
		ieee80211_aggr_check(sdata, sta, skb);
	ieee80211_xmit_frame(sdata, sta, skb);
 out:
	rcu_read_unlock();
}

netdev_tx_t ieee80211_subif_start_xmit(sk_buff_t *skb, struct net_device *dev)
{
	/* the network core keeps skb->protocol in host order; inside the
	 * wireless boundary it is network order (set from the frame) */
	if (skb->len >= ETH_HLEN)
		skb->protocol = (u16)(skb->data[12] | (skb->data[13] << 8));
	__ieee80211_subif_start_xmit(skb, dev, 0, 0, NULL);
	return NETDEV_TX_OK;
}

/* Monitor interfaces: radiotap-prefixed 802.11 frames (injection). */
netdev_tx_t ieee80211_monitor_start_xmit(sk_buff_t *skb,
					 struct net_device *dev)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_sub_if_data *tx_sdata = NULL, *tmp;
	struct ieee80211_hdr *hdr;
	int len_rthdr, hdrlen;
	struct ieee80211_chanctx_conf *chanctx_conf;

	if (skb->len < 8)
		goto fail;
	len_rthdr = ieee80211_get_radiotap_len((const char *)skb->data);
	if (len_rthdr < 8 || skb->len < (u32)len_rthdr + 2)
		goto fail;
	if (!ieee80211_parse_tx_radiotap(skb, dev, NULL))
		goto fail;
	hdr = (struct ieee80211_hdr *)(skb->data + len_rthdr);
	hdrlen = (int)ieee80211_hdrlen(hdr->frame_control);
	if (skb->len < (u32)(len_rthdr + hdrlen))
		goto fail;
	skb_pull(skb, (u32)len_rthdr);

	rcu_read_lock();
	/* the interface the frame comes from: the one with the TA, else the
	 * first running non-monitor one */
	list_for_each_entry_rcu(tmp, &local->interfaces, list) {
		if (!ieee80211_sdata_running(tmp) ||
		    tmp->vif.type == NL80211_IFTYPE_MONITOR ||
		    !(tmp->flags & IEEE80211_SDATA_IN_DRIVER))
			continue;
		if (ether_addr_equal(tmp->vif.addr, hdr->addr2)) {
			tx_sdata = tmp;
			break;
		}
		if (!tx_sdata)
			tx_sdata = tmp;
	}
	if (!tx_sdata) {
		/* only monitors: the radio's own monitor (it holds the
		 * channel), else the interface itself */
		tx_sdata = rcu_dereference(local->monitor_sdata);
		if (!tx_sdata)
			tx_sdata = sdata;
		/* without a vif the driver cannot pick a queue it controls */
		if (!(tx_sdata->flags & IEEE80211_SDATA_IN_DRIVER) &&
		    ieee80211_hw_check(&local->hw, QUEUE_CONTROL)) {
			rcu_read_unlock();
			goto fail;
		}
	}
	chanctx_conf = rcu_dereference(tx_sdata->vif.bss_conf.chanctx_conf);
	(void)chanctx_conf;
	{
		u32 flags = IEEE80211_SKB_CB(skb)->flags;
		u32 cflags = IEEE80211_SKB_CB(skb)->control.flags;

		ieee80211_tx_info_init(tx_sdata, skb,
				       ieee80211_select_queue_80211(tx_sdata,
								    skb, hdr),
				       flags | IEEE80211_TX_CTL_INJECTED |
					       IEEE80211_TX_INTFL_DONT_ENCRYPT,
				       cflags);
	}
	ieee80211_tx_direct(local, NULL, skb);
	rcu_read_unlock();
	return NETDEV_TX_OK;
 fail:
	kfree_skb(skb);
	return NETDEV_TX_OK;
}

/* A management frame (or other 802.11 frame) of the MLME. */
void ieee80211_tx_skb_tid(struct ieee80211_sub_if_data *sdata, sk_buff_t *skb,
			  int tid, int link_id)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr;
	struct sta_info *sta;
	int ac = ieee802_1d_to_ac[tid & 7];
	u32 flags = info->flags, cflags = info->control.flags;
	u32 status_idr = info->status_data_idr, status_data = info->status_data;

	(void)link_id;
	if (skb->len < 10 || !ieee80211_sdata_running(sdata)) {
		kfree_skb(skb);
		return;
	}
	if (ieee80211_skb_resize(sdata, skb,
				 sdata->local->tx_headroom +
					 IEEE80211_ENCRYPT_HEADROOM,
				 (flags & IEEE80211_TX_INTFL_DONT_ENCRYPT) ?
					 N80211_ENCRYPT_NO :
				 ieee80211_is_mgmt(((struct ieee80211_hdr *)
							    skb->data)->frame_control) ?
					 N80211_ENCRYPT_MGMT :
					 N80211_ENCRYPT_DATA)) {
		kfree_skb(skb);
		return;
	}
	skb_reset_mac_header(skb);
	skb->priority = (u32)tid;
	skb->dev = sdata->dev;
	ieee80211_tx_info_init(sdata, skb, (u16)ac, flags, cflags);
	info = IEEE80211_SKB_CB(skb);
	/* a status report the sender asked for (user space frames) */
	info->status_data_idr = status_idr;
	info->status_data = status_data;
	hdr = (void *)skb->data;
	rcu_read_lock();
	sta = sta_info_get(sdata, hdr->addr1);
	if (ieee80211_is_mgmt(hdr->frame_control) &&
	    ieee80211_is_robust_mgmt_frame(skb) && sta &&
	    !test_sta_flag(sta, WLAN_STA_MFP))
		info->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	if (ieee80211_is_mgmt(hdr->frame_control) &&
	    !ieee80211_is_robust_mgmt_frame(skb))
		info->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	ieee80211_xmit_frame(sdata, sta, skb);
	rcu_read_unlock();
}

int ieee80211_tx_control_port(struct wiphy *wiphy, struct net_device *dev,
			      const u8 *buf, size_t len, const u8 *dest,
			      __be16 proto, bool unencrypted, int link_id,
			      u64 *cookie)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_local *local = sdata->local;
	sk_buff_t *skb;
	struct ethhdr *ehdr;
	u32 ctrl_flags = 0;
	u32 flags = 0;

	(void)wiphy;
	(void)link_id;
	/* Only accept CONTROL_PORT_PROTOCOL configured in CONNECT/ASSOCIATE
	 * or Pre-Authentication */
	if (proto != sdata->control_port_protocol &&
	    proto != cpu_to_be16(ETH_P_PREAUTH))
		return -EINVAL;
	if (len > IEEE80211_MAX_DATA_LEN)
		return -EINVAL;
	if (proto == sdata->control_port_protocol)
		ctrl_flags |= IEEE80211_TX_CTRL_PORT_CTRL_PROTO |
			      IEEE80211_TX_CTRL_SKIP_MPATH_LOOKUP;
	if (unencrypted)
		flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT;
	flags |= IEEE80211_TX_INTFL_NL80211_FRAME_TX;

	skb = dev_alloc_skb(local->hw.extra_tx_headroom +
			    sizeof(struct ethhdr) + len + 64);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, local->hw.extra_tx_headroom + 64);
	skb_put_data(skb, buf, len);
	ehdr = (struct ethhdr *)skb_push(skb, sizeof(struct ethhdr));
	memcpy(ehdr->h_dest, dest, ETH_ALEN);
	memcpy(ehdr->h_source, sdata->vif.addr, ETH_ALEN);
	ehdr->h_proto = proto;
	skb->dev = dev;
	skb->protocol = proto;
	skb_reset_network_header(skb);
	skb_reset_mac_header(skb);
	/* the port is not authorized yet: no fast path, our own checks */
	__ieee80211_subif_start_xmit(skb, skb->dev, flags, ctrl_flags, cookie);
	return 0;
}

bool ieee80211_tx_prepare_skb(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif, struct sk_buff *skb,
			      int band, struct ieee80211_sta **sta)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct sta_info *si;
	bool ret;

	if (skb->len < 24)
		return false;
	rcu_read_lock();
	si = sta_info_get(sdata, hdr->addr1);
	info->band = (u32)band;
	info->control.vif = vif;
	info->hw_queue = vif->hw_queue[skb_get_queue_mapping(skb) &
				       (IEEE80211_NUM_ACS - 1)];
	ret = ieee80211_tx_late(local, sdata, si, skb) == 0;
	if (sta)
		*sta = si && si->uploaded ? &si->sta : NULL;
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL(ieee80211_tx_prepare_skb);

int ieee80211_encrypt_tx_skb(struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_key *key;
	int ret = 0;

	/* a frame of a key the driver accepted but wants encrypted in
	 * software after all (it was prepared for the hardware: no IV) */
	if (!info->control.hw_key)
		return 0;
	if (!info->control.vif || skb->len < 24)
		return -EINVAL;
	sdata = vif_to_sdata(info->control.vif);
	rcu_read_lock();
	key = key_conf_to_key(info->control.hw_key);
	if (key) {
		/* the caller wants the software path: in place, on a private
		 * linear frame */
		if (n80211_tx_make_writable(skb, IEEE80211_ENCRYPT_TAILROOM)) {
			rcu_read_unlock();
			return -ENOMEM;
		}
		hdr = (void *)skb->data;
		info->control.hw_key = NULL;
		if (!n80211_key_is_bip(key))
			hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);
		if (key->conf.cipher == WLAN_CIPHER_SUITE_TKIP)
			ret = ieee80211_tx_michael_mic_add(key, skb, info);
		if (!ret)
			ret = ieee80211_crypto_encrypt_skb(sdata->local, key, skb);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL(ieee80211_encrypt_tx_skb);

int ieee80211_reserve_tid(struct ieee80211_sta *pubsta, u8 tid)
{
	(void)pubsta;
	(void)tid;
	WARN_ONCE(1, "net80211: TID reservation (TDLS) is not supported\n");
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(ieee80211_reserve_tid);

void ieee80211_unreserve_tid(struct ieee80211_sta *pubsta, u8 tid)
{
	(void)pubsta;
	(void)tid;
}
EXPORT_SYMBOL(ieee80211_unreserve_tid);

/* ===========================================================================
 * Frames given to the driver outside the TXQs (power save releases, group
 * frames after the DTIM beacon), fragmentation, airtime queue limits
 * ======================================================================== */

/* sequence number, key and encryption, rates: what the TXQ path does at
 * dequeue.  0, or -errno (the caller frees the frame). */
int ieee80211_tx_prepare_for_driver(struct ieee80211_sub_if_data *sdata,
				    struct sta_info *sta, sk_buff_t *skb)
{
	int ret;

	ieee80211_tx_assign_seq(sdata, sta, skb);
	rcu_read_lock();
	ret = ieee80211_tx_late(sdata->local, sdata, sta, skb);
	rcu_read_unlock();
	return ret;
}

void ieee80211_tx_to_driver(struct ieee80211_local *local,
			    struct sta_info *sta, sk_buff_t *skb)
{
	rcu_read_lock();
	ieee80211_tx_direct(local, sta, skb);
	rcu_read_unlock();
}

/* An MSDU above the fragmentation threshold (hardware without
 * SUPPORTS_TX_FRAG): the frame is cut into fragments of the threshold
 * (802.11 header + payload + FCS); the first stays in skb, the others go
 * to txqi->frags and are dequeued next, each encrypted on its own (with
 * its own PN).  Called with txqi->lock held, after the sequence number
 * was assigned.  0 (also: nothing to do) or -ENOMEM. */
int ieee80211_tx_fragment(struct ieee80211_sub_if_data *sdata,
			  struct txq_info *txqi, sk_buff_t *skb)
{
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	u32 thr = local->hw.wiphy->frag_threshold;
	unsigned int hdrlen, per, pos, rem;
	struct sk_buff_head frags;
	sk_buff_t *f, *last;
	u16 seq, fragno = 0;

	if (likely(thr == (u32)-1 || thr == 0 || skb->len + FCS_LEN <= thr))
		return 0;
	if (ieee80211_hw_check(&local->hw, SUPPORTS_TX_FRAG))
		return 0;
	if (info->flags & (IEEE80211_TX_CTL_DONTFRAG | IEEE80211_TX_CTL_AMPDU |
			   IEEE80211_TX_CTL_HW_80211_ENCAP))
		return 0;
	if (skb->len < 24 || !ieee80211_is_data_present(hdr->frame_control) ||
	    is_multicast_ether_addr(hdr->addr1))
		return 0;
	/* the fragments are copied out of one buffer */
	if (skb_linearize(skb))
		return -ENOMEM;
	hdr = (void *)skb->data;
	if (txqi->txq.sta) {
		struct sta_info *sta = container_of_sta(txqi->txq.sta);
		struct ieee80211_key *key;
		bool tkip = false;

		/* the Michael MIC covers the whole MSDU: TKIP frames are
		 * not fragmented here */
		rcu_read_lock();
		key = sta->ptk_idx < NUM_DEFAULT_KEYS ?
			      rcu_dereference(sta->ptk[sta->ptk_idx]) : NULL;
		tkip = key && key->conf.cipher == WLAN_CIPHER_SUITE_TKIP;
		rcu_read_unlock();
		if (tkip)
			return 0;
	}
	hdrlen = ieee80211_hdrlen(hdr->frame_control);
	if (thr < hdrlen + FCS_LEN + 64)
		return 0;
	per = thr - hdrlen - FCS_LEN;
	if (skb->len <= hdrlen + per)
		return 0;
	seq = le16_to_cpu(hdr->seq_ctrl) & IEEE80211_SCTL_SEQ;
	pos = hdrlen + per;
	rem = skb->len - pos;
	__skb_queue_head_init(&frags);
	while (rem) {
		unsigned int len = min_t(unsigned int, rem, per);
		struct ieee80211_hdr *fh;

		f = dev_alloc_skb(local->tx_headroom + IEEE80211_ENCRYPT_HEADROOM +
				  hdrlen + len + IEEE80211_ENCRYPT_TAILROOM);
		if (!f) {
			while ((f = __skb_dequeue(&frags)))
				kfree_skb(f);
			return -ENOMEM;
		}
		skb_reserve(f, local->tx_headroom + IEEE80211_ENCRYPT_HEADROOM);
		skb_put_data(f, skb->data, hdrlen);
		skb_put_data(f, skb->data + pos, len);
		memcpy(f->cb, skb->cb, sizeof(skb->cb));
		f->priority = skb->priority;
		f->queue_mapping = skb->queue_mapping;
		f->protocol = skb->protocol;
		f->dev = skb->dev;
		fh = (void *)f->data;
		fh->seq_ctrl = cpu_to_le16(seq | (++fragno & IEEE80211_SCTL_FRAG));
		if (rem > len)
			fh->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREFRAGS);
		IEEE80211_SKB_CB(f)->flags &= ~(IEEE80211_TX_CTL_FIRST_FRAGMENT |
						IEEE80211_TX_CTL_REQ_TX_STATUS);
		IEEE80211_SKB_CB(f)->status_data_idr = 0;
		IEEE80211_SKB_CB(f)->status_data = 0;
		__skb_queue_tail(&frags, f);
		pos += len;
		rem -= len;
	}
	/* a status report the sender asked for comes with the last one */
	last = skb_peek_tail(&frags);
	if (last && (info->flags & IEEE80211_TX_CTL_REQ_TX_STATUS)) {
		IEEE80211_SKB_CB(last)->flags |= IEEE80211_TX_CTL_REQ_TX_STATUS;
		IEEE80211_SKB_CB(last)->status_data_idr = info->status_data_idr;
		IEEE80211_SKB_CB(last)->status_data = info->status_data;
		info->flags &= ~IEEE80211_TX_CTL_REQ_TX_STATUS;
		info->status_data_idr = 0;
		info->status_data = 0;
	}
	skb_trim(skb, hdrlen + per);
	hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREFRAGS);
	hdr->seq_ctrl = cpu_to_le16(seq);
	info->flags |= IEEE80211_TX_CTL_FIRST_FRAGMENT;
	while ((f = __skb_dequeue(&frags)))
		__skb_queue_tail(&txqi->frags, f);
	local->dot11TransmittedFragmentCount += fragno + 1;
	return 0;
}

void ieee80211_aql_init(struct ieee80211_local *local)
{
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		local->aql_txq_limit_low[ac] = IEEE80211_DEFAULT_AQL_TXQ_LIMIT_L;
		local->aql_txq_limit_high[ac] = IEEE80211_DEFAULT_AQL_TXQ_LIMIT_H;
		atomic_set(&local->aql_ac_pending_airtime[ac], 0);
	}
	local->aql_threshold = IEEE80211_AQL_THRESHOLD;
	atomic_set(&local->aql_total_pending_airtime, 0);
}

/* The airtime (us) a frame will take: from the rate the host rate control
 * chose, else a conservative 54 Mbit/s guess (hardware rate control). */
u16 ieee80211_aql_estimate(struct ieee80211_local *local,
			   struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	u32 us;

	(void)sdata;
	if (!sta)
		return 0;
	us = ieee80211_calc_tx_airtime(&local->hw, info, (int)skb->len);
	if (!us)
		us = (skb->len * 8) / 54 + 50;
	return (u16)min_t(u32, us, 4095);
}
