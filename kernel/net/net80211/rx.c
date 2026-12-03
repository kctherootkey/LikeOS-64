/* LikeOS net80211 -- the receive path.
 *
 * Drivers hand received frames (802.11 frames with a struct
 * ieee80211_rx_status in skb->cb) to ieee80211_rx_napi()/_list() from
 * their NAPI poll, or to ieee80211_rx_irqsafe() from interrupt context
 * (deferred to local->tasklet).  The path, all under RCU, never sleeping,
 * no global lock:
 *   status sanity -> monitor copies (radiotap) -> the interface(s) and
 *   station the frame is for (RCU lookups) -> fast path for an authorized
 *   station's plain data (hardware-decrypted or unencrypted, no
 *   fragments) -> otherwise the handlers: duplicate detection, state
 *   check, A-MPDU reorder buffer, station statistics, decryption with
 *   replay check, defragmentation, Michael MIC, A-MSDU split, 802.11 ->
 *   802.3 conversion with the port (802.1X) control, delivery to the
 *   network core (GRO through the driver's NAPI) or, for EAPOL with the
 *   control port over nl80211, to the supplicant; BlockAck requests;
 *   management frames to user space registrations and to the MLME
 *   (sdata->skb_queue, processed by the interface work under the wiphy
 *   lock).
 * Every length read from the air is checked before use.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

static const u8 pae_group_addr[ETH_ALEN] __aligned(2) = {
	0x01, 0x80, 0xC2, 0x00, 0x00, 0x03
};

/* ===========================================================================
 * Fragment cache
 * ======================================================================== */

void ieee80211_fragment_cache_init(struct ieee80211_fragment_cache *cache)
{
	spin_lock_init(&cache->lock);
	for (int i = 0; i < IEEE80211_FRAGMENT_MAX; i++)
		skb_queue_head_init(&cache->entries[i].skb_list);
	cache->next = 0;
}

void ieee80211_destroy_frag_cache(struct ieee80211_fragment_cache *cache)
{
	for (int i = 0; i < IEEE80211_FRAGMENT_MAX; i++)
		skb_queue_purge(&cache->entries[i].skb_list);
}

/* ===========================================================================
 * Delivery to the network core
 * ======================================================================== */

void ieee80211_deliver_skb_to_local_stack(sk_buff_t *skb,
					  struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct net_device *dev = sdata->dev;

	if (unlikely(!dev)) {
		kfree_skb(skb);
		return;
	}
	if (unlikely((skb->protocol == sdata->control_port_protocol ||
		      (skb->protocol == cpu_to_be16(ETH_P_PREAUTH) &&
		       !sdata->control_port_no_preauth)) &&
		     sdata->control_port_over_nl80211)) {
		struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
		bool noencrypt = !(status->flag & RX_FLAG_DECRYPTED);

		/* the supplicant gets EAPOL over nl80211 when it asked */
		if (cfg80211_rx_control_port(dev, skb, noencrypt, rx->link_id)) {
			dev_kfree_skb(skb);
			return;
		}
	}
	/* deliver to the network core: host byte order, the core's view */
	skb->protocol = n80211_proto_host(skb->protocol);
	memset(skb->cb, 0, sizeof(skb->cb));
	skb->dev = dev;
	N80211_STAT_INC(rx_delivered);
	if (rx->list) {
		/* ieee80211_rx_list(): the driver hands the batch to the
		 * core once it let go of its receive lock */
		list_add_tail(&skb->list, rx->list);
		return;
	}
	if (rx->napi)
		napi_gro_receive(rx->napi, skb);
	else
		netif_receive_skb(skb);
}

static bool ieee80211_frame_allowed(struct ieee80211_rx_data *rx, __le16 fc);

/* Count, set the link-layer type and hand an 802.3 frame on. */
static void ieee80211_deliver_skb(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct net_device *dev = sdata->dev;
	sk_buff_t *skb = rx->skb;
	struct ethhdr *ehdr = (struct ethhdr *)skb->data;

	if (skb->len < ETH_HLEN) {
		kfree_skb(skb);
		return;
	}
	if (dev) {
		dev->rx_packets++;
		dev->rx_bytes += skb->len;
	}
	if (rx->sta) {
		/* The seqno index has the same property as needed for the
		 * rx_msdu field, i.e. it is IEEE80211_NUM_TIDS for non-QoS-data
		 * frames. */
		rx->link_sta->rx_stats.msdu[rx->seqno_idx]++;
	}
	skb->protocol = ehdr->h_proto; /* network order inside */
	if (is_multicast_ether_addr(ehdr->h_dest))
		skb->pkt_type = is_broadcast_ether_addr(ehdr->h_dest) ?
					PACKET_BROADCAST : PACKET_MULTICAST;
	else
		skb->pkt_type = PACKET_HOST;
	skb_reset_mac_header(skb);
	ieee80211_deliver_skb_to_local_stack(skb, rx);
}

/* ===========================================================================
 * Monitor interfaces
 * ======================================================================== */

/* The frame without the radiotap data the driver put in front of it
 * (HE, HE-MU, L-SIG, TLVs up to the MAC header): what the stack parses
 * starts at the 802.11 header.  The flags that say there is such data
 * go with it. */
static sk_buff_t *ieee80211_rx_strip_rtap(sk_buff_t *skb,
					  unsigned int rtap_space)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);

	struct ieee80211_hdr *hdr;
	unsigned int hdrlen;

	if (rtap_space)
		pskb_pull(skb, rtap_space);
	status->flag &= ~(RX_FLAG_RADIOTAP_TLV_AT_END |
			  RX_FLAG_RADIOTAP_LSIG |
			  RX_FLAG_RADIOTAP_HE_MU |
			  RX_FLAG_RADIOTAP_HE);
	/* A management frame with an HT Control field (+HTC, the Order
	 * bit): the field goes, the stack parses management frames with
	 * their fixed header. */
	if (skb->len < 2)
		return skb;
	hdr = (void *)skb->data;
	if (likely(!ieee80211_is_mgmt(hdr->frame_control) ||
		   !ieee80211_has_order(hdr->frame_control)))
		return skb;
	hdrlen = ieee80211_hdrlen(hdr->frame_control);
	if (!pskb_may_pull(skb, hdrlen)) {
		dev_kfree_skb(skb);
		return NULL;
	}
	hdr = (void *)skb->data;
	hdr->frame_control &= ~cpu_to_le16(IEEE80211_FCTL_ORDER);
	memmove(skb->data + IEEE80211_HT_CTL_LEN, skb->data,
		hdrlen - IEEE80211_HT_CTL_LEN);
	pskb_pull(skb, IEEE80211_HT_CTL_LEN);
	return skb;
}

static sk_buff_t *ieee80211_rx_monitor(struct ieee80211_local *local,
				       sk_buff_t *origskb,
				       struct ieee80211_rate *rate)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(origskb);
	struct ieee80211_sub_if_data *sdata;
	bool only_monitor;
	bool has_fcs = ieee80211_hw_check(&local->hw, RX_INCLUDES_FCS);
	unsigned int rtap_space = 0, min_head_len;

	/* Radiotap data of the driver in front of the frame (iwlwifi,
	 * mt76, rtw89, ath11k/12k on HE/EHT receptions): its length. */
	if (WARN_ON_ONCE(status->flag & RX_FLAG_RADIOTAP_TLV_AT_END &&
			 !skb_mac_header_was_set(origskb))) {
		/* no way to know where the frame starts */
		dev_kfree_skb(origskb);
		return NULL;
	}
	if (status->flag & RX_FLAG_RADIOTAP_HE)
		rtap_space += sizeof(struct ieee80211_radiotap_he);
	if (status->flag & RX_FLAG_RADIOTAP_HE_MU)
		rtap_space += sizeof(struct ieee80211_radiotap_he_mu);
	if (status->flag & RX_FLAG_RADIOTAP_LSIG)
		rtap_space += sizeof(struct ieee80211_radiotap_lsig);
	if (status->flag & RX_FLAG_RADIOTAP_TLV_AT_END)
		rtap_space += (unsigned int)(skb_mac_header(origskb) -
					     origskb->data);
	min_head_len = rtap_space;
	if (!(status->flag & RX_FLAG_NO_PSDU)) {
		if (has_fcs && origskb->len <= FCS_LEN + rtap_space) {
			/* nothing left of the frame (the length comes from
			 * the hardware's descriptor: no warning) */
			dev_kfree_skb(origskb);
			return NULL;
		}
		/* the frame control too */
		min_head_len += 2;
	}
	if (!pskb_may_pull(origskb, min_head_len)) {
		dev_kfree_skb(origskb);
		return NULL;
	}
	/* frames only for monitors: flagged so, or without a PSDU (the
	 * driver's reports of NDPs and other receptions without data) */
	only_monitor = status->flag & (RX_FLAG_ONLY_MONITOR | RX_FLAG_NO_PSDU);

	if (list_empty_careful(&local->mon_list) || !local->monitors) {
		if (only_monitor) {
			dev_kfree_skb(origskb);
			return NULL;
		}
		return ieee80211_rx_strip_rtap(origskb, rtap_space);
	}
	if (status->flag & RX_FLAG_SKIP_MONITOR) {
		if (only_monitor) {
			dev_kfree_skb(origskb);
			return NULL;
		}
		return ieee80211_rx_strip_rtap(origskb, rtap_space);
	}
	list_for_each_entry_rcu(sdata, &local->mon_list, u.mntr.list) {
		sk_buff_t *skb;
		int rtap_len;

		if (!ieee80211_sdata_running(sdata) || !sdata->dev)
			continue;
		if ((status->flag & RX_FLAG_FAILED_FCS_CRC) &&
		    !(sdata->u.mntr.flags & MONITOR_FLAG_FCSFAIL))
			continue;
		rtap_len = ieee80211_rx_radiotap_hdrlen(local, status, origskb);
		skb = skb_copy_expand(origskb, rtap_len + 16, 0, GFP_ATOMIC);
		if (!skb)
			continue;
		/* our radiotap header describes the reception; the
		 * driver's own radiotap data is not passed on */
		if (rtap_space)
			pskb_pull(skb, rtap_space);
		if (has_fcs && skb->len >= FCS_LEN &&
		    !(sdata->u.mntr.flags & MONITOR_FLAG_FCSFAIL))
			skb_trim(skb, skb->len - FCS_LEN);
		ieee80211_add_rx_radiotap_header(local, skb, rate, rtap_len,
						 has_fcs &&
						 (sdata->u.mntr.flags &
						  MONITOR_FLAG_FCSFAIL));
		skb->dev = sdata->dev;
		skb_reset_mac_header(skb);
		skb->pkt_type = PACKET_OTHERHOST;
		skb->protocol = ETH_P_802_2;
		sdata->dev->rx_packets++;
		sdata->dev->rx_bytes += skb->len;
		/* radiotap frames go to packet sockets only (the network
		 * core's receive path is Ethernet) */
		if (__atomic_load_n(&packet_sockets_active, __ATOMIC_RELAXED))
			packet_rcv_tap(skb, ETH_P_802_2);
		kfree_skb(skb);
	}
	if (only_monitor) {
		dev_kfree_skb(origskb);
		return NULL;
	}
	return ieee80211_rx_strip_rtap(origskb, rtap_space);
}

