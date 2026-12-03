/* LikeOS net80211 -- keys: allocation (the cipher contexts of the
 * software path are set up once per key), linking a key to its interface
 * or station with replacement of the previous one, hardware offload
 * (the driver's set_key; a key the hardware refuses is handled in
 * software), default key selection, the key iterators and the sequence
 * counter accessors drivers use (also around a firmware restart), the
 * TKIP phase-1/phase-2 helpers and the TKIP IV writer.
 *
 * Keys are changed under the wiphy lock and found with RCU on the data
 * path; a replaced or removed key is freed after synchronize_net, its
 * material and cipher state wiped.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

static bool n80211_cipher_is_bip(u32 c)
{
	return c == WLAN_CIPHER_SUITE_AES_CMAC ||
	       c == WLAN_CIPHER_SUITE_BIP_CMAC_256 ||
	       c == WLAN_CIPHER_SUITE_BIP_GMAC_128 ||
	       c == WLAN_CIPHER_SUITE_BIP_GMAC_256;
}

/* the PN queues of a cipher (u.gen.rx_pn layout matches ccmp/gcmp) */
static u8 *n80211_key_rx_pn(struct ieee80211_key *key, int queue)
{
	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		return key->u.ccmp.rx_pn[queue];
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		return key->u.gcmp.rx_pn[queue];
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		return key->u.aes_cmac.rx_pn;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		return key->u.aes_gmac.rx_pn;
	default:
		return NULL;
	}
}

struct ieee80211_key *ieee80211_key_alloc(u32 cipher, int idx, size_t key_len,
					  const u8 *key_data, size_t seq_len,
					  const u8 *seq)
{
	struct ieee80211_key *key;
	int i, j, err;

	if (WARN_ON(idx < 0 || idx >= N80211_NUM_GROUP_KEYS))
		return ERR_PTR(-EINVAL);
	if (key_len > 64)
		return ERR_PTR(-EINVAL);

	key = kzalloc(sizeof(struct ieee80211_key) + key_len, GFP_KERNEL);
	if (!key)
		return ERR_PTR(-ENOMEM);

	/* Default to software encryption; we'll later upload the key to
	 * the hardware if possible. */
	key->conf.flags = 0;
	key->flags = 0;
	key->conf.link_id = -1;
	key->conf.cipher = cipher;
	key->conf.keyidx = (s8)idx;
	key->conf.keylen = (u8)key_len;
	err = -EINVAL;
	switch (cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
		if (key_len != WLAN_KEY_LEN_WEP40 &&
		    key_len != WLAN_KEY_LEN_WEP104)
			goto fail;
		key->conf.iv_len = IEEE80211_WEP_IV_LEN;
		key->conf.icv_len = IEEE80211_WEP_ICV_LEN;
		get_random_bytes(&key->u.wep.iv, sizeof(key->u.wep.iv));
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		if (key_len != WLAN_KEY_LEN_TKIP)
			goto fail;
		key->conf.iv_len = IEEE80211_TKIP_IV_LEN;
		key->conf.icv_len = IEEE80211_TKIP_ICV_LEN;
		if (seq) {
			if (seq_len < IEEE80211_TKIP_IV_LEN - 2)
				goto fail;
			for (i = 0; i < NUM_RX_DATA_QUEUES; i++) {
				key->u.tkip.rx[i].iv32 =
					get_unaligned_le32(&seq[2]);
				key->u.tkip.rx[i].iv16 =
					get_unaligned_le16(seq);
			}
		}
		spin_lock_init(&key->u.tkip.txlock);
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		if (key_len != (cipher == WLAN_CIPHER_SUITE_CCMP ?
					WLAN_KEY_LEN_CCMP : WLAN_KEY_LEN_CCMP_256))
			goto fail;
		key->conf.iv_len = IEEE80211_CCMP_HDR_LEN;
		key->conf.icv_len = cipher == WLAN_CIPHER_SUITE_CCMP ?
					    IEEE80211_CCMP_MIC_LEN :
					    IEEE80211_CCMP_256_MIC_LEN;
		if (seq) {
			if (seq_len != IEEE80211_CCMP_PN_LEN)
				goto fail;
			for (i = 0; i < IEEE80211_NUM_RX_PN_QUEUES; i++)
				for (j = 0; j < IEEE80211_CCMP_PN_LEN; j++)
					key->u.ccmp.rx_pn[i][j] =
						seq[IEEE80211_CCMP_PN_LEN - j - 1];
		}
		if (crypto_ccm_setkey(&key->u.ccmp.tfm, key_data, key_len,
				      key->conf.icv_len))
			goto fail;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		if (key_len != (cipher == WLAN_CIPHER_SUITE_AES_CMAC ?
					WLAN_KEY_LEN_AES_CMAC :
					WLAN_KEY_LEN_BIP_CMAC_256))
			goto fail;
		key->conf.iv_len = 0;
		key->conf.icv_len = cipher == WLAN_CIPHER_SUITE_AES_CMAC ?
					    sizeof(struct ieee80211_mmie) :
					    sizeof(struct ieee80211_mmie_16);
		if (seq) {
			if (seq_len != IEEE80211_CMAC_PN_LEN)
				goto fail;
			for (j = 0; j < IEEE80211_CMAC_PN_LEN; j++)
				key->u.aes_cmac.rx_pn[j] =
					seq[IEEE80211_CMAC_PN_LEN - j - 1];
		}
		if (crypto_cmac_setkey(&key->u.aes_cmac.tfm, key_data, key_len))
			goto fail;
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		if (key_len != (cipher == WLAN_CIPHER_SUITE_BIP_GMAC_128 ?
					WLAN_KEY_LEN_BIP_GMAC_128 :
					WLAN_KEY_LEN_BIP_GMAC_256))
			goto fail;
		key->conf.iv_len = 0;
		key->conf.icv_len = sizeof(struct ieee80211_mmie_16);
		if (seq) {
			if (seq_len != IEEE80211_GMAC_PN_LEN)
				goto fail;
			for (j = 0; j < IEEE80211_GMAC_PN_LEN; j++)
				key->u.aes_gmac.rx_pn[j] =
					seq[IEEE80211_GMAC_PN_LEN - j - 1];
		}
		if (crypto_gcm_setkey(&key->u.aes_gmac.tfm, key_data, key_len))
			goto fail;
		break;
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (key_len != (cipher == WLAN_CIPHER_SUITE_GCMP ?
					WLAN_KEY_LEN_GCMP : WLAN_KEY_LEN_GCMP_256))
			goto fail;
		key->conf.iv_len = IEEE80211_GCMP_HDR_LEN;
		key->conf.icv_len = IEEE80211_GCMP_MIC_LEN;
		if (seq) {
			if (seq_len != IEEE80211_GCMP_PN_LEN)
				goto fail;
			for (i = 0; i < IEEE80211_NUM_RX_PN_QUEUES; i++)
				for (j = 0; j < IEEE80211_GCMP_PN_LEN; j++)
					key->u.gcmp.rx_pn[i][j] =
						seq[IEEE80211_GCMP_PN_LEN - j - 1];
		}
		if (crypto_gcm_setkey(&key->u.gcmp.tfm, key_data, key_len))
			goto fail;
		break;
	default:
		/* a cipher only the hardware knows: no software path; the
		 * driver must accept it at link time */
		if (seq && seq_len > IEEE80211_MAX_PN_LEN)
			goto fail;
		key->conf.iv_len = 0;
		key->conf.icv_len = 0;
		if (seq)
			for (i = 0; i < IEEE80211_NUM_RX_PN_QUEUES; i++)
				for (j = 0; j < (int)seq_len; j++)
					key->u.gen.rx_pn[i][j] =
						seq[seq_len - j - 1];
		key->flags |= KEY_FLAG_CIPHER_SCHEME_HW;
		break;
	}
	memcpy(key->conf.key, key_data, key_len);
	INIT_LIST_HEAD(&key->list);
	return key;

fail:
	kfree_sensitive(key);
	return ERR_PTR(err);
}

static void ieee80211_key_wipe(struct ieee80211_key *key)
{
	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		crypto_ccm_clear(&key->u.ccmp.tfm);
		break;
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		crypto_gcm_clear(&key->u.gcmp.tfm);
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		crypto_cmac_clear(&key->u.aes_cmac.tfm);
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		crypto_gcm_clear(&key->u.aes_gmac.tfm);
		break;
	default:
		break;
	}
	crypto_wipe(&key->u, sizeof(key->u));
	crypto_wipe(key->conf.key, key->conf.keylen);
}

static void ieee80211_key_free_common(struct ieee80211_key *key)
{
	ieee80211_key_wipe(key);
	kfree_sensitive(key);
}

void ieee80211_key_free_unused(struct ieee80211_key *key)
{
	if (!key)
		return;
	WARN_ON(key->sdata || key->local);
	ieee80211_key_free_common(key);
}

/* ---- tailroom for software encryption ----
 * An AP VLAN's frames may use its AP's keys (and its own): its count is
 * its own keys' plus the AP's, so every change of the AP's count is
 * also one of each running VLAN's. */
static void n80211_tailroom_need_add(struct ieee80211_sub_if_data *sdata,
				     int delta)
{
	struct ieee80211_sub_if_data *vlan;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	sdata->crypto_tx_tailroom_needed_cnt += delta;
	if (sdata->vif.type != NL80211_IFTYPE_AP)
		return;
	list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list)
		vlan->crypto_tx_tailroom_needed_cnt += delta;
}

/* ---- hardware offload ---- */