/* ===========================================================================
 * Handlers
 * ======================================================================== */

static ieee80211_rx_result ieee80211_rx_h_check_dup(struct ieee80211_rx_data *rx)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)rx->skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(rx->skb);

	if (status->flag & RX_FLAG_DUP_VALIDATED)
		return RX_CONTINUE;
	/* Drop duplicate 802.11 retransmissions (IEEE 802.11-2012: 9.3.2.10
	 * "Duplicate detection and recovery") */
	if (rx->skb->len < 24)
		return RX_CONTINUE;
	if (ieee80211_is_ctl(hdr->frame_control) ||
	    ieee80211_is_any_nullfunc(hdr->frame_control) ||
	    is_multicast_ether_addr(hdr->addr1))
		return RX_CONTINUE;
	if (!rx->sta)
		return RX_CONTINUE;
	if (unlikely(ieee80211_has_retry(hdr->frame_control) &&
		     rx->sta->last_seq_ctrl[rx->seqno_idx] == hdr->seq_ctrl)) {
		rx->local->dot11FrameDuplicateCount++;
		rx->link_sta->rx_stats.num_duplicates++;
		N80211_STAT_INC(rx_dup);
		return RX_DROP;
	} else if (!(status->flag & RX_FLAG_AMSDU_MORE)) {
		rx->sta->last_seq_ctrl[rx->seqno_idx] = hdr->seq_ctrl;
	}
	return RX_CONTINUE;
}

static ieee80211_rx_result ieee80211_rx_h_check(struct ieee80211_rx_data *rx)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)rx->skb->data;

	/* Drop disallowed frame classes based on STA auth/assoc state;
	 * IEEE 802.11, Chap 5.5. */
	if (unlikely(ieee80211_is_data(hdr->frame_control) &&
		     (!rx->sta || !test_sta_flag(rx->sta, WLAN_STA_ASSOC)))) {
		/* an AP tells hostapd (it deauthenticates the sender) */
		if (n80211_is_ap_or_vlan(rx->sdata) &&
		    !ieee80211_is_any_nullfunc(hdr->frame_control))
			return ieee80211_ap_rx_check_spurious(rx);
		return RX_DROP;
	}
	return RX_CONTINUE;
}

static ieee80211_rx_result ieee80211_rx_h_sta_process(struct ieee80211_rx_data *rx)
{
	struct sta_info *sta = rx->sta;
	struct link_sta_info *link_sta = rx->link_sta;
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	int i;

	if (!sta || !link_sta)
		return RX_CONTINUE;
	/* Update last_rx only for unicast frames from our BSS, so that the
	 * station's inactivity is measured right. */
	if (rx->sdata->vif.type == NL80211_IFTYPE_STATION &&
	    !is_multicast_ether_addr(hdr->addr1))
		ieee80211_sta_reset_conn_monitor(rx->sdata);
	link_sta->rx_stats.last_rx = jiffies;
	if (ieee80211_is_data(hdr->frame_control))
		link_sta->rx_stats.last_rate = 1;
	link_sta->rx_stats.fragments++;
	link_sta->rx_stats.bytes += skb->len;
	link_sta->rx_stats.packets++;
	if (!(status->flag & RX_FLAG_NO_SIGNAL_VAL)) {
		link_sta->rx_stats.last_signal = status->signal;
		ewma_signal_add(&link_sta->rx_stats_avg.signal,
				(unsigned long)-status->signal);
	}
	if (status->chains) {
		link_sta->rx_stats.chains = status->chains;
		for (i = 0; i < IEEE80211_MAX_CHAINS; i++) {
			int signal = status->chain_signal[i];

			if (!(status->chains & BIT(i)))
				continue;
			link_sta->rx_stats.chain_signal_last[i] = (s8)signal;
			ewma_signal_add(&link_sta->rx_stats_avg.chain_signal[i],
					(unsigned long)-signal);
		}
	}
	if (ieee80211_is_s1g_beacon(hdr->frame_control))
		return RX_CONTINUE;

	/* power save: a station of our AP dozing/waking, U-APSD triggers;
	 * our own doze when the AP sends what we polled for (ps.c) */
	if (n80211_is_ap_or_vlan(rx->sdata))
		ieee80211_ps_rx_sta(rx);
	else if (rx->sdata->vif.type == NL80211_IFTYPE_STATION &&
		 ieee80211_is_data(hdr->frame_control) &&
		 !is_multicast_ether_addr(hdr->addr1))
		ieee80211_ps_client_rx_data(rx->sdata, hdr);

	/* Drop (qos-)data::nullfunc frames silently, since they are used
	 * only for powersave control and the stats are done. */
	if (ieee80211_is_any_nullfunc(hdr->frame_control)) {
		rx->local->rx_handlers_drop_nullfunc++;
		/* A 4-address null frame from a station that was not moved
		 * to a 4-address (WDS) VLAN yet: hostapd learns of it (it
		 * creates the VLAN). */
		if (ieee80211_has_a4(hdr->frame_control) &&
		    (rx->sdata->vif.type == NL80211_IFTYPE_AP ||
		     (rx->sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
		      !rcu_access_pointer(rx->sdata->u.vlan.sta)))) {
			if (!test_and_set_sta_flag(sta, WLAN_STA_4ADDR_EVENT) &&
			    rx->sdata->dev)
				cfg80211_rx_unexpected_4addr_frame(rx->sdata->dev,
								   sta->sta.addr,
								   rx->link_id,
								   GFP_ATOMIC);
			return RX_DROP;
		}
		dev_kfree_skb(rx->skb);
		return RX_QUEUED;
	}
	return RX_CONTINUE;
}

/* the key for a received frame (RCU) */
static void ieee80211_rx_get_key(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	struct ieee80211_key *sta_ptk = NULL, *ptk_idx = NULL;
	int keyidx = -1;
	u8 keyid_byte;

	rx->key = NULL;
	if (rx->sta) {
		int ptk = rx->sta->ptk_idx;

		if (ptk < NUM_DEFAULT_KEYS)
			sta_ptk = rcu_dereference(rx->sta->ptk[ptk]);
	}

	if (!ieee80211_has_protected(hdr->frame_control)) {
		/* unprotected: the key that would have been used, for the
		 * drop-unencrypted rule; and BIP for multicast robust
		 * management frames */
		if (ieee80211_is_mgmt(hdr->frame_control) &&
		    is_multicast_ether_addr(hdr->addr1) &&
		    ieee80211_is_robust_mgmt_frame(skb) &&
		    skb->len >= 24 + sizeof(struct ieee80211_mmie)) {
			const u8 *mmie = skb->data + skb->len -
					 sizeof(struct ieee80211_mmie);
			const u8 *mmie16 = skb->len >= 24 +
						   sizeof(struct ieee80211_mmie_16) ?
						   skb->data + skb->len -
							   sizeof(struct ieee80211_mmie_16) :
						   NULL;

			if (mmie[0] == WLAN_EID_MMIE &&
			    mmie[1] == sizeof(struct ieee80211_mmie) - 2)
				keyidx = get_unaligned_le16(mmie + 2);
			else if (mmie16 && mmie16[0] == WLAN_EID_MMIE &&
				 mmie16[1] == sizeof(struct ieee80211_mmie_16) - 2)
				keyidx = get_unaligned_le16(mmie16 + 2);
			if (keyidx >= NUM_DEFAULT_KEYS &&
			    keyidx < NUM_DEFAULT_KEYS + NUM_DEFAULT_MGMT_KEYS)
				rx->key = rcu_dereference(rx->link->gtk[keyidx]);
			if (!rx->key && keyidx < 0)
				rx->key = rcu_dereference(rx->link->default_mgmt_key);
			return;
		}
		if (ieee80211_is_beacon(hdr->frame_control)) {
			struct ieee80211_key *bk =
				rcu_dereference(rx->link->default_beacon_key);

			if (bk && skb->len >= 24 + 12 + sizeof(struct ieee80211_mmie_16)) {
				const u8 *m = skb->data + skb->len - bk->conf.icv_len;

				if (m[0] == WLAN_EID_MMIE)
					rx->key = bk;
			}
			return;
		}
		if (sta_ptk)
			rx->key = sta_ptk;
		else if (!is_multicast_ether_addr(hdr->addr1))
			rx->key = rcu_dereference(rx->sdata->default_unicast_key);
		else
			rx->key = rcu_dereference(rx->link->default_multicast_key);
		return;
	}

	/* protected: the key index from the IV (if the hardware left it) */
	if ((status->flag & RX_FLAG_DECRYPTED) &&
	    (status->flag & RX_FLAG_IV_STRIPPED)) {
		if (!is_multicast_ether_addr(hdr->addr1))
			rx->key = sta_ptk;
		else
			rx->key = rcu_dereference(rx->link->default_multicast_key);
		return;
	}
	/* the key ID octet of the IV; the IV may be beyond the part of a
	 * non-linear frame that was pulled */
	if (skb_copy_bits(skb, hdrlen + 3, &keyid_byte, 1))
		return;
	keyidx = keyid_byte >> 6;
	if (!is_multicast_ether_addr(hdr->addr1) && rx->sta) {
		/* extended key ID: index 0 or 1 of the PTKs */
		ptk_idx = rcu_dereference(rx->sta->ptk[keyidx]);
		if (ptk_idx)
			rx->key = ptk_idx;
		else if (sta_ptk && !(keyid_byte & 0x20)) /* WEP pairwise */
			rx->key = sta_ptk;
		if (rx->key)
			return;
		/* a WEP frame with a default key */
	}
	if (ieee80211_is_mgmt(hdr->frame_control) &&
	    !is_multicast_ether_addr(hdr->addr1)) {
		rx->key = sta_ptk;
		return;
	}
	rx->key = rcu_dereference(rx->link->gtk[keyidx]);
	if (!rx->key)
		rx->key = rcu_dereference(rx->sdata->keys[keyidx]);
	/* the key of a multicast frame must not be a pairwise key */
	if (rx->key && (rx->key->conf.flags & IEEE80211_KEY_FLAG_PAIRWISE))
		rx->key = NULL;
}