static int ieee80211_key_enable_hw_accel(struct ieee80211_key *key)
{
	struct ieee80211_sub_if_data *sdata = key->sdata;
	struct sta_info *sta = key->sta;
	int ret = -EOPNOTSUPP;

	lockdep_assert_wiphy(key->local->hw.wiphy);
	if (key->flags & KEY_FLAG_TAINTED) {
		/* If we get here, it's during resume and the key is tainted
		 * so shouldn't be used/programmed any more. */
		return -EINVAL;
	}
	if (!key->local->ops->set_key)
		goto out_unsupported;
	if (sta && !sta->uploaded)
		goto out_unsupported;
	if (sdata->vif.type == NL80211_IFTYPE_MONITOR)
		goto out_unsupported;
	/* The driver knows nothing of AP VLANs: a VLAN's group keys stay
	 * in software (its pairwise keys belong to stations the driver
	 * knows, on the AP's vif). */
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN &&
	    !(key->conf.flags & IEEE80211_KEY_FLAG_PAIRWISE)) {
		ret = 1;
		goto out_unsupported;
	}
	if (!(get_bss_sdata(sdata)->flags & IEEE80211_SDATA_IN_DRIVER))
		goto out_unsupported;

	ret = drv_set_key(key->local, SET_KEY, sdata,
			  sta ? &sta->sta : NULL, &key->conf);
	if (!ret) {
		key->flags |= KEY_FLAG_UPLOADED_TO_HARDWARE;
		if (!(key->conf.flags & (IEEE80211_KEY_FLAG_GENERATE_MMIC |
					 IEEE80211_KEY_FLAG_PUT_MIC_SPACE |
					 IEEE80211_KEY_FLAG_RESERVE_TAILROOM)))
			n80211_tailroom_need_add(sdata, -1);
		WARN_ON((key->conf.flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE) &&
			(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_IV));
		WARN_ON((key->conf.flags & IEEE80211_KEY_FLAG_PUT_MIC_SPACE) &&
			(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_MMIC));
		return 0;
	}
	if (ret != -ENOSPC && ret != -EOPNOTSUPP && ret != 1) {
		static const u8 bcast[ETH_ALEN] = {
			0xff, 0xff, 0xff, 0xff, 0xff, 0xff
		};

		/* (a group key: the broadcast address) */
		sdata_err(sdata,
			  "failed to set key (%d, %pM) to hardware (%d)\n",
			  key->conf.keyidx, sta ? sta->sta.addr : bcast, ret);
	}

out_unsupported:
	if (key->flags & KEY_FLAG_CIPHER_SCHEME_HW)
		return -EINVAL; /* no software path for this cipher */
	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
	case WLAN_CIPHER_SUITE_TKIP:
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		/* all of these we can do in software - if driver can */
		if (ret == 1)
			return 0;
		if (ieee80211_hw_check(&key->local->hw, SW_CRYPTO_CONTROL))
			return -EINVAL;
		return 0;
	default:
		return -EINVAL;
	}
}

static void ieee80211_key_disable_hw_accel(struct ieee80211_key *key)
{
	struct ieee80211_sub_if_data *sdata;
	struct sta_info *sta;
	int ret;

	might_sleep();
	if (!key || !key->local->ops->set_key)
		return;
	if (!(key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE))
		return;
	sta = key->sta;
	sdata = key->sdata;
	lockdep_assert_wiphy(key->local->hw.wiphy);
	if (!(key->conf.flags & (IEEE80211_KEY_FLAG_GENERATE_MMIC |
				 IEEE80211_KEY_FLAG_PUT_MIC_SPACE |
				 IEEE80211_KEY_FLAG_RESERVE_TAILROOM)))
		n80211_tailroom_need_add(sdata, 1);
	ret = drv_set_key(key->local, DISABLE_KEY, sdata,
			  sta ? &sta->sta : NULL, &key->conf);
	if (ret)
		sdata_err(sdata,
			  "failed to remove key (%d, %pM) from hardware (%d)\n",
			  key->conf.keyidx, sta ? sta->sta.addr : NULL, ret);
	key->flags &= ~KEY_FLAG_UPLOADED_TO_HARDWARE;
}

/* ---- defaults ---- */

static void __ieee80211_set_default_key(struct ieee80211_link_data *link,
					int idx, bool uni, bool multi)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	struct ieee80211_key *key = NULL;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (idx >= 0 && idx < NUM_DEFAULT_KEYS) {
		key = rcu_dereference_protected(sdata->keys[idx], 1);
		if (!key)
			key = rcu_dereference_protected(link->gtk[idx], 1);
	}
	if (uni) {
		rcu_assign_pointer(sdata->default_unicast_key, key);
		if (sdata->local->ops->set_default_unicast_key &&
		    (sdata->flags & IEEE80211_SDATA_IN_DRIVER))
			sdata->local->ops->set_default_unicast_key(&sdata->local->hw,
								   &sdata->vif,
								   idx);
	}
	if (multi)
		rcu_assign_pointer(link->default_multicast_key, key);
	ieee80211_check_fast_xmit_iface(sdata);
}

void ieee80211_set_default_key(struct ieee80211_link_data *link, int idx,
			       bool uni, bool multi)
{
	__ieee80211_set_default_key(link, idx, uni, multi);
}

void ieee80211_set_default_mgmt_key(struct ieee80211_link_data *link, int idx)
{
	struct ieee80211_key *key = NULL;

	lockdep_assert_wiphy(link->sdata->local->hw.wiphy);
	if (idx >= NUM_DEFAULT_KEYS &&
	    idx < NUM_DEFAULT_KEYS + NUM_DEFAULT_MGMT_KEYS)
		key = rcu_dereference_protected(link->gtk[idx], 1);
	rcu_assign_pointer(link->default_mgmt_key, key);
}

void ieee80211_set_default_beacon_key(struct ieee80211_link_data *link,
				      int idx)
{
	struct ieee80211_key *key = NULL;

	lockdep_assert_wiphy(link->sdata->local->hw.wiphy);
	if (idx >= NUM_DEFAULT_KEYS + NUM_DEFAULT_MGMT_KEYS &&
	    idx < N80211_NUM_GROUP_KEYS)
		key = rcu_dereference_protected(link->gtk[idx], 1);
	rcu_assign_pointer(link->default_beacon_key, key);
}