static ieee80211_rx_result ieee80211_rx_h_decrypt(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	ieee80211_rx_result result = RX_DROP;
	__le16 fc;
	bool is_bip_frame;

	if (skb->len < 24)
		return RX_CONTINUE;
	fc = hdr->frame_control;
	if (!ieee80211_is_data(fc) && !ieee80211_is_mgmt(fc))
		return RX_CONTINUE;
	ieee80211_rx_get_key(rx);
	is_bip_frame = rx->key && n80211_key_is_bip(rx->key);

	if (!ieee80211_has_protected(fc) && !is_bip_frame) {
		/* not protected: whether it is allowed decides later */
		if (ieee80211_is_beacon(fc))
			rx->key = NULL;
		return RX_CONTINUE;
	}
	if (!rx->key) {
		/* protected, but no key: we cannot read it */
		if (ieee80211_has_protected(fc)) {
			if (status->flag & RX_FLAG_DECRYPTED) {
				/* hardware decrypted with a key we no
				 * longer have: reject */
			}
			N80211_STAT_INC(rx_decrypt_fail);
			return RX_DROP;
		}
		return RX_CONTINUE;
	}
	if (unlikely(rx->key->flags & KEY_FLAG_TAINTED))
		return RX_DROP;
	/* a management frame that is protected must be robust */
	if (ieee80211_is_mgmt(fc) && ieee80211_has_protected(fc) &&
	    !ieee80211_is_robust_mgmt_frame(skb) &&
	    !ieee80211_is_auth(fc))
		return RX_DROP;

	switch (rx->key->conf.cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
		result = ieee80211_crypto_wep_decrypt(rx);
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		result = ieee80211_crypto_tkip_decrypt(rx);
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		result = ieee80211_crypto_ccmp_decrypt(rx, IEEE80211_CCMP_MIC_LEN);
		break;
	case WLAN_CIPHER_SUITE_CCMP_256:
		result = ieee80211_crypto_ccmp_decrypt(rx,
						       IEEE80211_CCMP_256_MIC_LEN);
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		result = ieee80211_crypto_aes_cmac_decrypt(rx, 8);
		break;
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		result = ieee80211_crypto_aes_cmac_decrypt(rx, 16);
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		result = ieee80211_crypto_aes_gmac_decrypt(rx);
		break;
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		result = ieee80211_crypto_gcmp_decrypt(rx);
		break;
	default:
		/* a hardware-only cipher must have been decrypted */
		if (!(status->flag & RX_FLAG_DECRYPTED))
			result = RX_DROP;
		else
			result = RX_CONTINUE;
		break;
	}
	/* the frame is decrypted now */
	if (result == RX_CONTINUE)
		status->flag |= RX_FLAG_DECRYPTED;
	return result;
}

static inline struct ieee80211_fragment_entry *
ieee80211_reassemble_add(struct ieee80211_fragment_cache *cache,
			 unsigned int frag, unsigned int seq, int rx_queue,
			 sk_buff_t **skb)
{
	struct ieee80211_fragment_entry *entry;

	entry = &cache->entries[cache->next++];
	if (cache->next >= IEEE80211_FRAGMENT_MAX)
		cache->next = 0;
	skb_queue_purge(&entry->skb_list);
	__skb_queue_tail(&entry->skb_list, *skb); /* no need for locking */
	*skb = NULL;
	entry->first_frag_time = jiffies;
	entry->seq = (u16)seq;
	entry->rx_queue = (u8)rx_queue;
	entry->last_frag = (u16)frag;
	entry->check_sequential_pn = false;
	entry->extra_len = 0;
	return entry;
}

static inline struct ieee80211_fragment_entry *
ieee80211_reassemble_find(struct ieee80211_fragment_cache *cache,
			  unsigned int frag, unsigned int seq,
			  int rx_queue, struct ieee80211_hdr *hdr)
{
	struct ieee80211_fragment_entry *entry;
	int i, idx;

	idx = (int)cache->next;
	for (i = 0; i < IEEE80211_FRAGMENT_MAX; i++) {
		struct ieee80211_hdr *f_hdr;
		sk_buff_t *f_skb;

		idx--;
		if (idx < 0)
			idx = IEEE80211_FRAGMENT_MAX - 1;
		entry = &cache->entries[idx];
		if (skb_queue_empty(&entry->skb_list) || entry->seq != seq ||
		    entry->rx_queue != rx_queue ||
		    entry->last_frag + 1u != frag)
			continue;
		f_skb = skb_peek(&entry->skb_list);
		f_hdr = (struct ieee80211_hdr *)f_skb->data;
		/* Check ftype and addresses are equal, else check next fragment */
		if (((hdr->frame_control ^ f_hdr->frame_control) &
		     cpu_to_le16(IEEE80211_FCTL_FTYPE)) ||
		    !ether_addr_equal(hdr->addr1, f_hdr->addr1) ||
		    !ether_addr_equal(hdr->addr2, f_hdr->addr2))
			continue;
		if (time_after(jiffies, entry->first_frag_time +
						msecs_to_jiffies(N80211_DEFRAG_TIMEOUT_MS))) {
			skb_queue_purge(&entry->skb_list);
			continue;
		}
		return entry;
	}
	return NULL;
}

static bool requires_sequential_pn(struct ieee80211_rx_data *rx, __le16 fc)
{
	return rx->key &&
	       (rx->key->conf.cipher == WLAN_CIPHER_SUITE_CCMP ||
		rx->key->conf.cipher == WLAN_CIPHER_SUITE_CCMP_256 ||
		rx->key->conf.cipher == WLAN_CIPHER_SUITE_GCMP ||
		rx->key->conf.cipher == WLAN_CIPHER_SUITE_GCMP_256) &&
	       ieee80211_has_protected(fc);
}

static ieee80211_rx_result ieee80211_rx_h_defragment(struct ieee80211_rx_data *rx)
{
	struct ieee80211_fragment_cache *cache = &rx->sdata->frags;
	struct ieee80211_hdr *hdr;
	u16 sc;
	__le16 fc;
	unsigned int frag, seq;
	struct ieee80211_fragment_entry *entry;
	sk_buff_t *skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(rx->skb);
	unsigned long flags;

	hdr = (struct ieee80211_hdr *)rx->skb->data;
	if (rx->skb->len < 24)
		return RX_CONTINUE;
	fc = hdr->frame_control;
	if (ieee80211_is_ctl(fc) || ieee80211_is_ext(fc))
		return RX_CONTINUE;
	sc = le16_to_cpu(hdr->seq_ctrl);
	frag = sc & IEEE80211_SCTL_FRAG;
	if (rx->sta)
		cache = &rx->sta->frags;
	if (likely(!ieee80211_has_morefrags(fc) && frag == 0))
		goto out;
	if (is_multicast_ether_addr(hdr->addr1))
		return RX_DROP;
	/* the fragments are copied together below: each one in one piece
	 * (the header pointer is stale after that) */
	if (skb_linearize(rx->skb))
		return RX_DROP;
	hdr = (struct ieee80211_hdr *)rx->skb->data;
	seq = (sc & IEEE80211_SCTL_SEQ) >> 4;

	spin_lock_irqsave(&cache->lock, flags);
	if (frag == 0) {
		/* This is the first fragment of a new frame. */
		entry = ieee80211_reassemble_add(cache, frag, seq,
						 rx->seqno_idx, &(rx->skb));
		if (requires_sequential_pn(rx, fc)) {
			int queue = rx->security_idx;

			/* Store CCMP/GCMP PN so that we can verify that the
			 * next fragment has a sequential PN value. */
			entry->check_sequential_pn = true;
			entry->is_protected = true;
			entry->key_color = rx->key->color;
			memcpy(entry->last_pn,
			       rx->key->u.ccmp.rx_pn[queue],
			       IEEE80211_CCMP_PN_LEN);
			BUILD_BUG_ON(offsetof(struct ieee80211_key, u.ccmp.rx_pn) !=
				     offsetof(struct ieee80211_key, u.gcmp.rx_pn));
		} else if (rx->key && ieee80211_has_protected(fc)) {
			entry->is_protected = true;
			entry->key_color = rx->key->color;
		}
		spin_unlock_irqrestore(&cache->lock, flags);
		return RX_QUEUED;
	}

	/* This is a fragment for a frame that should already be pending in
	 * fragment cache. Add this fragment to the end of the pending entry. */
	entry = ieee80211_reassemble_find(cache, frag, seq, rx->seqno_idx, hdr);
	if (!entry) {
		spin_unlock_irqrestore(&cache->lock, flags);
		rx->local->rx_handlers_drop_defrag++;
		return RX_DROP;
	}

	/* "The receiver shall discard MSDUs and MMPDUs whose constituent
	 *  MPDU PN values are not incrementing in steps of 1."
	 * see IEEE P802.11-REVmc/D5.0, 12.5.3.4.4, item d (for CCMP)
	 * and IEEE P802.11-REVmc/D5.0, 12.5.5.4.4, item d (for GCMP) */
	if (entry->check_sequential_pn) {
		int i;
		u8 pn[IEEE80211_CCMP_PN_LEN], *rpn;

		if (!requires_sequential_pn(rx, fc) ||
		    entry->key_color != rx->key->color) {
			spin_unlock_irqrestore(&cache->lock, flags);
			return RX_DROP;
		}
		memcpy(pn, entry->last_pn, IEEE80211_CCMP_PN_LEN);
		for (i = IEEE80211_CCMP_PN_LEN - 1; i >= 0; i--) {
			pn[i]++;
			if (pn[i])
				break;
		}
		rpn = rx->ccm_gcm.pn;
		if (memcmp(pn, rpn, IEEE80211_CCMP_PN_LEN)) {
			spin_unlock_irqrestore(&cache->lock, flags);
			return RX_DROP;
		}
		memcpy(entry->last_pn, pn, IEEE80211_CCMP_PN_LEN);
	} else if (entry->is_protected &&
		   (!rx->key || !ieee80211_has_protected(fc) ||
		    rx->key->color != entry->key_color)) {
		/* Drop this as a mixed key or fragment cache attack, even
		 * if for TKIP Michael MIC should protect us, and WEP is a
		 * lost cause anyway. */
		spin_unlock_irqrestore(&cache->lock, flags);
		return RX_DROP;
	} else if (!entry->is_protected && rx->key &&
		   ieee80211_has_protected(fc)) {
		/* a protected fragment after an unprotected first one */
		spin_unlock_irqrestore(&cache->lock, flags);
		return RX_DROP;
	}

	skb_pull(rx->skb, ieee80211_hdrlen(fc));
	/* The frame being reassembled never grows past the largest MSDU: a
	 * sender piling up fragments is refused at the first one too many,
	 * and what was collected goes (the copy below makes room for
	 * extra_len bytes, so the count must cover every byte queued). */
	if (rx->skb->len > IEEE80211_MAX_DATA_LEN + 32 - entry->extra_len) {
		skb_queue_purge(&entry->skb_list);
		spin_unlock_irqrestore(&cache->lock, flags);
		rx->local->rx_handlers_drop_defrag++;
		return RX_DROP;
	}
	__skb_queue_tail(&entry->skb_list, rx->skb);
	entry->last_frag = (u16)frag;
	entry->extra_len += rx->skb->len;
	if (ieee80211_has_morefrags(fc)) {
		rx->skb = NULL;
		spin_unlock_irqrestore(&cache->lock, flags);
		return RX_QUEUED;
	}

	rx->skb = __skb_dequeue(&entry->skb_list);
	if ((u32)skb_tailroom(rx->skb) < entry->extra_len) {
		sk_buff_t *n;

		rx->local->rx_expand_skb_head_defrag++;
		n = skb_copy_expand(rx->skb, 0, entry->extra_len, GFP_ATOMIC);
		if (!n) {
			skb_queue_purge(&entry->skb_list);
			spin_unlock_irqrestore(&cache->lock, flags);
			dev_kfree_skb(rx->skb);
			rx->skb = NULL;
			return RX_QUEUED;
		}
		dev_kfree_skb(rx->skb);
		rx->skb = n;
	}
	while ((skb = __skb_dequeue(&entry->skb_list))) {
		skb_put_data(rx->skb, skb->data, skb->len);
		dev_kfree_skb(skb);
	}
	spin_unlock_irqrestore(&cache->lock, flags);
	N80211_STAT_INC(rx_defrag);
	rx->local->rx_handlers_fragments++;

 out:
	if (rx->sta)
		rx->link_sta->rx_stats.packets++;
	hdr = (struct ieee80211_hdr *)rx->skb->data;
	hdr->frame_control &= ~cpu_to_le16(IEEE80211_FCTL_MOREFRAGS);
	(void)status;
	return RX_CONTINUE;
}

static int ieee80211_802_1x_port_control(struct ieee80211_rx_data *rx)
{
	if (unlikely(!rx->sta || !test_sta_flag(rx->sta, WLAN_STA_AUTHORIZED)))
		return -EACCES;
	return 0;
}

static int ieee80211_drop_unencrypted(struct ieee80211_rx_data *rx, __le16 fc)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(rx->skb);

	/* Pass through unencrypted frames if the hardware has decrypted
	 * them already. */
	if (status->flag & RX_FLAG_DECRYPTED)
		return 0;
	/* Drop unencrypted frames if key is set. */
	if (unlikely(!ieee80211_has_protected(fc) &&
		     !ieee80211_is_any_nullfunc(fc) &&
		     ieee80211_is_data(fc) && rx->key))
		return -EACCES;
	return 0;
}

static bool ieee80211_frame_allowed(struct ieee80211_rx_data *rx, __le16 fc)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ethhdr *ehdr = (struct ethhdr *)rx->skb->data;

	if (rx->skb->len < ETH_HLEN)
		return false;
	/* Allow EAPOL frames to us/the PAE group address regardless of
	 * whether the frame was encrypted or not, and always disallow all
	 * other destination addresses for them. */
	if (unlikely(ehdr->h_proto == sdata->control_port_protocol))
		return ether_addr_equal(ehdr->h_dest, sdata->vif.addr) ||
		       ether_addr_equal(ehdr->h_dest, pae_group_addr);
	if (ieee80211_802_1x_port_control(rx) ||
	    ieee80211_drop_unencrypted(rx, fc))
		return false;
	return true;
}

static ieee80211_rx_result __ieee80211_rx_h_amsdu(struct ieee80211_rx_data *rx,
						  u8 data_offset)
{
	struct net_device *dev = rx->sdata->dev;
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	__le16 fc = hdr->frame_control;
	struct sk_buff_head frame_list;
	struct ethhdr ethhdr;
	const u8 *check_da = ethhdr.h_dest, *check_sa = ethhdr.h_source;
	u8 cb[sizeof(skb->cb)] __aligned(8);

	if (unlikely(ieee80211_has_a4(hdr->frame_control))) {
		switch (rx->sdata->vif.type) {
		case NL80211_IFTYPE_AP_VLAN:
			if (!rcu_access_pointer(rx->sdata->u.vlan.sta))
				return RX_DROP;
			break;
		case NL80211_IFTYPE_STATION:
			if (!rx->sdata->u.mgd.use_4addr)
				return RX_DROP;
			break;
		default:
			return RX_DROP;
		}
	}
	/* The subframes must carry the addresses of the frame around them
	 * (ethhdr, filled in below): an AP checks each one's source (the
	 * station that sent it), a station each one's destination (itself
	 * or a group) -- on a TDLS link and an IBSS both. */
	switch (rx->sdata->vif.type) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_P2P_GO:
		check_da = NULL;
		break;
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		if (!test_sta_flag(rx->sta, WLAN_STA_TDLS_PEER))
			check_sa = NULL;
		break;
	default:
		break;
	}
	skb->dev = dev;
	__skb_queue_head_init(&frame_list);
	if (ieee80211_data_to_8023_exthdr(skb, &ethhdr, rx->sdata->vif.addr,
					  rx->sdata->vif.type, data_offset,
					  true))
		return RX_DROP;
	if (!ieee80211_is_valid_amsdu(skb, 0))
		return RX_DROP;
	/* the receive status for the subframes (skb is consumed) */
	memcpy(cb, skb->cb, sizeof(cb));
	ieee80211_amsdu_to_8023s(skb, &frame_list, dev->dev_addr,
				 rx->sdata->vif.type,
				 rx->local->hw.extra_tx_headroom, check_da,
				 check_sa, 0);
	N80211_STAT_INC(rx_amsdu);
	while (!skb_queue_empty(&frame_list)) {
		rx->skb = __skb_dequeue(&frame_list);
		/* the subframes inherit the receive status */
		memcpy(rx->skb->cb, cb, sizeof(cb));
		if (!ieee80211_frame_allowed(rx, fc)) {
			dev_kfree_skb(rx->skb);
			continue;
		}
		ieee80211_deliver_skb(rx);
	}
	return RX_QUEUED;
}

static ieee80211_rx_result ieee80211_rx_h_amsdu(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	__le16 fc = hdr->frame_control;
	ieee80211_rx_result res;

	if (!ieee80211_is_data(fc))
		return RX_CONTINUE;
	if (unlikely(!ieee80211_is_data_present(fc)))
		return RX_DROP;
	if (!ieee80211_is_data_qos(fc) ||
	    skb->len < ieee80211_hdrlen(fc))
		return RX_CONTINUE;
	if (!(*ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_A_MSDU_PRESENT))
		return RX_CONTINUE;
	if (unlikely(!rx->sta))
		return RX_DROP;
	/* no group A-MSDUs on a 4-address link */
	if (is_multicast_ether_addr(hdr->addr1) &&
	    ((rx->sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	      rcu_access_pointer(rx->sdata->u.vlan.sta)) ||
	     (rx->sdata->vif.type == NL80211_IFTYPE_STATION &&
	      rx->sdata->u.mgd.use_4addr)))
		return RX_DROP;
	/* an A-MSDU must not be a fragment (802.11-2016 10.12) */
	if (ieee80211_has_morefrags(fc))
		return RX_DROP;
	/* the hardware may have split it already: then it is a frame */
	if (rx->flags & IEEE80211_RX_AMSDU)
		return RX_CONTINUE;
	res = __ieee80211_rx_h_amsdu(rx, 0);
	if (res == RX_QUEUED)
		/* skb consumed by the helper; the subframes delivered */
		rx->skb = NULL;
	return res;
}

/* 802.11 -> 802.3 of a data frame with the 4-address rules of the
 * interface: a 4-address frame only on a WDS VLAN or a 4-address client
 * (whose AP may still send 3-address frames to it: then only port
 * control), no group frames on a WDS VLAN.  *port_control: the frame is
 * one of the control port protocol. */
static int n80211_data_to_8023(struct ieee80211_rx_data *rx,
			       bool *port_control)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)rx->skb->data;
	bool check_port_control = false;
	struct ethhdr *ehdr;
	int ret;

	*port_control = false;
	if (ieee80211_has_a4(hdr->frame_control) &&
	    sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    !rcu_access_pointer(sdata->u.vlan.sta))
		return -1;
	if (sdata->vif.type == NL80211_IFTYPE_STATION &&
	    !!sdata->u.mgd.use_4addr !=
		    !!ieee80211_has_a4(hdr->frame_control)) {
		if (!sdata->u.mgd.use_4addr)
			return -1;
		else if (!ether_addr_equal(hdr->addr1, sdata->vif.addr))
			check_port_control = true;
	}
	if (is_multicast_ether_addr(hdr->addr1) &&
	    sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    rcu_access_pointer(sdata->u.vlan.sta))
		return -1;
	ret = ieee80211_data_to_8023_exthdr(rx->skb, NULL, sdata->vif.addr,
					    sdata->vif.type, 0, false);
	if (ret < 0)
		return ret;
	ehdr = (struct ethhdr *)rx->skb->data;
	if (ehdr->h_proto == sdata->control_port_protocol)
		*port_control = true;
	else if (check_port_control)
		return -1;
	return 0;
}

static ieee80211_rx_result ieee80211_rx_h_data(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)rx->skb->data;
	__le16 fc = hdr->frame_control;
	struct net_device *dev = sdata->dev;
	bool port_control;
	int err;

	if (unlikely(!ieee80211_is_data(hdr->frame_control)))
		return RX_CONTINUE;
	if (unlikely(!ieee80211_is_data_present(hdr->frame_control)))
		return RX_DROP;
	if (!dev)
		return RX_DROP;
	/* 4-address frames from a station of our AP (not in a WDS VLAN):
	 * hostapd decides */
	if (unlikely(ieee80211_has_a4(hdr->frame_control) &&
		     n80211_is_ap(sdata))) {
		if (rx->sta && !test_and_set_sta_flag(rx->sta, WLAN_STA_4ADDR_EVENT))
			cfg80211_rx_unexpected_4addr_frame(dev, rx->sta->sta.addr,
							   rx->link_id,
							   GFP_ATOMIC);
		return RX_DROP;
	}
	err = n80211_data_to_8023(rx, &port_control);
	if (unlikely(err))
		return RX_DROP;
	if (!ieee80211_frame_allowed(rx, fc))
		return RX_DROP;
	/* the port control frames of a VLAN's station are the AP's
	 * (hostapd listens there) */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    unlikely(port_control) && sdata->bss) {
		sdata = container_of(sdata->bss, struct ieee80211_sub_if_data,
				     u.ap);
		dev = sdata->dev;
		rx->sdata = sdata;
	}
	rx->skb->dev = dev;
	/* an AP sends frames for its other stations back out (ap.c) */
	if (n80211_is_ap_or_vlan(sdata) && ieee80211_ap_rx_forward(rx))
		return RX_QUEUED;
	ieee80211_deliver_skb(rx);
	return RX_QUEUED;
}