/* ---- linking ---- */

static void ieee80211_key_replace(struct ieee80211_sub_if_data *sdata,
				  struct ieee80211_link_data *link,
				  struct sta_info *sta, bool pairwise,
				  struct ieee80211_key *old,
				  struct ieee80211_key *new)
{
	int idx = new ? new->conf.keyidx : old->conf.keyidx;
	bool defunikey, defmultikey, defmgmtkey, defbeaconkey;
	bool is_wep;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (new) {
		list_add_tail_rcu(&new->list, &sdata->key_list);
	}
	if (sta && pairwise) {
		struct ieee80211_key *cur;

		cur = rcu_dereference_protected(sta->ptk[sta->ptk_idx], 1);
		rcu_assign_pointer(sta->ptk[idx], new);
		/* the new key becomes the TX key unless it is installed for
		 * reception only (extended key ID, NL80211_KEY_NO_TX) */
		if (new && !(new->conf.flags & IEEE80211_KEY_FLAG_NO_AUTO_TX) &&
		    !(new->flags & KEY_FLAG_RX_ONLY))
			sta->ptk_idx = (u8)idx;
		else if (!new && cur == old)
			sta->ptk_idx = INVALID_PTK_KEYIDX_INTERNAL;
		if (new) {
			set_sta_flag(sta, WLAN_STA_USES_ENCRYPTION);
			ieee80211_check_fast_xmit(sta);
		} else {
			ieee80211_check_fast_xmit(sta);
		}
	} else if (sta) {
		rcu_assign_pointer(sta->gtk[idx], new);
	} else {
		is_wep = (new ? new->conf.cipher : old->conf.cipher) ==
				 WLAN_CIPHER_SUITE_WEP40 ||
			 (new ? new->conf.cipher : old->conf.cipher) ==
				 WLAN_CIPHER_SUITE_WEP104;
		defunikey = old && old == rcu_dereference_protected(
					       sdata->default_unicast_key, 1);
		defmultikey = old && old == rcu_dereference_protected(
						 link->default_multicast_key, 1);
		defmgmtkey = old && old == rcu_dereference_protected(
						link->default_mgmt_key, 1);
		defbeaconkey = old && old == rcu_dereference_protected(
						  link->default_beacon_key, 1);
		if (defunikey && !new)
			__ieee80211_set_default_key(link, -1, true, false);
		if (defmultikey && !new)
			__ieee80211_set_default_key(link, -1, false, true);
		if (defmgmtkey && !new)
			ieee80211_set_default_mgmt_key(link, -1);
		if (defbeaconkey && !new)
			ieee80211_set_default_beacon_key(link, -1);
		if (is_wep)
			rcu_assign_pointer(sdata->keys[idx], new);
		else
			rcu_assign_pointer(link->gtk[idx], new);
		if (defunikey && new)
			__ieee80211_set_default_key(link, new->conf.keyidx,
						    true, false);
		if (defmultikey && new)
			__ieee80211_set_default_key(link, new->conf.keyidx,
						    false, true);
		if (defmgmtkey && new)
			ieee80211_set_default_mgmt_key(link, new->conf.keyidx);
		if (defbeaconkey && new)
			ieee80211_set_default_beacon_key(link,
							 new->conf.keyidx);
	}
	if (old)
		list_del_rcu(&old->list);
}

static void __ieee80211_key_destroy(struct ieee80211_key *key,
				    bool delay_tailroom)
{
	if (!key)
		return;
	(void)delay_tailroom;
	if (key->local) {
		struct ieee80211_sub_if_data *sdata = key->sdata;

		ieee80211_key_disable_hw_accel(key);
		if (!(key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE) && sdata)
			n80211_tailroom_need_add(sdata, -1);
	}
	ieee80211_key_free_common(key);
}

static void ieee80211_key_destroy(struct ieee80211_key *key,
				  bool delay_tailroom)
{
	if (!key)
		return;
	/* Synchronize so the TX and RX paths no longer use the key
	 * (they found it through RCU) */
	synchronize_net();
	__ieee80211_key_destroy(key, delay_tailroom);
}

int ieee80211_key_link(struct ieee80211_key *key,
		       struct ieee80211_link_data *link,
		       struct sta_info *sta)
{
	struct ieee80211_sub_if_data *sdata = link->sdata;
	static atomic_t key_color = ATOMIC_INIT(0);
	struct ieee80211_key *old_key = NULL;
	int idx = key->conf.keyidx;
	bool pairwise = key->conf.flags & IEEE80211_KEY_FLAG_PAIRWISE;
	bool delay_tailroom = sdata->vif.type == NL80211_IFTYPE_STATION;
	int ret;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	if (sta && pairwise) {
		struct ieee80211_key *alt_key;

		if (idx >= NUM_DEFAULT_KEYS) {
			ret = -EINVAL;
			goto out;
		}
		old_key = rcu_dereference_protected(sta->ptk[idx], 1);
		alt_key = rcu_dereference_protected(sta->ptk[idx ^ 1], 1);
		/* The rekey code assumes that the old and new key are using
		 * the same cipher. Enforce the assumption for pairwise keys. */
		if ((alt_key && alt_key->conf.cipher != key->conf.cipher) ||
		    (old_key && old_key->conf.cipher != key->conf.cipher)) {
			ret = -EOPNOTSUPP;
			goto out;
		}
	} else if (sta) {
		old_key = rcu_dereference_protected(sta->gtk[idx], 1);
	} else {
		if (key->conf.cipher == WLAN_CIPHER_SUITE_WEP40 ||
		    key->conf.cipher == WLAN_CIPHER_SUITE_WEP104) {
			if (idx >= NUM_DEFAULT_KEYS) {
				ret = -EINVAL;
				goto out;
			}
			old_key = rcu_dereference_protected(sdata->keys[idx], 1);
		} else {
			old_key = rcu_dereference_protected(link->gtk[idx], 1);
		}
	}