static ieee80211_rx_result ieee80211_rx_h_ctrl(struct ieee80211_rx_data *rx,
					       struct sk_buff_head *frames)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;

	if (likely(!ieee80211_is_ctl(hdr->frame_control)))
		return RX_CONTINUE;
	if (ieee80211_is_back_req(hdr->frame_control)) {
		ieee80211_rx_bar(rx, skb, frames);
		kfree_skb(skb);
		return RX_QUEUED;
	}
	/* PS-Poll of a dozing station of our AP (ps.c) */
	if (ieee80211_is_pspoll(hdr->frame_control) &&
	    ieee80211_ps_rx_pspoll(rx)) {
		kfree_skb(skb);
		return RX_QUEUED;
	}
	/* Block Ack and others: the hardware handles those */
	return RX_DROP;
}

static ieee80211_rx_result ieee80211_rx_h_mgmt_check(struct ieee80211_rx_data *rx)
{
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)rx->skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(rx->skb);

	if (!ieee80211_is_mgmt(mgmt->frame_control))
		return RX_CONTINUE;
	/* at least the header and the frame's fixed part */
	if (rx->skb->len < 24)
		return RX_DROP;
	if (!ieee80211_is_mgmt(mgmt->frame_control))
		return RX_DROP;
	/* drop too small action frames */
	if (ieee80211_is_action(mgmt->frame_control) &&
	    rx->skb->len < IEEE80211_MIN_ACTION_SIZE(category))
		return RX_DROP;
	/* robust unicast management frames from an MFP peer must be
	 * protected (deauth/disassoc reported as unprotected) */
	if (rx->sta && test_sta_flag(rx->sta, WLAN_STA_MFP) &&
	    !is_multicast_ether_addr(mgmt->da) &&
	    ieee80211_is_robust_mgmt_frame(rx->skb) &&
	    !ieee80211_has_protected(mgmt->frame_control) &&
	    !(status->flag & RX_FLAG_DECRYPTED)) {
		if (ieee80211_is_deauth(mgmt->frame_control) ||
		    ieee80211_is_disassoc(mgmt->frame_control))
			cfg80211_rx_unprot_mlme_mgmt(rx->sdata->dev,
						     rx->skb->data,
						     rx->skb->len);
		return RX_DROP;
	}
	/* multicast robust frames need BIP once an IGTK is in use */
	if (rx->sta && test_sta_flag(rx->sta, WLAN_STA_MFP) &&
	    is_multicast_ether_addr(mgmt->da) &&
	    ieee80211_is_robust_mgmt_frame(rx->skb) &&
	    !(rx->key && n80211_key_is_bip(rx->key)) &&
	    rcu_access_pointer(rx->link->default_mgmt_key))
		return RX_DROP;
	return RX_CONTINUE;
}

static ieee80211_rx_result ieee80211_rx_h_action(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)rx->skb->data;
	int len = (int)rx->skb->len;

	if (!ieee80211_is_action(mgmt->frame_control))
		return RX_CONTINUE;
	if (!rx->sta && mgmt->u.action.category != WLAN_CATEGORY_PUBLIC &&
	    mgmt->u.action.category != WLAN_CATEGORY_SELF_PROTECTED &&
	    mgmt->u.action.category != WLAN_CATEGORY_SPECTRUM_MGMT)
		return RX_DROP;

	switch (mgmt->u.action.category) {
	case WLAN_CATEGORY_BACK:
		if (sdata->vif.type != NL80211_IFTYPE_STATION &&
		    sdata->vif.type != NL80211_IFTYPE_P2P_CLIENT &&
		    sdata->vif.type != NL80211_IFTYPE_AP)
			break;
		/* block ack sessions only with associated stations */
		if (n80211_is_ap(sdata) &&
		    (!rx->sta || !test_sta_flag(rx->sta, WLAN_STA_ASSOC)))
			break;
		/* verify action_code is present */
		if (len < (int)IEEE80211_MIN_ACTION_SIZE(action_code))
			break;
		switch (mgmt->u.action.action_code) {
		case WLAN_ACTION_ADDBA_REQ:
			if (len < (int)IEEE80211_MIN_ACTION_SIZE(addba_req))
				goto invalid;
			break;
		case WLAN_ACTION_ADDBA_RESP:
			if (len < (int)IEEE80211_MIN_ACTION_SIZE(addba_resp))
				goto invalid;
			break;
		case WLAN_ACTION_DELBA:
			if (len < (int)IEEE80211_MIN_ACTION_SIZE(delba))
				goto invalid;
			break;
		default:
			goto invalid;
		}
		goto queue;
	case WLAN_CATEGORY_SA_QUERY:
		if (len < (int)IEEE80211_MIN_ACTION_SIZE(sa_query))
			break;
		switch (mgmt->u.action.action_code) {
		case WLAN_ACTION_SA_QUERY_REQUEST:
			if (sdata->vif.type != NL80211_IFTYPE_STATION)
				break;
			goto queue;
		default:
			break;
		}
		break;
	case WLAN_CATEGORY_SPECTRUM_MGMT:
		if (len < (int)IEEE80211_MIN_ACTION_SIZE(action_code))
			break;
		if (sdata->vif.type != NL80211_IFTYPE_STATION)
			break;
		if (mgmt->u.action.action_code == WLAN_ACTION_SPCT_CHL_SWITCH &&
		    ether_addr_equal(mgmt->bssid, sdata->deflink.mgd.bssid))
			goto queue;
		break;
	default:
		break;
	}
	return RX_CONTINUE;

 invalid:
	rx->flags |= IEEE80211_RX_MALFORMED_ACTION_FRM;
	/* will return in the next handlers */
	return RX_CONTINUE;

 queue:
	ieee80211_queue_skb_to_iface(sdata, rx->link_id, rx->sta, rx->skb);
	return RX_QUEUED;
}

static ieee80211_rx_result ieee80211_rx_h_userspace_mgmt(struct ieee80211_rx_data *rx)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(rx->skb);
	struct cfg80211_rx_info info = {
		.freq = ieee80211_rx_status_to_khz(status) / 1000,
		.buf = rx->skb->data,
		.len = rx->skb->len,
		.link_id = rx->link_id,
		.have_link_id = rx->link_id >= 0,
	};

	/* skip known-bad action frames and return them in the next handler */
	if (rx->flags & IEEE80211_RX_MALFORMED_ACTION_FRM)
		return RX_CONTINUE;
	if (!ieee80211_is_mgmt(((struct ieee80211_hdr *)rx->skb->data)->frame_control))
		return RX_CONTINUE;
	/* Getting here means the kernel doesn't know how to handle it, but
	 * maybe userspace does -- include returned frames so userspace can
	 * register for those to know whether ones it transmitted were
	 * processed or returned. */
	if (ieee80211_hw_check(&rx->local->hw, SIGNAL_DBM) &&
	    !(status->flag & RX_FLAG_NO_SIGNAL_VAL))
		info.sig_dbm = status->signal;
	if (cfg80211_rx_mgmt_ext(&rx->sdata->wdev, &info)) {
		if (rx->sta)
			rx->link_sta->rx_stats.packets++;
		dev_kfree_skb(rx->skb);
		return RX_QUEUED;
	}
	return RX_CONTINUE;
}

static ieee80211_rx_result ieee80211_rx_h_mgmt(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	struct ieee80211_mgmt *mgmt = (void *)rx->skb->data;
	__le16 stype;

	if (!ieee80211_is_mgmt(mgmt->frame_control))
		return RX_CONTINUE;
	stype = mgmt->frame_control & cpu_to_le16(IEEE80211_FCTL_STYPE);
	if (sdata->vif.type != NL80211_IFTYPE_STATION &&
	    sdata->vif.type != NL80211_IFTYPE_P2P_CLIENT)
		/* an AP's MLME is hostapd: what it did not register for
		 * (rx_h_userspace_mgmt) ends here; mesh/IBSS not offered */
		return RX_DROP;
	switch (stype) {
	case cpu_to_le16(IEEE80211_STYPE_AUTH):
	case cpu_to_le16(IEEE80211_STYPE_BEACON):
	case cpu_to_le16(IEEE80211_STYPE_PROBE_RESP):
	case cpu_to_le16(IEEE80211_STYPE_ASSOC_RESP):
	case cpu_to_le16(IEEE80211_STYPE_REASSOC_RESP):
	case cpu_to_le16(IEEE80211_STYPE_DEAUTH):
	case cpu_to_le16(IEEE80211_STYPE_DISASSOC):
		break;
	case cpu_to_le16(IEEE80211_STYPE_ACTION):
		/* unknown action frames end here (no error reply) */
		return RX_DROP;
	default:
		return RX_DROP;
	}
	ieee80211_queue_skb_to_iface(sdata, rx->link_id, rx->sta, rx->skb);
	return RX_QUEUED;
}

static void ieee80211_invoke_rx_handlers(struct ieee80211_rx_data *rx)
{
	struct sk_buff_head reorder_release;
	ieee80211_rx_result res;

	__skb_queue_head_init(&reorder_release);
	/* duplicate detection and the state check run before the reorder
	 * buffer: a released frame was checked when it arrived */
	res = ieee80211_rx_h_check_dup(rx);
	if (res == RX_CONTINUE)
		res = ieee80211_rx_h_check(rx);
	if (res != RX_CONTINUE) {
		rx->local->rx_handlers_drop++;
		N80211_STAT_INC(rx_dropped);
		dev_kfree_skb(rx->skb);
		return;
	}
	if (!ieee80211_rx_reorder_ampdu(rx, &reorder_release))
		__skb_queue_tail(&reorder_release, rx->skb);
	rx->flags |= IEEE80211_RX_DEFERRED_RELEASE;
	ieee80211_rx_handlers_after_dup(rx, &reorder_release);
}

/* The handler list without the two checks done before the reorder
 * buffer (used for frames released from it, e.g. by the timer). */
void ieee80211_rx_handlers_after_dup(struct ieee80211_rx_data *rx,
				     struct sk_buff_head *frames)
{
	ieee80211_rx_result res = RX_DROP;
	sk_buff_t *skb;

#define CALL_RXH(rxh)                   \
	do {                            \
		res = rxh(rx);          \
		if (res != RX_CONTINUE) \
			goto rxh_next;  \
	} while (0)

	while ((skb = __skb_dequeue(frames))) {
		rx->skb = skb;
		CALL_RXH(ieee80211_rx_h_sta_process);
		CALL_RXH(ieee80211_rx_h_decrypt);
		CALL_RXH(ieee80211_rx_h_defragment);
		CALL_RXH(ieee80211_rx_h_michael_mic_verify);
		CALL_RXH(ieee80211_rx_h_amsdu);
		CALL_RXH(ieee80211_rx_h_data);
		res = ieee80211_rx_h_ctrl(rx, frames);
		if (res != RX_CONTINUE)
			goto rxh_next;
		CALL_RXH(ieee80211_rx_h_mgmt_check);
		CALL_RXH(ieee80211_rx_h_action);
		CALL_RXH(ieee80211_rx_h_userspace_mgmt);
		CALL_RXH(ieee80211_rx_h_mgmt);
 rxh_next:
		switch (res) {
		case RX_DROP:
			rx->local->rx_handlers_drop++;
			N80211_STAT_INC(rx_dropped);
			if (rx->sta && rx->link_sta)
				rx->link_sta->rx_stats.dropped++;
			if (rx->sdata)
				rx->sdata->rx_dropped++;
			if (rx->skb)
				dev_kfree_skb(rx->skb);
			break;
		case RX_QUEUED:
			rx->local->rx_handlers_queued++;
			break;
		default:
			break;
		}
	}
#undef CALL_RXH
}

/* Frames released from the reorder buffer by its timer (or a BAR). */
void ieee80211_release_reorder_timeout(struct sta_info *sta, int tid)
{
	struct sk_buff_head frames;
	struct ieee80211_rx_data rx = {
		.sta = sta,
		.sdata = sta->sdata,
		.local = sta->local,
		/* This is OK -- must be QoS data frame */
		.security_idx = tid,
		.seqno_idx = tid,
		.link_id = -1,
	};
	struct tid_ampdu_rx *tid_agg_rx;

	rx.link = &sta->sdata->deflink;
	rx.link_sta = &sta->deflink;
	tid_agg_rx = rcu_dereference(sta->ampdu_mlme.tid_rx[tid]);
	if (!tid_agg_rx)
		return;
	__skb_queue_head_init(&frames);
	spin_lock_bh(&tid_agg_rx->reorder_lock);
	ieee80211_sta_reorder_release(sta->sdata, tid_agg_rx, &frames);
	spin_unlock_bh(&tid_agg_rx->reorder_lock);
	ieee80211_rx_handlers_after_dup(&rx, &frames);
}

/* ===========================================================================
 * Fast path
 * ======================================================================== */

void ieee80211_check_fast_rx(struct sta_info *sta)
{
	struct ieee80211_sub_if_data *sdata = sta->sdata;
	struct ieee80211_key *key;
	struct ieee80211_fast_rx fastrx = {
		.dev = sdata->dev,
		.vif_type = sdata->vif.type,
		.control_port_protocol = sdata->control_port_protocol,
	}, *old, *new = NULL;
	u32 offload_flags;

	/* fast-rx doesn't do reordering */
	if (ieee80211_hw_check(&sta->local->hw, AMPDU_AGGREGATION) &&
	    !ieee80211_hw_check(&sta->local->hw, SUPPORTS_REORDERING_BUFFER))
		goto clear;
	if (!sdata->dev)
		goto clear;
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
		if (sta->sta.tdls)
			goto clear;
		/* FromDS: DA = addr1, SA = addr3 */
		fastrx.expected_ds_bits = cpu_to_le16(IEEE80211_FCTL_FROMDS);
		fastrx.da_offs = offsetof(struct ieee80211_hdr, addr1);
		fastrx.sa_offs = offsetof(struct ieee80211_hdr, addr3);
		if (sdata->u.mgd.use_4addr) {
			fastrx.expected_ds_bits |=
				cpu_to_le16(IEEE80211_FCTL_TODS);
			fastrx.da_offs = offsetof(struct ieee80211_hdr, addr3);
			fastrx.sa_offs = offsetof(struct ieee80211_hdr, addr4);
		}
		break;
	default:
		goto clear;
	}
	if (!test_sta_flag(sta, WLAN_STA_AUTHORIZED))
		goto clear;
	memcpy(fastrx.vif_addr, sdata->vif.addr, ETH_ALEN);
	memcpy(fastrx.rfc1042_hdr, rfc1042_header, 6);

	rcu_read_lock();
	key = rcu_dereference(sta->ptk[sta->ptk_idx < NUM_DEFAULT_KEYS ?
					       sta->ptk_idx : 0]);
	if (!key)
		key = rcu_dereference(sdata->default_unicast_key);
	if (key) {
		switch (key->conf.cipher) {
		case WLAN_CIPHER_SUITE_TKIP:
			/* we don't want to deal with MMIC in fast-rx */
			goto clear_rcu;
		case WLAN_CIPHER_SUITE_CCMP:
		case WLAN_CIPHER_SUITE_CCMP_256:
		case WLAN_CIPHER_SUITE_GCMP:
		case WLAN_CIPHER_SUITE_GCMP_256:
			break;
		default:
			/* We also don't want to deal with WEP or cipher
			 * scheme since those require looking up the key
			 * idx in the frame, rather than assuming the PTK
			 * is used (we need to do that for WEP since some
			 * APs use WEP as unicast and multicast but with
			 * different key idx.) */
			goto clear_rcu;
		}
		/* only frames the hardware decrypted take the fast path;
		 * the software path checks PNs per key */
		fastrx.key_cipher_ok = !!(key->flags &
					  KEY_FLAG_UPLOADED_TO_HARDWARE);
		fastrx.icv_len = key->conf.icv_len;
		if (!fastrx.key_cipher_ok)
			goto clear_rcu;
	}
	offload_flags = sdata->vif.offload_flags;
	(void)offload_flags;
	rcu_read_unlock();

	new = kmemdup(&fastrx, sizeof(fastrx), GFP_KERNEL);
	goto out;

clear_rcu:
	rcu_read_unlock();
clear:
	new = NULL;
out:
	old = rcu_dereference_protected(sta->fast_rx, 1);
	rcu_assign_pointer(sta->fast_rx, new);
	if (old)
		kfree_rcu(old, rcu_head);
}

void ieee80211_clear_fast_rx(struct sta_info *sta)
{
	struct ieee80211_fast_rx *old;

	old = rcu_dereference_protected(sta->fast_rx, 1);
	RCU_INIT_POINTER(sta->fast_rx, NULL);
	if (old)
		kfree_rcu(old, rcu_head);
}

void ieee80211_check_fast_rx_iface(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_local *local = sdata->local;
	struct sta_info *sta;

	lockdep_assert_wiphy(local->hw.wiphy);
	list_for_each_entry(sta, &local->sta_list, list) {
		if (sdata != sta->sdata)
			continue;
		ieee80211_check_fast_rx(sta);
	}
}

static bool ieee80211_invoke_fast_rx(struct ieee80211_rx_data *rx,
				     struct ieee80211_fast_rx *fast_rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct sta_info *sta = rx->sta;
	struct link_sta_info *link_sta = rx->link_sta;
	int orig_len = (int)skb->len;
	int hdrlen = (int)ieee80211_hdrlen(hdr->frame_control);
	int snap_offs = hdrlen;
	struct {
		u8 snap[sizeof(rfc1042_header)];
		__be16 proto;
	} *payload __aligned(2);
	struct {
		u8 da[ETH_ALEN];
		u8 sa[ETH_ALEN];
	} addrs __aligned(2);

#define FAST_RX_CRYPT_FLAGS (RX_FLAG_PN_VALIDATED | RX_FLAG_DECRYPTED)

	/* If using encryption, we also need to have:
	 *  - PN_VALIDATED: similar, but the implementation is tricky
	 *  - DECRYPTED: necessary for PN_VALIDATED */
	if (fast_rx->icv_len &&
	    (status->flag & FAST_RX_CRYPT_FLAGS) != FAST_RX_CRYPT_FLAGS)
		return false;
	/* PS-Poll sequence of the stack's client power save (ps.c) */
	if (unlikely(READ_ONCE(rx->local->pspolling)))
		return false;
	if (unlikely(!ieee80211_is_data_present(hdr->frame_control)))
		return false;
	if (unlikely(ieee80211_is_frag(hdr)))
		return false;
	/* Since our interface address cannot be multicast, this implicitly
	 * also rejects multicast frames without the explicit check.
	 *
	 * We shouldn't get any *data* frames not addressed to us (AP mode
	 * will accept multicast *management* frames), but punting here will
	 * make it go through the full checks in ieee80211_accept_frame(). */
	if (!ether_addr_equal(fast_rx->vif_addr, hdr->addr1))
		return false;
	if ((hdr->frame_control & cpu_to_le16(IEEE80211_FCTL_FROMDS |
					      IEEE80211_FCTL_TODS)) !=
	    fast_rx->expected_ds_bits)
		return false;
	/* assign the key to drop unencrypted frames (later) and strip the
	 * IV/MIC if necessary (we don't do it if the hardware did) */
	if (fast_rx->icv_len && !ieee80211_has_protected(hdr->frame_control))
		return false;
	if (!fast_rx->icv_len && ieee80211_has_protected(hdr->frame_control))
		return false;
	if (ieee80211_is_data_qos(hdr->frame_control) &&
	    (*ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_A_MSDU_PRESENT) &&
	    !(status->flag & RX_FLAG_AMSDU_MORE) && !(rx->flags & IEEE80211_RX_AMSDU))
		return false; /* A-MSDU to split: the slow path */
	if (fast_rx->icv_len && !(status->flag & RX_FLAG_IV_STRIPPED))
		snap_offs += IEEE80211_CCMP_HDR_LEN;

	/* the SNAP header and EtherType in the linear part (the header
	 * pointer is stale after the pull) */
	if (!pskb_may_pull(skb, (unsigned int)snap_offs + sizeof(*payload)))
		return false;
	hdr = (void *)skb->data;
	payload = (void *)(skb->data + snap_offs);
	if (!ether_addr_equal(payload->snap, fast_rx->rfc1042_hdr))
		return false;
	/* Don't handle these here since they require special code. Accept
	 * AARP and IPX even though they should come with a bridge-tunnel
	 * header ... but we don't care. */
	if (unlikely(payload->proto == cpu_to_be16(ETH_P_TDLS) ||
		     payload->proto == fast_rx->control_port_protocol))
		return false;

	/* after this point, don't punt to the slowpath! */
	if (!(status->flag & RX_FLAG_DUP_VALIDATED) &&
	    ieee80211_rx_h_check_dup(rx) != RX_CONTINUE)
		goto drop;

	if (fast_rx->icv_len && !(status->flag & RX_FLAG_MIC_STRIPPED)) {
		if (skb->len < (unsigned int)snap_offs + fast_rx->icv_len +
				       sizeof(*payload) ||
		    pskb_trim(skb, skb->len - fast_rx->icv_len))
			goto drop;
	}

	/* statistics part of ieee80211_rx_h_sta_process() */
	if (!(status->flag & RX_FLAG_NO_SIGNAL_VAL)) {
		link_sta->rx_stats.last_signal = status->signal;
		ewma_signal_add(&link_sta->rx_stats_avg.signal,
				(unsigned long)-status->signal);
	}
	link_sta->rx_stats.last_rx = jiffies;
	link_sta->rx_stats.packets++;
	link_sta->rx_stats.bytes += (u64)orig_len;
	link_sta->rx_stats.fragments++;
	if (sta->sdata->vif.type == NL80211_IFTYPE_STATION)
		ieee80211_sta_reset_conn_monitor(sta->sdata);

	/* do the header conversion - first grab the addresses */
	ether_addr_copy(addrs.da, skb->data + fast_rx->da_offs);
	ether_addr_copy(addrs.sa, skb->data + fast_rx->sa_offs);
	/* remove the SNAP but leave the ethertype */
	skb_pull(skb, (unsigned int)snap_offs + sizeof(rfc1042_header));
	/* push the addresses in front */
	memcpy(skb_push(skb, sizeof(addrs)), &addrs, sizeof(addrs));

	N80211_STAT_INC(rx_fast);
	rx->skb = skb;
	ieee80211_deliver_skb(rx);
	return true;
 drop:
	dev_kfree_skb(skb);
	link_sta->rx_stats.dropped++;
	return true;
}