	/* Non-pairwise keys must also not switch the cipher on rekey */
	if (!pairwise) {
		if (old_key && old_key->conf.cipher != key->conf.cipher) {
			ret = -EOPNOTSUPP;
			goto out;
		}
	}

	/* Silently accept key re-installation without really installing
	 * the new version of the key to avoid nonce reuse or replay issues
	 * (key reinstallation attacks). */
	if (old_key && old_key->conf.keylen == key->conf.keylen &&
	    !crypto_memneq(old_key->conf.key, key->conf.key,
			   key->conf.keylen)) {
		ieee80211_key_free_unused(key);
		return -EALREADY;
	}

	key->local = sdata->local;
	key->sdata = sdata;
	key->sta = sta;
	key->color = (unsigned int)atomic_inc_return(&key_color);
	/* software path until the hardware takes it */
	n80211_tailroom_need_add(sdata, 1);

	ret = ieee80211_key_enable_hw_accel(key);
	if (ret) {
		n80211_tailroom_need_add(sdata, -1);
		key->local = NULL;
		key->sdata = NULL;
		key->sta = NULL;
		goto out;
	}
	ieee80211_key_replace(sdata, link, sta, pairwise, old_key, key);
	if (old_key)
		ieee80211_key_destroy(old_key, delay_tailroom);
	return 0;

out:
	ieee80211_key_free_unused(key);
	return ret;
}

int ieee80211_set_tx_key(struct ieee80211_key *key)
{
	struct sta_info *sta = key->sta;

	lockdep_assert_wiphy(key->local->hw.wiphy);
	if (!sta)
		return -EINVAL;
	key->flags &= ~KEY_FLAG_RX_ONLY;
	key->conf.flags &= ~IEEE80211_KEY_FLAG_NO_AUTO_TX;
	sta->ptk_idx = (u8)key->conf.keyidx;
	ieee80211_check_fast_xmit(sta);
	return 0;
}

void ieee80211_key_free(struct ieee80211_key *key, bool delay_tailroom)
{
	if (!key)
		return;
	/* Replace key with nothingness if it was ever used. */
	if (key->sdata)
		ieee80211_key_replace(key->sdata, &key->sdata->deflink,
				      key->sta,
				      key->conf.flags & IEEE80211_KEY_FLAG_PAIRWISE,
				      key, NULL);
	ieee80211_key_destroy(key, delay_tailroom);
}

void ieee80211_enable_keys(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_key *key;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	sdata->crypto_tx_tailroom_needed_cnt = 0;
	sdata->crypto_tx_tailroom_pending_dec = 0;
	if (sdata->vif.type == NL80211_IFTYPE_AP) {
		struct ieee80211_sub_if_data *vlan;

		list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list) {
			vlan->crypto_tx_tailroom_needed_cnt = 0;
			vlan->crypto_tx_tailroom_pending_dec = 0;
		}
	}
	list_for_each_entry(key, &sdata->key_list, list) {
		n80211_tailroom_need_add(sdata, 1);
		ieee80211_key_enable_hw_accel(key);
	}
}

void ieee80211_reenable_keys(struct ieee80211_sub_if_data *sdata)
{
	ieee80211_enable_keys(sdata);
}

void ieee80211_disable_keys(struct ieee80211_sub_if_data *sdata)
{
	struct ieee80211_key *key;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	list_for_each_entry(key, &sdata->key_list, list)
		ieee80211_key_disable_hw_accel(key);
}

static void n80211_free_keys_iface(struct ieee80211_sub_if_data *sdata,
				   struct list_head *keys)
{
	struct ieee80211_key *key, *tmp;

	list_for_each_entry_safe(key, tmp, &sdata->key_list, list) {
		if (key->sta)
			continue; /* the station's own (removed with it) */
		ieee80211_key_replace(key->sdata, &sdata->deflink, NULL,
				      false, key, NULL);
		list_add_tail(&key->list, keys);
	}
}

void ieee80211_free_keys(struct ieee80211_sub_if_data *sdata,
			 bool force_synchronize)
{
	struct ieee80211_key *key, *tmp;
	LIST_HEAD(keys);

	(void)force_synchronize;
	lockdep_assert_wiphy(sdata->local->hw.wiphy);
	n80211_free_keys_iface(sdata, &keys);
	/* an AP's keys go with those of its VLANs */
	if (sdata->vif.type == NL80211_IFTYPE_AP) {
		struct ieee80211_sub_if_data *vlan;

		list_for_each_entry(vlan, &sdata->u.ap.vlans, u.vlan.list)
			n80211_free_keys_iface(vlan, &keys);
	}
	if (!list_empty(&keys))
		synchronize_net();
	list_for_each_entry_safe(key, tmp, &keys, list) {
		list_del(&key->list);
		__ieee80211_key_destroy(key, false);
	}
	WARN_ON_ONCE(sdata->crypto_tx_tailroom_needed_cnt < 0);
}

void ieee80211_free_sta_keys(struct ieee80211_local *local,
			     struct sta_info *sta)
{
	struct ieee80211_key *key;
	int i;

	lockdep_assert_wiphy(local->hw.wiphy);
	for (i = 0; i < (int)ARRAY_SIZE(sta->gtk); i++) {
		key = rcu_dereference_protected(sta->gtk[i], 1);
		if (!key)
			continue;
		ieee80211_key_replace(key->sdata, &key->sdata->deflink, key->sta,
				      false, key, NULL);
		__ieee80211_key_destroy(key, false);
	}
	for (i = 0; i < NUM_DEFAULT_KEYS; i++) {
		key = rcu_dereference_protected(sta->ptk[i], 1);
		if (!key)
			continue;
		ieee80211_key_replace(key->sdata, &key->sdata->deflink, key->sta,
				      true, key, NULL);
		__ieee80211_key_destroy(key, false);
	}
}

void ieee80211_remove_link_keys(struct ieee80211_link_data *link,
				struct list_head *keys)
{
	(void)link;
	(void)keys; /* MLO is not supported */
}

int ieee80211_key_switch_links(struct ieee80211_sub_if_data *sdata,
			       unsigned long del_links_mask,
			       unsigned long add_links_mask)
{
	(void)sdata;
	(void)del_links_mask;
	(void)add_links_mask;
	return 0; /* MLO is not supported */
}

void ieee80211_delayed_tailroom_dec(struct ieee80211_sub_if_data *sdata)
{
	(void)sdata;
}

/* The current sequence counter of a key for nl80211 GET_KEY. */
void ieee80211_key_get_seq(struct ieee80211_key *key, struct key_params *p,
			   u8 *seq)
{
	struct ieee80211_key_seq kseq = {};
	u64 pn64;

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		pn64 = atomic64_read(&key->conf.tx_pn);
		kseq.tkip.iv32 = TKIP_PN_TO_IV32(pn64);
		kseq.tkip.iv16 = TKIP_PN_TO_IV16(pn64);
		if (key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE &&
		    !(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_IV))
			drv_get_key_seq(key->local, key, &kseq);
		seq[0] = kseq.tkip.iv16 & 0xff;
		seq[1] = (kseq.tkip.iv16 >> 8) & 0xff;
		seq[2] = kseq.tkip.iv32 & 0xff;
		seq[3] = (kseq.tkip.iv32 >> 8) & 0xff;
		seq[4] = (kseq.tkip.iv32 >> 16) & 0xff;
		seq[5] = (kseq.tkip.iv32 >> 24) & 0xff;
		p->seq = seq;
		p->seq_len = 6;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		pn64 = atomic64_read(&key->conf.tx_pn);
		kseq.ccmp.pn[5] = (u8)pn64;
		kseq.ccmp.pn[4] = (u8)(pn64 >> 8);
		kseq.ccmp.pn[3] = (u8)(pn64 >> 16);
		kseq.ccmp.pn[2] = (u8)(pn64 >> 24);
		kseq.ccmp.pn[1] = (u8)(pn64 >> 32);
		kseq.ccmp.pn[0] = (u8)(pn64 >> 40);
		if (key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE &&
		    !(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_IV))
			drv_get_key_seq(key->local, key, &kseq);
		for (int i = 0; i < 6; i++)
			seq[i] = kseq.ccmp.pn[5 - i];
		p->seq = seq;
		p->seq_len = 6;
		break;
	default:
		if (!(key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE))
			break;
		if (WARN_ON(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_IV))
			break;
		drv_get_key_seq(key->local, key, &kseq);
		if (kseq.hw.seq_len > IEEE80211_MAX_PN_LEN)
			break;
		memcpy(seq, kseq.hw.seq, kseq.hw.seq_len);
		p->seq = seq;
		p->seq_len = kseq.hw.seq_len;
		break;
	}
}

/* ===========================================================================
 * Interface for drivers
 * ======================================================================== */

static void ieee80211_key_iter(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif,
			       struct ieee80211_key *key,
			       void (*iter)(struct ieee80211_hw *hw,
					    struct ieee80211_vif *vif,
					    struct ieee80211_sta *sta,
					    struct ieee80211_key_conf *key,
					    void *data),
			       void *iter_data)
{
	/* skip keys of station in removal process */
	if (key->sta && key->sta->removed)
		return;
	if (!(key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE))
		return;
	iter(hw, vif, key->sta ? &key->sta->sta : NULL, &key->conf, iter_data);
}