/* ===========================================================================
 * Dispatch to interfaces
 * ======================================================================== */

static bool ieee80211_accept_frame(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	u8 *bssid = ieee80211_get_bssid(hdr, skb->len, sdata->vif.type);
	bool multicast = is_multicast_ether_addr(hdr->addr1);

	(void)status;
	switch (sdata->vif.type) {
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_P2P_CLIENT:
		/* a 4-address frame has no BSSID */
		if (!bssid && !sdata->u.mgd.use_4addr)
			return false;
		if (multicast) {
			/* multicast data only from our BSS */
			if (bssid && ieee80211_is_data(hdr->frame_control) &&
			    !ether_addr_equal(bssid, sdata->deflink.mgd.bssid))
				return false;
			return true;
		}
		return ether_addr_equal(sdata->vif.addr, hdr->addr1);
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
		return ieee80211_ap_accept_frame(rx);
	default:
		return false; /* mesh, IBSS, OCB: not offered */
	}
}

static bool ieee80211_prepare_and_rx_handle(struct ieee80211_rx_data *rx,
					    sk_buff_t *skb, bool consume)
{
	struct ieee80211_hdr *hdr;

	rx->skb = skb;
	if (!ieee80211_accept_frame(rx))
		return false;
	if (!consume) {
		sk_buff_t *skbn = skb_copy(skb, GFP_ATOMIC);

		if (!skbn)
			return true;
		rx->skb = skbn;
	}
	hdr = (struct ieee80211_hdr *)rx->skb->data;
	if (rx->sta && ieee80211_is_data(hdr->frame_control)) {
		struct ieee80211_fast_rx *fast_rx;

		fast_rx = rcu_dereference(rx->sta->fast_rx);
		if (fast_rx && ieee80211_invoke_fast_rx(rx, fast_rx))
			return true;
	}
	ieee80211_invoke_rx_handlers(rx);
	return true;
}

static void ieee80211_rx_setup_indices(struct ieee80211_rx_data *rx)
{
	struct ieee80211_hdr *hdr = (void *)rx->skb->data;

	if (rx->skb->len >= 24 && ieee80211_is_data_qos(hdr->frame_control) &&
	    rx->skb->len >= ieee80211_hdrlen(hdr->frame_control)) {
		u8 tid = *ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_TID_MASK;

		rx->seqno_idx = tid;
		rx->security_idx = tid;
	} else {
		/* IEEE 802.11-2007 8.3.2.1: non-QoS data frames use TID 0
		 * for replay detection; management frames the extra queue */
		rx->seqno_idx = IEEE80211_NUM_TIDS;
		if (rx->skb->len >= 24 && ieee80211_is_mgmt(hdr->frame_control))
			rx->security_idx = IEEE80211_NUM_TIDS;
		else
			rx->security_idx = 0;
	}
}

static void __ieee80211_rx_handle_packet(struct ieee80211_hw *hw,
					 struct ieee80211_sta *pubsta,
					 sk_buff_t *skb,
					 struct list_head *list,
					 struct napi_struct *napi)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_hdr *hdr;
	__le16 fc;
	struct ieee80211_rx_data rx;
	struct ieee80211_sub_if_data *prev;
	int err = 0;

	fc = ((struct ieee80211_hdr *)skb->data)->frame_control;
	memset(&rx, 0, sizeof(rx));
	rx.skb = skb;
	rx.local = local;
	rx.napi = napi;
	rx.list = list;
	rx.link_id = -1;

	if (ieee80211_is_data(fc) || ieee80211_is_mgmt(fc))
		local->dot11ReceivedFragmentCount++;
	if (ieee80211_is_mgmt(fc)) {
		/* drop frame if too short for header */
		if (skb->len < ieee80211_hdrlen(fc))
			err = -ENOBUFS;
	}
	if (err) {
		dev_kfree_skb(skb);
		return;
	}
	hdr = (struct ieee80211_hdr *)skb->data;
	ieee80211_rx_setup_indices(&rx);

	if (ieee80211_is_mgmt(fc) &&
	    (ieee80211_is_beacon(fc) || ieee80211_is_probe_resp(fc)))
		ieee80211_scan_rx(local, skb);

	if (ieee80211_is_data(fc)) {
		struct sta_info *sta, *prev_sta;

		if (pubsta) {
			sta = container_of_sta(pubsta);
			rx.sta = sta;
			rx.sdata = sta->sdata;
			rx.link = &sta->sdata->deflink;
			rx.link_sta = &sta->deflink;
			if (ieee80211_prepare_and_rx_handle(&rx, skb, true))
				return;
			goto out;
		}
		prev_sta = NULL;
		for_each_sta_info_rcu(local, hdr->addr2, sta) {
			if (!prev_sta) {
				prev_sta = sta;
				continue;
			}
			rx.sta = prev_sta;
			rx.sdata = prev_sta->sdata;
			rx.link = &rx.sdata->deflink;
			rx.link_sta = &prev_sta->deflink;
			ieee80211_prepare_and_rx_handle(&rx, skb, false);
			prev_sta = sta;
		}
		if (prev_sta) {
			rx.sta = prev_sta;
			rx.sdata = prev_sta->sdata;
			rx.link = &rx.sdata->deflink;
			rx.link_sta = &prev_sta->deflink;
			if (ieee80211_prepare_and_rx_handle(&rx, skb, true))
				return;
			goto out;
		}
	}

	prev = NULL;
	list_for_each_entry_rcu(sdata, &local->interfaces, list) {
		if (!ieee80211_sdata_running(sdata))
			continue;
		if (sdata->vif.type == NL80211_IFTYPE_MONITOR ||
		    sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
			continue;
		/* frame is destined for this interface, but if it's not
		 * also for the previous one we handle that after the loop
		 * to avoid copying the SKB once too much */
		if (!prev) {
			prev = sdata;
			continue;
		}
		rx.sdata = prev;
		rx.link = &prev->deflink;
		rx.sta = sta_info_get_bss(prev, hdr->addr2);
		rx.link_sta = rx.sta ? &rx.sta->deflink : NULL;
		ieee80211_prepare_and_rx_handle(&rx, skb, false);
		prev = sdata;
	}
	if (prev) {
		rx.sdata = prev;
		rx.link = &prev->deflink;
		rx.sta = sta_info_get_bss(prev, hdr->addr2);
		rx.link_sta = rx.sta ? &rx.sta->deflink : NULL;
		if (ieee80211_prepare_and_rx_handle(&rx, skb, true))
			return;
	}
 out:
	dev_kfree_skb(skb);
}

/* The 802.3 receive path of drivers that convert in hardware
 * (RX_FLAG_8023: skb->data at the Ethernet header). */
static void ieee80211_rx_8023(struct ieee80211_local *local,
			      struct ieee80211_sta *pubsta, sk_buff_t *skb,
			      struct napi_struct *napi, struct list_head *list)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_rx_data rx = {
		.list = list,
		.local = local,
		.napi = napi,
		.link_id = -1,
	};
	struct sta_info *sta;
	struct ieee80211_fast_rx *fast_rx;
	struct ethhdr *eth;

	if (!pubsta || !pskb_may_pull(skb, ETH_HLEN))
		goto drop;
	sta = container_of_sta(pubsta);
	fast_rx = rcu_dereference(sta->fast_rx);
	rx.sta = sta;
	rx.sdata = sta->sdata;
	rx.link = &sta->sdata->deflink;
	rx.link_sta = &sta->deflink;
	rx.skb = skb;
	rx.seqno_idx = IEEE80211_NUM_TIDS;
	if (!test_sta_flag(sta, WLAN_STA_AUTHORIZED)) {
		eth = (struct ethhdr *)skb->data;
		if (eth->h_proto != sta->sdata->control_port_protocol)
			goto drop;
	}
	(void)fast_rx;
	if (!(status->flag & RX_FLAG_NO_SIGNAL_VAL)) {
		sta->deflink.rx_stats.last_signal = status->signal;
		ewma_signal_add(&sta->deflink.rx_stats_avg.signal,
				(unsigned long)-status->signal);
	}
	sta->deflink.rx_stats.last_rx = jiffies;
	sta->deflink.rx_stats.packets++;
	sta->deflink.rx_stats.bytes += skb->len;
	if (sta->sdata->vif.type == NL80211_IFTYPE_STATION)
		ieee80211_sta_reset_conn_monitor(sta->sdata);
	ieee80211_deliver_skb(&rx);
	return;
drop:
	dev_kfree_skb(skb);
}

static bool ieee80211_rx_status_sane(struct ieee80211_local *local,
				     struct ieee80211_rx_status *status,
				     struct ieee80211_supported_band **psband)
{
	struct ieee80211_supported_band *sband;