void ieee80211_iter_keys(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 void (*iter)(struct ieee80211_hw *hw,
				      struct ieee80211_vif *vif,
				      struct ieee80211_sta *sta,
				      struct ieee80211_key_conf *key,
				      void *data),
			 void *iter_data)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_key *key, *tmp;
	struct ieee80211_sub_if_data *sdata;

	lockdep_assert_wiphy(hw->wiphy);
	if (vif) {
		sdata = vif_to_sdata(vif);
		list_for_each_entry_safe(key, tmp, &sdata->key_list, list)
			ieee80211_key_iter(hw, &sdata->vif, key, iter,
					   iter_data);
	} else {
		/* (a key of an AP VLAN's station is the driver's on the
		 * AP's vif, where drv_set_key put it) */
		list_for_each_entry(sdata, &local->interfaces, list)
			list_for_each_entry_safe(key, tmp, &sdata->key_list,
						 list)
				ieee80211_key_iter(hw, &get_bss_sdata(sdata)->vif,
						   key, iter, iter_data);
	}
}
EXPORT_SYMBOL(ieee80211_iter_keys);

void ieee80211_iter_keys_rcu(struct ieee80211_hw *hw,
			     struct ieee80211_vif *vif,
			     void (*iter)(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif,
					  struct ieee80211_sta *sta,
					  struct ieee80211_key_conf *key,
					  void *data),
			     void *iter_data)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_key *key;

	if (vif) {
		sdata = vif_to_sdata(vif);
		list_for_each_entry_rcu(key, &sdata->key_list, list)
			ieee80211_key_iter(hw, &sdata->vif, key, iter,
					   iter_data);
	} else {
		list_for_each_entry_rcu(sdata, &local->interfaces, list)
			list_for_each_entry_rcu(key, &sdata->key_list, list)
				ieee80211_key_iter(hw, &get_bss_sdata(sdata)->vif,
						   key, iter, iter_data);
	}
}
EXPORT_SYMBOL(ieee80211_iter_keys_rcu);

void ieee80211_get_key_rx_seq(struct ieee80211_key_conf *keyconf,
			      int tid, struct ieee80211_key_seq *seq)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);
	const u8 *pn;

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		if (WARN_ON(tid < 0 || tid >= IEEE80211_NUM_TIDS))
			return;
		seq->tkip.iv32 = key->u.tkip.rx[tid].iv32;
		seq->tkip.iv16 = key->u.tkip.rx[tid].iv16;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (WARN_ON(tid < -1 || tid >= IEEE80211_NUM_TIDS))
			return;
		pn = n80211_key_rx_pn(key, tid < 0 ? NUM_RX_DATA_QUEUES : tid);
		memcpy(seq->ccmp.pn, pn, IEEE80211_CCMP_PN_LEN);
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		if (WARN_ON(tid != 0))
			return;
		pn = n80211_key_rx_pn(key, 0);
		memcpy(seq->aes_cmac.pn, pn, IEEE80211_CMAC_PN_LEN);
		break;
	default:
		WARN_ON(1);
		break;
	}
}
EXPORT_SYMBOL(ieee80211_get_key_rx_seq);

void ieee80211_set_key_rx_seq(struct ieee80211_key_conf *keyconf,
			      int tid, struct ieee80211_key_seq *seq)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);
	u8 *pn;

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		if (WARN_ON(tid < 0 || tid >= IEEE80211_NUM_TIDS))
			return;
		key->u.tkip.rx[tid].iv32 = seq->tkip.iv32;
		key->u.tkip.rx[tid].iv16 = seq->tkip.iv16;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (WARN_ON(tid < -1 || tid >= IEEE80211_NUM_TIDS))
			return;
		pn = n80211_key_rx_pn(key, tid < 0 ? NUM_RX_DATA_QUEUES : tid);
		memcpy(pn, seq->ccmp.pn, IEEE80211_CCMP_PN_LEN);
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		if (WARN_ON(tid != 0))
			return;
		pn = n80211_key_rx_pn(key, 0);
		memcpy(pn, seq->aes_cmac.pn, IEEE80211_CMAC_PN_LEN);
		break;
	default:
		WARN_ON(1);
		break;
	}
}
EXPORT_SYMBOL_GPL(ieee80211_set_key_rx_seq);

void ieee80211_key_mic_failure(struct ieee80211_key_conf *keyconf)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		key->u.aes_cmac.icverrors++;
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		key->u.aes_gmac.icverrors++;
		break;
	default:
		/* ignore the others for now, MIC errors aren't counted */
		break;
	}
}
EXPORT_SYMBOL_GPL(ieee80211_key_mic_failure);

void ieee80211_key_replay(struct ieee80211_key_conf *keyconf)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);

	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		key->u.ccmp.replays++;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
		key->u.aes_cmac.replays++;
		break;
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		key->u.aes_gmac.replays++;
		break;
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		key->u.gcmp.replays++;
		break;
	}
}
EXPORT_SYMBOL_GPL(ieee80211_key_replay);

void ieee80211_gtk_rekey_notify(struct ieee80211_vif *vif, const u8 *bssid,
				const u8 *replay_ctr, gfp_t gfp)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);

	cfg80211_gtk_rekey_notify(sdata->dev, bssid, replay_ctr, gfp);
}
EXPORT_SYMBOL_GPL(ieee80211_gtk_rekey_notify);

struct ieee80211_key_conf *
ieee80211_gtk_rekey_add(struct ieee80211_vif *vif, u8 idx, u8 *key_data,
			u8 key_len, int link_id)
{
	struct ieee80211_sub_if_data *sdata = vif_to_sdata(vif);
	struct ieee80211_local *local = sdata->local;
	struct ieee80211_key *prev_key;
	struct ieee80211_key *key;
	int err;

	if (WARN_ON(link_id > 0))
		return ERR_PTR(-EINVAL); /* MLO is not supported */
	lockdep_assert_wiphy(local->hw.wiphy);
	if (WARN_ON(vif->type != NL80211_IFTYPE_STATION))
		return ERR_PTR(-EINVAL);
	if (WARN_ON(idx >= NUM_DEFAULT_KEYS + NUM_DEFAULT_MGMT_KEYS))
		return ERR_PTR(-EINVAL);

	prev_key = rcu_dereference_protected(sdata->deflink.gtk[idx], 1);
	if (!prev_key)
		return ERR_PTR(-EINVAL);
	key = ieee80211_key_alloc(prev_key->conf.cipher, idx, key_len,
				  key_data, 0, NULL);
	if (IS_ERR(key))
		return ERR_CAST(key);
	/* the driver created it: it is in the hardware already */
	key->conf.flags |= prev_key->conf.flags &
			   (IEEE80211_KEY_FLAG_RX_MGMT |
			    IEEE80211_KEY_FLAG_SPP_AMSDU);
	/* a group key belongs to its link */
	key->conf.link_id = (int)sdata->deflink.link_id;
	err = ieee80211_key_link(key, &sdata->deflink, NULL);
	if (err)
		return ERR_PTR(err);
	return &key->conf;
}
EXPORT_SYMBOL_GPL(ieee80211_gtk_rekey_add);

/* ---- TKIP helpers (the per-key state is here, the arithmetic in
 * kernel/crypto) ---- */

static void n80211_tkip_p1k(struct ieee80211_key *key, struct tkip_ctx *ctx,
			    const u8 *ta, u32 iv32)
{
	if (ctx->initialized && ctx->p1k_iv32 == iv32)
		return;
	crypto_tkip_phase1(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
			   ta, iv32, ctx->p1k);
	ctx->p1k_iv32 = iv32;
	ctx->initialized = true;
}

void ieee80211_get_tkip_p1k_iv(struct ieee80211_key_conf *keyconf,
			       u32 iv32, u16 *p1k)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);
	const u8 *ta = key->sdata->vif.addr;
	unsigned long flags;

	spin_lock_irqsave(&key->u.tkip.txlock, flags);
	n80211_tkip_p1k(key, &key->u.tkip.tx, ta, iv32);
	memcpy(p1k, key->u.tkip.tx.p1k, sizeof(u16) * 5);
	spin_unlock_irqrestore(&key->u.tkip.txlock, flags);
}
EXPORT_SYMBOL(ieee80211_get_tkip_p1k_iv);

void ieee80211_get_tkip_rx_p1k(struct ieee80211_key_conf *keyconf,
			       const u8 *ta, u32 iv32, u16 *p1k)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);
	struct tkip_ctx ctx = {};

	n80211_tkip_p1k(key, &ctx, ta, iv32);
	memcpy(p1k, ctx.p1k, sizeof(u16) * 5);
	crypto_wipe(&ctx, sizeof(ctx));
}
EXPORT_SYMBOL(ieee80211_get_tkip_rx_p1k);

void ieee80211_get_tkip_p2k(struct ieee80211_key_conf *keyconf,
			    struct sk_buff *skb, u8 *p2k)
{
	struct ieee80211_key *key = key_conf_to_key(keyconf);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	const u8 *data;
	u32 iv32;
	u16 iv16;
	unsigned long flags;

	if (WARN_ON(skb->len < hdrlen + IEEE80211_TKIP_IV_LEN))
		return;
	data = (u8 *)hdr + hdrlen;
	iv16 = (u16)(data[2] | (data[0] << 8));
	iv32 = get_unaligned_le32(&data[4]);
	spin_lock_irqsave(&key->u.tkip.txlock, flags);
	n80211_tkip_p1k(key, &key->u.tkip.tx, hdr->addr2, iv32);
	crypto_tkip_phase2(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
			   key->u.tkip.tx.p1k, iv16, p2k);
	spin_unlock_irqrestore(&key->u.tkip.txlock, flags);
}
EXPORT_SYMBOL(ieee80211_get_tkip_p2k);

void ieee80211_tkip_add_iv_internal(u8 *pos, struct ieee80211_key_conf *kc,
				    u64 pn)
{
	u16 iv16 = TKIP_PN_TO_IV16(pn);
	u32 iv32 = TKIP_PN_TO_IV32(pn);

	pos[0] = (u8)(iv16 >> 8);
	pos[1] = (u8)(((iv16 >> 8) | 0x20) & 0x7f);
	pos[2] = (u8)iv16;
	pos[3] = (u8)((kc->keyidx << 6) | (1 << 5) /* Ext IV */);
	put_unaligned_le32(iv32, &pos[4]);
}

u8 *ieee80211_tkip_add_iv(u8 *pos, struct ieee80211_key_conf *keyconf, u64 pn)
{
	ieee80211_tkip_add_iv_internal(pos, keyconf, pn);
	return pos + IEEE80211_TKIP_IV_LEN;
}
EXPORT_SYMBOL_GPL(ieee80211_tkip_add_iv);

bool n80211_key_is_bip(const struct ieee80211_key *key)
{
	return n80211_cipher_is_bip(key->conf.cipher);
}