	if (WARN_ON_ONCE(status->band >= NUM_NL80211_BANDS))
		return false;
	sband = local->hw.wiphy->bands[status->band];
	if (WARN_ON_ONCE(!sband))
		return false;
	*psband = sband;
	switch (status->encoding) {
	case RX_ENC_LEGACY:
		if (WARN_ONCE(status->rate_idx >= sband->n_bitrates,
			      "Rate marked as an HT rate but passed status->rate_idx is not an MCS index [0-76]: %d (0x%02x)\n",
			      status->rate_idx, status->rate_idx))
			return false;
		break;
	case RX_ENC_HT:
		/* rate_idx is MCS index, which can be [0-76] as documented on:
		 * https://wireless.wiki.kernel.org/en/developers/Documentation/ieee80211/802.11n
		 * Anything else would be some sort of driver or hardware
		 * error. The driver should catch hardware errors. */
		if (WARN(status->rate_idx > 76,
			 "Rate marked as an HT rate but passed status->rate_idx is not an MCS index [0-76]: %d (0x%02x)\n",
			 status->rate_idx, status->rate_idx))
			return false;
		break;
	case RX_ENC_VHT:
		if (WARN_ONCE(status->rate_idx > 11 || !status->nss ||
			      status->nss > 8,
			      "Rate marked as a VHT rate but data is invalid: MCS: %d, NSS: %d\n",
			      status->rate_idx, status->nss))
			return false;
		break;
	case RX_ENC_HE:
		if (WARN_ONCE(status->rate_idx > 11 || !status->nss ||
			      status->nss > 8,
			      "Rate marked as an HE rate but data is invalid: MCS: %d, NSS: %d\n",
			      status->rate_idx, status->nss))
			return false;
		break;
	case RX_ENC_EHT:
		if (WARN_ONCE(status->rate_idx > 15 || !status->nss ||
			      status->nss > 8 ||
			      status->eht.gi > NL80211_RATE_INFO_EHT_GI_3_2,
			      "Rate marked as an EHT rate but data is invalid: MCS:%d, NSS:%d, GI:%d\n",
			      status->rate_idx, status->nss, status->eht.gi))
			return false;
		break;
	default:
		WARN_ON_ONCE(1);
		fallthrough;
	case RX_ENC_UHR:
	case RX_ENC_S1G:
		return false;
	}
	return true;
}

/* This is the receive path handler. It is called by a low level driver
 * when an 802.11 MPDU is received from the hardware. */
static void n80211_rx_internal(struct ieee80211_hw *hw,
			       struct ieee80211_sta *pubsta, sk_buff_t *skb,
			       struct napi_struct *napi, struct list_head *list);

/* The frames ready for the network core are appended to `list' (skb->list)
 * instead of being handed over one by one: a driver that receives under
 * its own lock (mt76) delivers the batch after releasing it.  RCU read
 * side held by the caller. */
void ieee80211_rx_list(struct ieee80211_hw *hw, struct ieee80211_sta *pubsta,
		       struct sk_buff *skb, struct list_head *list)
{
	n80211_rx_internal(hw, pubsta, skb, NULL, list);
}
EXPORT_SYMBOL(ieee80211_rx_list);

void ieee80211_rx_napi_internal(struct ieee80211_hw *hw,
				struct ieee80211_sta *pubsta,
				sk_buff_t *skb, struct napi_struct *napi)
{
	n80211_rx_internal(hw, pubsta, skb, napi, NULL);
}

static void n80211_rx_internal(struct ieee80211_hw *hw,
			       struct ieee80211_sta *pubsta, sk_buff_t *skb,
			       struct napi_struct *napi, struct list_head *list)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_rate *rate = NULL;
	struct ieee80211_supported_band *sband;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr;

	N80211_STAT_INC(rx_frames);
	if (skb_is_nonlinear(skb))
		N80211_STAT_INC(rx_paged);
	/* A frame may come in pieces (a driver's page fragments,
	 * skb_add_rx_frag): every reader below pulls the part it reads into
	 * the linear part first (pskb_may_pull) or copies it out
	 * (skb_copy_bits); what is parsed as a whole -- management frames,
	 * fragments to reassemble, software decryption -- is made linear
	 * where that starts. */
	if (!ieee80211_rx_status_sane(local, status, &sband))
		goto drop;
	/* If we're suspending, it is possible although not too likely that
	 * we'd be getting frames after we sync away all the work. */
	if (unlikely(local->quiescing || local->suspended))
		goto drop;
	/* We might be during a HW reconfig, prevent Rx for the same reason */
	if (unlikely(local->in_reconfig))
		goto drop;
	/* The same happens when we're not even started, but that's
	 * worth a warning. */
	if (WARN_ON(!local->started))
		goto drop;

	if (status->flag & RX_FLAG_8023) {
		ieee80211_rx_8023(local, pubsta, skb, napi, list);
		return;
	}
	if (status->encoding == RX_ENC_LEGACY)
		rate = &sband->bitrates[status->rate_idx];

	/* FCS: strip it (monitors may want it, they copied before) */
	skb = ieee80211_rx_monitor(local, skb, rate);
	if (!skb)
		return;
	if (ieee80211_hw_check(&local->hw, RX_INCLUDES_FCS)) {
		if (skb->len < FCS_LEN || __pskb_trim(skb, skb->len - FCS_LEN))
			goto drop;
	}
	if (status->flag & (RX_FLAG_FAILED_FCS_CRC | RX_FLAG_FAILED_PLCP_CRC))
		goto drop;
	/* the frame must hold at least its frame control and the header
	 * its frame control announces; that header is made linear.  A
	 * management frame is parsed as a whole (elements, MMIE): all of
	 * it; an extension frame only as the S1G beacon (all of it). */
	if (!pskb_may_pull(skb, 10))
		goto drop;
	hdr = (struct ieee80211_hdr *)skb->data;
	if (ieee80211_is_mgmt(hdr->frame_control) ||
	    ieee80211_is_ext(hdr->frame_control)) {
		if (skb->len < ieee80211_hdrlen(hdr->frame_control) ||
		    (ieee80211_is_ext(hdr->frame_control) &&
		     !ieee80211_is_s1g_beacon(hdr->frame_control)) ||
		    skb_linearize(skb))
			goto drop;
	} else if (!pskb_may_pull(skb, ieee80211_hdrlen(hdr->frame_control))) {
		goto drop;
	}
	hdr = (struct ieee80211_hdr *)skb->data;
	if (ieee80211_is_ctl(hdr->frame_control) &&
	    !ieee80211_is_back_req(hdr->frame_control) &&
	    !ieee80211_is_pspoll(hdr->frame_control))
		goto drop; /* control frames: only BAR and PS-Poll matter */
	if (ieee80211_is_back_req(hdr->frame_control) &&
	    skb->len < sizeof(struct ieee80211_bar))
		goto drop;
	if (ieee80211_is_pspoll(hdr->frame_control) &&
	    skb->len < sizeof(struct ieee80211_pspoll))
		goto drop;
	__ieee80211_rx_handle_packet(hw, pubsta, skb, list, napi);
	return;
 drop:
	N80211_STAT_INC(rx_dropped);
	kfree_skb(skb);
}

void ieee80211_rx_napi(struct ieee80211_hw *hw, struct ieee80211_sta *pubsta,
		       struct sk_buff *skb, struct napi_struct *napi)
{
	rcu_read_lock();
	ieee80211_rx_napi_internal(hw, pubsta, skb, napi);
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_rx_napi);

/* The drivers the A-MPDU session machinery is in (iwlwifi): frames the
 * hardware filtered out of a session's reorder window. */
void ieee80211_mark_rx_ba_filtered_frames(struct ieee80211_sta *pubsta, u8 tid,
					  u16 ssn, u64 filtered,
					  u16 received_mpdus)
{
	struct sta_info *sta;
	struct tid_ampdu_rx *tid_agg_rx;
	struct sk_buff_head frames;
	struct ieee80211_rx_data rx = {
		/* This is OK -- must be QoS data frame */
		.security_idx = tid,
		.seqno_idx = tid,
		.link_id = -1,
	};
	int i, diff;

	if (WARN_ON(!pubsta || tid >= IEEE80211_NUM_TIDS))
		return;
	__skb_queue_head_init(&frames);
	sta = container_of_sta(pubsta);
	rx.sta = sta;
	rx.sdata = sta->sdata;
	rx.link = &rx.sdata->deflink;
	rx.link_sta = &sta->deflink;
	rx.local = sta->local;

	rcu_read_lock();
	tid_agg_rx = rcu_dereference(sta->ampdu_mlme.tid_rx[tid]);
	if (!tid_agg_rx)
		goto out;
	spin_lock_bh(&tid_agg_rx->reorder_lock);
	if (received_mpdus >= IEEE80211_SN_MODULO >> 1) {
		int release;

		/* release all frames in the reorder buffer */
		release = (tid_agg_rx->head_seq_num + tid_agg_rx->buf_size) %
			  IEEE80211_SN_MODULO;
		ieee80211_release_reorder_frames_to(sta->sdata, tid_agg_rx,
						    (u16)release, &frames);
		/* update ssn to match received ssn */
		tid_agg_rx->head_seq_num = ssn;
	} else {
		ieee80211_release_reorder_frames_to(sta->sdata, tid_agg_rx,
						    ssn, &frames);
	}
	/* handle the case that received ssn is behind the mac ssn. it can
	 * be tid_agg_rx->buf_size behind and still be valid */
	diff = (tid_agg_rx->head_seq_num - ssn) & IEEE80211_SN_MASK;
	/* the bitmap covers 64 slots: a larger window cannot be marked */
	if (WARN_ON_ONCE(tid_agg_rx->buf_size > 64) ||
	    diff >= tid_agg_rx->buf_size) {
		tid_agg_rx->reorder_buf_filtered = 0;
		goto release;
	}
	filtered = filtered >> diff;
	ssn += (u16)diff;
	/* update bitmap */
	for (i = 0; i < tid_agg_rx->buf_size; i++) {
		int index = (ssn + i) % tid_agg_rx->buf_size;

		tid_agg_rx->reorder_buf_filtered &= ~BIT_ULL(index);
		if (filtered & BIT_ULL(i))
			tid_agg_rx->reorder_buf_filtered |= BIT_ULL(index);
	}
	/* now process also frames that the filter marking released */
	ieee80211_sta_reorder_release(sta->sdata, tid_agg_rx, &frames);
release:
	spin_unlock_bh(&tid_agg_rx->reorder_lock);
	ieee80211_rx_handlers_after_dup(&rx, &frames);
 out:
	rcu_read_unlock();
}
EXPORT_SYMBOL(ieee80211_mark_rx_ba_filtered_frames);
