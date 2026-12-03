/* LikeOS net80211 -- software encryption and decryption of frames, and
 * the per-key packet number (replay) state: WEP, TKIP (with the Michael
 * MIC, countermeasure reports and the phase-1 cache), CCMP-128/256,
 * GCMP-128/256 and the management frame integrity ciphers BIP-CMAC-128/
 * 256 and BIP-GMAC-128/256.  The cipher arithmetic is in kernel/crypto
 * (in place, no allocation); here are the frame layouts, the IV/PN and
 * the checks.
 *
 * Receive: a frame the hardware decrypted (RX_FLAG_DECRYPTED) still gets
 * its PN checked unless the driver did that (RX_FLAG_PN_VALIDATED), and
 * the IV/MIC fields stripped unless the hardware did.  Replay state is
 * per key and per TID (the receive path of one station is serialized).
 * Transmit: with a key in the hardware, only what the driver asks for
 * is done here (IV generation, IV/MIC room); else everything.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* ===========================================================================
 * Helpers
 * ======================================================================== */

static inline u64 n80211_pn48_from_iv(const u8 *iv)
{
	/* CCMP/GCMP header: PN0 PN1 rsvd keyid PN2 PN3 PN4 PN5 */
	return (u64)iv[0] | (u64)iv[1] << 8 | (u64)iv[4] << 16 |
	       (u64)iv[5] << 24 | (u64)iv[6] << 32 | (u64)iv[7] << 40;
}

static inline void n80211_pn48_to_be(u64 pn, u8 *out)
{
	for (int i = 5; i >= 0; i--) {
		out[i] = (u8)pn;
		pn >>= 8;
	}
}

static inline u64 n80211_be_to_pn48(const u8 *in)
{
	u64 pn = 0;

	for (int i = 0; i < 6; i++)
		pn = pn << 8 | in[i];
	return pn;
}

static void n80211_ccmp_hdr(u8 *iv, u64 pn, int key_id)
{
	iv[0] = (u8)pn;
	iv[1] = (u8)(pn >> 8);
	iv[2] = 0;
	iv[3] = (u8)(0x20 | (key_id << 6));
	iv[4] = (u8)(pn >> 16);
	iv[5] = (u8)(pn >> 24);
	iv[6] = (u8)(pn >> 32);
	iv[7] = (u8)(pn >> 40);
}

/* Make room for the IV after the 802.11 header (moves the header). */
static u8 *n80211_push_iv(sk_buff_t *skb, unsigned int hdrlen,
			  unsigned int iv_len)
{
	u8 *pos;

	if (skb_headroom(skb) < iv_len)
		return NULL;
	pos = skb_push(skb, iv_len);
	memmove(pos, pos + iv_len, hdrlen);
	return pos + hdrlen;
}

/* Remove the IV after the header (moves the header). */
static void n80211_pull_iv(sk_buff_t *skb, unsigned int hdrlen,
			   unsigned int iv_len)
{
	memmove(skb->data + iv_len, skb->data, hdrlen);
	skb_pull(skb, iv_len);
}

static bool n80211_spp_amsdu(struct ieee80211_key *key)
{
	return key->conf.flags & IEEE80211_KEY_FLAG_SPP_AMSDU;
}

/* ===========================================================================
 * Transmit
 * ======================================================================== */

static int n80211_wep_encrypt(struct ieee80211_key *key, sk_buff_t *skb,
			      struct ieee80211_tx_info *info)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	u8 rc4key[3 + WLAN_KEY_LEN_WEP104];
	u8 *iv;
	u32 v;

	if (info->control.hw_key &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_GENERATE_IV) &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE))
		return 0;
	if (skb->len < hdrlen)
		return -EINVAL;
	iv = n80211_push_iv(skb, hdrlen, IEEE80211_WEP_IV_LEN);
	if (!iv)
		return -ENOMEM;
	if (info->control.hw_key &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_GENERATE_IV))
		return 0;
	/* skip weak IVs (Fluhrer, Mantin, Shamir) */
	do {
		v = ++key->u.wep.iv & 0xffffff;
	} while (((v & 0xff00) == 0xff00) && ((v >> 16) >= 3) &&
		 ((v >> 16) < 3u + key->conf.keylen));
	iv[0] = (u8)(v >> 16);
	iv[1] = (u8)(v >> 8);
	iv[2] = (u8)v;
	iv[3] = (u8)(key->conf.keyidx << 6);
	if (info->control.hw_key)
		return 0;
	if (skb_tailroom(skb) < IEEE80211_WEP_ICV_LEN)
		return -ENOMEM;
	memcpy(rc4key, iv, 3);
	memcpy(rc4key + 3, key->conf.key, key->conf.keylen);
	{
		u8 *data = iv + IEEE80211_WEP_IV_LEN;
		size_t len = skb->tail - data;

		skb_put(skb, IEEE80211_WEP_ICV_LEN);
		crypto_wep_encrypt(rc4key, 3 + key->conf.keylen, data, len);
	}
	crypto_wipe(rc4key, sizeof(rc4key));
	return 0;
}

int ieee80211_wep_init_iv(struct ieee80211_key *key, u8 *iv)
{
	u32 v = ++key->u.wep.iv & 0xffffff;

	iv[0] = (u8)(v >> 16);
	iv[1] = (u8)(v >> 8);
	iv[2] = (u8)v;
	iv[3] = (u8)(key->conf.keyidx << 6);
	return 0;
}

static int n80211_tkip_encrypt(struct ieee80211_key *key, sk_buff_t *skb,
			       struct ieee80211_tx_info *info)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	u8 rc4key[CRYPTO_TKIP_RC4KEY_LEN];
	unsigned long flags;
	u64 pn;
	u8 *pos;

	if (info->control.hw_key &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_GENERATE_IV) &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE))
		return 0;
	if (skb->len < hdrlen)
		return -EINVAL;
	if (!info->control.hw_key &&
	    skb_tailroom(skb) < IEEE80211_TKIP_ICV_LEN)
		return -ENOMEM;
	pos = n80211_push_iv(skb, hdrlen, IEEE80211_TKIP_IV_LEN);
	if (!pos)
		return -ENOMEM;
	/* the IV room is all a PUT_IV_SPACE key wants */
	if (info->control.hw_key &&
	    (info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE))
		return 0;
	pn = (u64)atomic64_inc_return(&key->conf.tx_pn);
	ieee80211_tkip_add_iv_internal(pos, &key->conf, pn);
	if (info->control.hw_key)
		return 0;

	hdr = (void *)skb->data;
	spin_lock_irqsave(&key->u.tkip.txlock, flags);
	if (!key->u.tkip.tx.initialized ||
	    key->u.tkip.tx.p1k_iv32 != TKIP_PN_TO_IV32(pn)) {
		crypto_tkip_phase1(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
				   hdr->addr2, TKIP_PN_TO_IV32(pn),
				   key->u.tkip.tx.p1k);
		key->u.tkip.tx.p1k_iv32 = TKIP_PN_TO_IV32(pn);
		key->u.tkip.tx.initialized = true;
	}
	crypto_tkip_phase2(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
			   key->u.tkip.tx.p1k, TKIP_PN_TO_IV16(pn), rc4key);
	spin_unlock_irqrestore(&key->u.tkip.txlock, flags);
	{
		u8 *data = pos + IEEE80211_TKIP_IV_LEN;
		size_t len = skb->tail - data;

		skb_put(skb, IEEE80211_TKIP_ICV_LEN);
		crypto_wep_encrypt(rc4key, sizeof(rc4key), data, len);
	}
	crypto_wipe(rc4key, sizeof(rc4key));
	return 0;
}

/* Michael MIC of an MSDU (before fragmentation). */
int ieee80211_tx_michael_mic_add(struct ieee80211_key *key, sk_buff_t *skb,
				 struct ieee80211_tx_info *info)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int hdrlen;
	u8 *mic;

	if (!ieee80211_is_data_present(hdr->frame_control))
		return 0;
	hdrlen = ieee80211_hdrlen(hdr->frame_control);
	if (skb->len < hdrlen)
		return -EINVAL;
	if (info->control.hw_key &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_GENERATE_MMIC) &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_MIC_SPACE))
		return 0; /* the hardware adds it */
	if (skb_tailroom(skb) < CRYPTO_MICHAEL_MIC_LEN)
		return -ENOMEM;
	mic = skb_put(skb, CRYPTO_MICHAEL_MIC_LEN);
	if (info->control.hw_key &&
	    (info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_MIC_SPACE)) {
		/* Zeroed MIC can help with debug */
		memset(mic, 0, CRYPTO_MICHAEL_MIC_LEN);
		return 0;
	}
	crypto_michael_frame(&key->conf.key[NL80211_TKIP_DATA_OFFSET_TX_MIC_KEY],
			     skb->data, skb->data + hdrlen,
			     skb->len - hdrlen - CRYPTO_MICHAEL_MIC_LEN, mic);
	return 0;
}

static int n80211_ccmp_gcmp_encrypt(struct ieee80211_key *key, sk_buff_t *skb,
				    struct ieee80211_tx_info *info, bool gcmp)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	unsigned int mic_len = key->conf.icv_len;
	u8 aad[CRYPTO80211_AAD_MAX];
	u8 nonce[CRYPTO_CCMP_NONCE_LEN];
	size_t aad_len;
	u8 *pos, *data;
	size_t len;
	u64 pn;

	if (info->control.hw_key &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_GENERATE_IV) &&
	    !(info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE) &&
	    !((info->control.hw_key->flags &
	       IEEE80211_KEY_FLAG_GENERATE_IV_MGMT) &&
	      ieee80211_is_mgmt(hdr->frame_control)))
		return 0; /* hardware does it all */
	if (skb->len < hdrlen)
		return -EINVAL;
	if (!info->control.hw_key && skb_tailroom(skb) < mic_len)
		return -ENOMEM;
	pos = n80211_push_iv(skb, hdrlen, IEEE80211_CCMP_HDR_LEN);
	if (!pos)
		return -ENOMEM;
	/* the room for the IV is all PUT_IV_SPACE wants */
	if (info->control.hw_key &&
	    (info->control.hw_key->flags & IEEE80211_KEY_FLAG_PUT_IV_SPACE))
		return 0;
	pn = (u64)atomic64_inc_return(&key->conf.tx_pn);
	n80211_ccmp_hdr(pos, pn, key->conf.keyidx);
	/* hwaccel - with software GENERATE_IV */
	if (info->control.hw_key)
		return 0;

	hdr = (void *)skb->data;
	data = pos + IEEE80211_CCMP_HDR_LEN;
	len = skb->tail - data;
	aad_len = crypto80211_ccmp_aad(skb->data, hdrlen, n80211_spp_amsdu(key),
				       aad);
	if (!aad_len)
		return -EINVAL;
	if (gcmp) {
		if (crypto80211_gcmp_nonce(skb->data, hdrlen, pn, nonce))
			return -EINVAL;
		return crypto_gcm_encrypt(&key->u.gcmp.tfm, nonce,
					  CRYPTO_GCMP_NONCE_LEN, aad, aad_len,
					  data, len, skb_put(skb, mic_len));
	}
	if (crypto80211_ccmp_nonce(skb->data, hdrlen, pn, nonce))
		return -EINVAL;
	return crypto_ccm_encrypt(&key->u.ccmp.tfm, nonce, CRYPTO_CCMP_NONCE_LEN,
				  aad, aad_len, data, len,
				  skb_put(skb, mic_len));
}

static int n80211_bip_encrypt(struct ieee80211_key *key, sk_buff_t *skb,
			      struct ieee80211_tx_info *info)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int mmie_len = key->conf.icv_len;
	unsigned int mic_len = mmie_len - 10; /* 8 or 16 */
	u8 aad[CRYPTO80211_BIP_AAD_LEN];
	u8 *mmie;
	u64 pn;

	if (info->control.hw_key &&
	    !(key->conf.flags & IEEE80211_KEY_FLAG_GENERATE_MMIE))
		return 0;
	if (skb->len < 24 || skb_tailroom(skb) < mmie_len)
		return -ENOMEM;
	mmie = skb_put(skb, mmie_len);
	mmie[0] = WLAN_EID_MMIE;
	mmie[1] = (u8)(mmie_len - 2);
	put_unaligned_le16(key->conf.keyidx, mmie + 2);
	pn = (u64)atomic64_inc_return(&key->conf.tx_pn);
	for (int i = 0; i < 6; i++)
		mmie[4 + i] = (u8)(pn >> (8 * i));
	memset(mmie + 10, 0, mic_len);
	if (info->control.hw_key)
		return 0; /* hardware computes the MIC */
	if (crypto80211_bip_aad(skb->data, 24, aad))
		return -EINVAL;
	{
		u8 mac[16];
		struct crypto_buf parts[2] = {
			{ aad, sizeof(aad) },
			{ skb->data + 24, skb->len - 24 },
		};

		(void)hdr;
		if (key->conf.cipher == WLAN_CIPHER_SUITE_AES_CMAC ||
		    key->conf.cipher == WLAN_CIPHER_SUITE_BIP_CMAC_256) {
			crypto_cmac(&key->u.aes_cmac.tfm, parts, 2, mac);
		} else {
			u8 nonce[CRYPTO_GCMP_NONCE_LEN];

			memcpy(nonce, ((struct ieee80211_hdr *)skb->data)->addr2,
			       ETH_ALEN);
			n80211_pn48_to_be(pn, nonce + ETH_ALEN);
			if (crypto_gmac(&key->u.aes_gmac.tfm, nonce,
					sizeof(nonce), parts, 2, mac))
				return -EINVAL;
		}
		memcpy(mmie + 10, mac, mic_len);
	}
	return 0;
}

int ieee80211_crypto_encrypt_skb(struct ieee80211_local *local,
				 struct ieee80211_key *key, sk_buff_t *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	(void)local;
	if (info->flags & IEEE80211_TX_INTFL_DONT_ENCRYPT)
		return 0;
	switch (key->conf.cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
		return n80211_wep_encrypt(key, skb, info);
	case WLAN_CIPHER_SUITE_TKIP:
		return n80211_tkip_encrypt(key, skb, info);
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		return n80211_ccmp_gcmp_encrypt(key, skb, info, false);
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		return n80211_ccmp_gcmp_encrypt(key, skb, info, true);
	case WLAN_CIPHER_SUITE_AES_CMAC:
	case WLAN_CIPHER_SUITE_BIP_CMAC_256:
	case WLAN_CIPHER_SUITE_BIP_GMAC_128:
	case WLAN_CIPHER_SUITE_BIP_GMAC_256:
		return n80211_bip_encrypt(key, skb, info);
	default:
		/* a hardware-only cipher: the driver does everything */
		return info->control.hw_key ? 0 : -EINVAL;
	}
}

/* ===========================================================================
 * Receive
 * ======================================================================== */

/* The PN of a CCMP/GCMP frame must be larger than the last one accepted
 * on its queue (equal is a replay, except for subframes of one A-MSDU the
 * driver split, RX_FLAG_ALLOW_SAME_PN). */
static bool n80211_pn_replay(const u8 *last_be, const u8 *pn_be,
			     struct ieee80211_rx_status *status)
{
	int res = memcmp(pn_be, last_be, IEEE80211_CCMP_PN_LEN);

	if (res < 0)
		return true;
	if (res == 0 && !(status->flag & RX_FLAG_ALLOW_SAME_PN))
		return true;
	return false;
}

ieee80211_rx_result ieee80211_crypto_ccmp_decrypt(struct ieee80211_rx_data *rx,
						  unsigned int mic_len)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_key *key = rx->key;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	int queue = rx->security_idx;
	u8 pn[IEEE80211_CCMP_PN_LEN];
	int data_len;

	if (!ieee80211_is_data(hdr->frame_control) &&
	    !ieee80211_is_robust_mgmt_frame(skb))
		return RX_CONTINUE;
	if (status->flag & RX_FLAG_DECRYPTED) {
		if (!pskb_may_pull(skb, hdrlen + IEEE80211_CCMP_HDR_LEN))
			return RX_DROP;
		if (status->flag & RX_FLAG_MIC_STRIPPED)
			mic_len = 0;
	} else {
		if (skb_linearize(rx->skb))
			return RX_DROP;
	}
	/* reload hdr - skb might have been reallocated */
	hdr = (void *)rx->skb->data;
	data_len = (int)skb->len - (int)hdrlen - IEEE80211_CCMP_HDR_LEN -
		   (int)mic_len;
	if (!rx->sta || data_len < 0)
		return RX_DROP;

	if (!(status->flag & RX_FLAG_PN_VALIDATED)) {
		if (!(status->flag & RX_FLAG_IV_STRIPPED) ||
		    !(status->flag & RX_FLAG_DECRYPTED)) {
			u64 pn48 = n80211_pn48_from_iv(skb->data + hdrlen);

			n80211_pn48_to_be(pn48, pn);
		} else {
			/* the hardware stripped the IV and checked nothing:
			 * nothing to compare (driver contract) */
			goto skip_pn;
		}
		if (n80211_pn_replay(key->u.ccmp.rx_pn[queue], pn, status)) {
			key->u.ccmp.replays++;
			N80211_STAT_INC(rx_replay);
			return RX_DROP;
		}
		if (!(status->flag & RX_FLAG_DECRYPTED)) {
			u8 aad[CRYPTO80211_AAD_MAX];
			u8 nonce[CRYPTO_CCMP_NONCE_LEN];
			size_t aad_len;
			u8 *data = skb->data + hdrlen + IEEE80211_CCMP_HDR_LEN;

			aad_len = crypto80211_ccmp_aad(skb->data, hdrlen,
						       n80211_spp_amsdu(key),
						       aad);
			if (!aad_len ||
			    crypto80211_ccmp_nonce(skb->data, hdrlen,
						   n80211_be_to_pn48(pn), nonce))
				return RX_DROP;
			if (crypto_ccm_decrypt(&key->u.ccmp.tfm, nonce,
					       CRYPTO_CCMP_NONCE_LEN, aad,
					       aad_len, data, (size_t)data_len,
					       data + data_len)) {
				N80211_STAT_INC(rx_decrypt_fail);
				return RX_DROP;
			}
		}
		memcpy(key->u.ccmp.rx_pn[queue], pn, IEEE80211_CCMP_PN_LEN);
		if (unlikely(ieee80211_is_frag(hdr))) {
			memcpy(rx->ccm_gcm.pn, pn, IEEE80211_CCMP_PN_LEN);
		}
	}
skip_pn:
	/* Remove CCMP header and MIC */
	if (pskb_trim(skb, skb->len - mic_len))
		return RX_DROP;
	if (!(status->flag & RX_FLAG_IV_STRIPPED))
		n80211_pull_iv(skb, hdrlen, IEEE80211_CCMP_HDR_LEN);
	return RX_CONTINUE;
}

ieee80211_rx_result ieee80211_crypto_gcmp_decrypt(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_key *key = rx->key;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	unsigned int mic_len = IEEE80211_GCMP_MIC_LEN;
	int queue = rx->security_idx;
	u8 pn[IEEE80211_GCMP_PN_LEN];
	int data_len;

	if (!ieee80211_is_data(hdr->frame_control) &&
	    !ieee80211_is_robust_mgmt_frame(skb))
		return RX_CONTINUE;
	if (status->flag & RX_FLAG_DECRYPTED) {
		/* the header and IV are read and moved below */
		if (!pskb_may_pull(skb, hdrlen + IEEE80211_GCMP_HDR_LEN))
			return RX_DROP;
		if (status->flag & RX_FLAG_MIC_STRIPPED)
			mic_len = 0;
	} else {
		/* decrypted in place: one buffer */
		if (skb_linearize(skb))
			return RX_DROP;
	}
	/* reload hdr - skb might have been reallocated */
	hdr = (void *)skb->data;
	data_len = (int)skb->len - (int)hdrlen - IEEE80211_GCMP_HDR_LEN -
		   (int)mic_len;
	if (!rx->sta || data_len < 0)
		return RX_DROP;

	if (!(status->flag & RX_FLAG_PN_VALIDATED)) {
		if ((status->flag & RX_FLAG_IV_STRIPPED) &&
		    (status->flag & RX_FLAG_DECRYPTED))
			goto skip_pn;
		n80211_pn48_to_be(n80211_pn48_from_iv(skb->data + hdrlen), pn);
		if (n80211_pn_replay(key->u.gcmp.rx_pn[queue], pn, status)) {
			key->u.gcmp.replays++;
			N80211_STAT_INC(rx_replay);
			return RX_DROP;
		}
		if (!(status->flag & RX_FLAG_DECRYPTED)) {
			u8 aad[CRYPTO80211_AAD_MAX];
			u8 nonce[CRYPTO_GCMP_NONCE_LEN];
			size_t aad_len;
			u8 *data = skb->data + hdrlen + IEEE80211_GCMP_HDR_LEN;

			aad_len = crypto80211_ccmp_aad(skb->data, hdrlen,
						       n80211_spp_amsdu(key),
						       aad);
			if (!aad_len ||
			    crypto80211_gcmp_nonce(skb->data, hdrlen,
						   n80211_be_to_pn48(pn), nonce))
				return RX_DROP;
			if (crypto_gcm_decrypt(&key->u.gcmp.tfm, nonce,
					       CRYPTO_GCMP_NONCE_LEN, aad,
					       aad_len, data, (size_t)data_len,
					       data + data_len)) {
				N80211_STAT_INC(rx_decrypt_fail);
				return RX_DROP;
			}
		}
		memcpy(key->u.gcmp.rx_pn[queue], pn, IEEE80211_GCMP_PN_LEN);
		if (unlikely(ieee80211_is_frag(hdr)))
			memcpy(rx->ccm_gcm.pn, pn, IEEE80211_CCMP_PN_LEN);
	}
skip_pn:
	if (pskb_trim(skb, skb->len - mic_len))
		return RX_DROP;
	if (!(status->flag & RX_FLAG_IV_STRIPPED))
		n80211_pull_iv(skb, hdrlen, IEEE80211_GCMP_HDR_LEN);
	return RX_CONTINUE;
}

ieee80211_rx_result ieee80211_crypto_wep_decrypt(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_key *key = rx->key;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	u8 rc4key[3 + WLAN_KEY_LEN_WEP104];
	int ret;

	if (!ieee80211_is_data(hdr->frame_control) &&
	    !ieee80211_is_auth(hdr->frame_control))
		return RX_CONTINUE;
	if (!(status->flag & RX_FLAG_DECRYPTED)) {
		if (skb->len < hdrlen + IEEE80211_WEP_IV_LEN +
				       IEEE80211_WEP_ICV_LEN)
			return RX_DROP;
		/* decrypted in place: one buffer */
		if (skb_linearize(skb))
			return RX_DROP;
		memcpy(rc4key, skb->data + hdrlen, 3);
		memcpy(rc4key + 3, key->conf.key, key->conf.keylen);
		ret = crypto_wep_decrypt(rc4key, 3 + key->conf.keylen,
					 skb->data + hdrlen + IEEE80211_WEP_IV_LEN,
					 skb->len - hdrlen - IEEE80211_WEP_IV_LEN);
		crypto_wipe(rc4key, sizeof(rc4key));
		if (ret) {
			N80211_STAT_INC(rx_decrypt_fail);
			return RX_DROP;
		}
		skb_trim(skb, skb->len - IEEE80211_WEP_ICV_LEN);
		n80211_pull_iv(skb, hdrlen, IEEE80211_WEP_IV_LEN);
		return RX_CONTINUE;
	}
	if (!(status->flag & RX_FLAG_IV_STRIPPED)) {
		if (!pskb_may_pull(skb, hdrlen + IEEE80211_WEP_IV_LEN))
			return RX_DROP;
		n80211_pull_iv(skb, hdrlen, IEEE80211_WEP_IV_LEN);
	}
	/* Trim ICV */
	if (!(status->flag & RX_FLAG_ICV_STRIPPED)) {
		if (skb->len < hdrlen + IEEE80211_WEP_ICV_LEN ||
		    pskb_trim(skb, skb->len - IEEE80211_WEP_ICV_LEN))
			return RX_DROP;
	}
	return RX_CONTINUE;
}

ieee80211_rx_result ieee80211_crypto_tkip_decrypt(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_key *key = rx->key;
	unsigned int hdrlen = ieee80211_hdrlen(hdr->frame_control);
	int queue = rx->security_idx;
	struct tkip_ctx_rx *ctx;
	u8 rc4key[CRYPTO_TKIP_RC4KEY_LEN];
	const u8 *iv;
	u32 iv32;
	u16 iv16;

	if (!ieee80211_is_data(hdr->frame_control))
		return RX_CONTINUE;
	if (!rx->sta || skb->len < hdrlen + IEEE80211_TKIP_IV_LEN)
		return RX_DROP;
	/* the IV is read, the payload decrypted in place, the ICV and the
	 * Michael MIC after it checked: one buffer */
	if (skb_linearize(skb))
		return RX_DROP;
	hdr = (void *)skb->data;
	if (queue < 0 || queue >= NUM_RX_DATA_QUEUES)
		queue = 0;
	ctx = &key->u.tkip.rx[queue];

	/* it may already have been stripped: nothing to check */
	if ((status->flag & RX_FLAG_DECRYPTED) &&
	    (status->flag & RX_FLAG_IV_STRIPPED))
		goto out;

	iv = skb->data + hdrlen;
	if (!(iv[3] & (1 << 5))) /* Ext IV must be set */
		return RX_DROP;
	iv16 = (u16)((iv[0] << 8) | iv[2]);
	iv32 = get_unaligned_le32(iv + 4);

	if (!(status->flag & RX_FLAG_PN_VALIDATED) && ctx->ctx.initialized &&
	    (iv32 < ctx->iv32 || (iv32 == ctx->iv32 && iv16 <= ctx->iv16))) {
		N80211_STAT_INC(rx_replay);
		return RX_DROP;
	}
	if (!(status->flag & RX_FLAG_DECRYPTED)) {
		if (skb->len < hdrlen + IEEE80211_TKIP_IV_LEN +
				       IEEE80211_TKIP_ICV_LEN)
			return RX_DROP;
		if (!ctx->ctx.initialized || ctx->ctx.p1k_iv32 != iv32) {
			/* phase 1 for a new IV32 (cache per queue) */
			crypto_tkip_phase1(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
					   hdr->addr2, iv32, ctx->ctx.p1k);
			ctx->ctx.p1k_iv32 = iv32;
			ctx->ctx.initialized = true;
			if (key->local->ops->update_tkip_key &&
			    key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE)
				drv_update_tkip_key(key->local, rx->sdata,
						    &key->conf, key->sta, iv32,
						    ctx->ctx.p1k);
		}
		crypto_tkip_phase2(&key->conf.key[NL80211_TKIP_DATA_OFFSET_ENCR_KEY],
				   ctx->ctx.p1k, iv16, rc4key);
		if (crypto_wep_decrypt(rc4key, sizeof(rc4key),
				       skb->data + hdrlen + IEEE80211_TKIP_IV_LEN,
				       skb->len - hdrlen - IEEE80211_TKIP_IV_LEN)) {
			crypto_wipe(rc4key, sizeof(rc4key));
			N80211_STAT_INC(rx_decrypt_fail);
			return RX_DROP;
		}
		crypto_wipe(rc4key, sizeof(rc4key));
		skb_trim(skb, skb->len - IEEE80211_TKIP_ICV_LEN);
	} else if (!(status->flag & RX_FLAG_ICV_STRIPPED)) {
		if (skb->len < hdrlen + IEEE80211_TKIP_IV_LEN +
				       IEEE80211_TKIP_ICV_LEN)
			return RX_DROP;
		skb_trim(skb, skb->len - IEEE80211_TKIP_ICV_LEN);
	}
	/* the receive IV is committed after the Michael MIC check */
	rx->tkip.iv32 = iv32;
	rx->tkip.iv16 = iv16;
	n80211_pull_iv(skb, hdrlen, IEEE80211_TKIP_IV_LEN);
	return RX_CONTINUE;
out:
	rx->tkip.iv32 = ctx->iv32;
	rx->tkip.iv16 = ctx->iv16;
	return RX_CONTINUE;
}

ieee80211_rx_result ieee80211_rx_h_michael_mic_verify(struct ieee80211_rx_data *rx)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_hdr *hdr = (void *)skb->data;
	struct ieee80211_key *key = rx->key;
	unsigned int hdrlen;
	u8 mic[CRYPTO_MICHAEL_MIC_LEN];
	int queue = rx->security_idx;

	/* No way to verify the MIC if the hardware stripped it or the IV
	 * with the key index. In this case we have solely rely on the
	 * driver to set RX_FLAG_MMIC_ERROR in the event of a MIC failure
	 * report. */
	if (status->flag & (RX_FLAG_MMIC_STRIPPED | RX_FLAG_IV_STRIPPED)) {
		if (status->flag & RX_FLAG_MMIC_ERROR)
			goto mic_fail_no_key;
		if (!(status->flag & RX_FLAG_IV_STRIPPED) && rx->key &&
		    rx->key->conf.cipher == WLAN_CIPHER_SUITE_TKIP)
			goto update_iv;
		return RX_CONTINUE;
	}

	/* Some hardware seems to generate Michael MIC failure reports; even
	 * though, the frame was not encrypted with TKIP and therefore has
	 * no MIC. Ignore the flag them to avoid triggering countermeasures. */
	if (!rx->key || rx->key->conf.cipher != WLAN_CIPHER_SUITE_TKIP ||
	    !ieee80211_has_protected(hdr->frame_control))
		return RX_CONTINUE;
	if (!ieee80211_is_data_present(hdr->frame_control))
		return RX_CONTINUE;

	if (status->flag & RX_FLAG_MMIC_ERROR) {
		/* the hardware already decided */
		goto mic_fail;
	}
	hdrlen = ieee80211_hdrlen(hdr->frame_control);
	if (skb->len < hdrlen + CRYPTO_MICHAEL_MIC_LEN)
		return RX_DROP;
	/* the MIC over the whole MSDU (reassembled or hardware-decrypted
	 * frames may still be in pieces) */
	if (skb_linearize(skb))
		return RX_DROP;
	hdr = (void *)skb->data;
	crypto_michael_frame(&key->conf.key[NL80211_TKIP_DATA_OFFSET_RX_MIC_KEY],
			     skb->data, skb->data + hdrlen,
			     skb->len - hdrlen - CRYPTO_MICHAEL_MIC_LEN, mic);
	if (crypto_memneq(mic, skb->data + skb->len - CRYPTO_MICHAEL_MIC_LEN,
			  CRYPTO_MICHAEL_MIC_LEN))
		goto mic_fail;
	/* remove Michael MIC from payload */
	skb_trim(skb, skb->len - CRYPTO_MICHAEL_MIC_LEN);

update_iv:
	/* update IV in key information to be able to detect replays */
	if (queue >= 0 && queue < NUM_RX_DATA_QUEUES) {
		rx->key->u.tkip.rx[queue].iv32 = rx->tkip.iv32;
		rx->key->u.tkip.rx[queue].iv16 = rx->tkip.iv16;
	}
	return RX_CONTINUE;

mic_fail:
	rx->key->u.tkip.mic_failures++;
mic_fail_no_key:
	N80211_STAT_INC(rx_mic_fail);
	/* In some cases the key can be unset - e.g. a multicast packet, in
	 * a driver that supports HW encryption. Send up the key idx only if
	 * the key is set. */
	cfg80211_michael_mic_failure(rx->sdata->dev, hdr->addr2,
				     is_multicast_ether_addr(hdr->addr1) ?
					     NL80211_KEYTYPE_GROUP :
					     NL80211_KEYTYPE_PAIRWISE,
				     rx->key ? rx->key->conf.keyidx : -1,
				     NULL, GFP_ATOMIC);
	return RX_DROP;
}

/* BIP: management frame integrity (multicast robust frames, beacons with
 * the BIGTK).  The MME is the last element. */
static ieee80211_rx_result n80211_bip_decrypt(struct ieee80211_rx_data *rx,
					      unsigned int mmie_len)
{
	sk_buff_t *skb = rx->skb;
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_key *key = rx->key;
	struct ieee80211_hdr *hdr = (void *)skb->data;
	unsigned int mic_len = mmie_len - 10;
	bool cmac = key->conf.cipher == WLAN_CIPHER_SUITE_AES_CMAC ||
		    key->conf.cipher == WLAN_CIPHER_SUITE_BIP_CMAC_256;
	u8 *rx_pn = NULL;
	u8 aad[CRYPTO80211_BIP_AAD_LEN];
	u8 ipn[6], mic[16];
	const u8 *mmie;

	if (n80211_key_is_bip(key))
		rx_pn = cmac ? key->u.aes_cmac.rx_pn : key->u.aes_gmac.rx_pn;
	if (!ieee80211_is_mgmt(hdr->frame_control) || !rx_pn)
		return RX_CONTINUE;
	/* management frames are already linear */
	if (skb->len < 24 + mmie_len)
		return RX_DROP;
	mmie = skb->data + skb->len - mmie_len;
	if (mmie[0] != WLAN_EID_MMIE || mmie[1] != mmie_len - 2)
		return RX_DROP; /* Invalid MMIE */
	if (get_unaligned_le16(mmie + 2) != (u16)key->conf.keyidx)
		return RX_DROP;
	for (int i = 0; i < 6; i++)
		ipn[i] = mmie[4 + 5 - i];
	/* the PN of BIP is little endian in the MME */
	if (memcmp(ipn, rx_pn, 6) <= 0) {
		if (cmac)
			key->u.aes_cmac.replays++;
		else
			key->u.aes_gmac.replays++;
		N80211_STAT_INC(rx_replay);
		return RX_DROP;
	}
	if (!(status->flag & RX_FLAG_DECRYPTED)) {
		struct crypto_buf parts[5];
		unsigned int n = 0;
		size_t body = skb->len - 24 - mic_len;

		if (crypto80211_bip_aad(skb->data, 24, aad))
			return RX_DROP;
		parts[n].p = aad;
		parts[n++].len = sizeof(aad);
		if (ieee80211_is_beacon(hdr->frame_control)) {
			/* the timestamp field is masked (zeros) */
			parts[n].p = NULL;
			parts[n++].len = 8;
			parts[n].p = skb->data + 24 + 8;
			parts[n++].len = body - 8;
		} else {
			parts[n].p = skb->data + 24;
			parts[n++].len = body;
		}
		parts[n].p = NULL; /* the MIC field as zeros */
		parts[n++].len = mic_len;
		if (cmac) {
			crypto_cmac(&key->u.aes_cmac.tfm, parts, n, mic);
		} else {
			u8 nonce[CRYPTO_GCMP_NONCE_LEN];

			memcpy(nonce, hdr->addr2, ETH_ALEN);
			memcpy(nonce + ETH_ALEN, ipn, 6);
			if (crypto_gmac(&key->u.aes_gmac.tfm, nonce,
					sizeof(nonce), parts, n, mic))
				return RX_DROP;
		}
		if (crypto_memneq(mic, mmie + 10, mic_len)) {
			if (cmac)
				key->u.aes_cmac.icverrors++;
			else
				key->u.aes_gmac.icverrors++;
			return RX_DROP;
		}
	}
	memcpy(rx_pn, ipn, 6);
	/* Remove MMIE */
	skb_trim(skb, skb->len - mmie_len);
	return RX_CONTINUE;
}

ieee80211_rx_result ieee80211_crypto_aes_cmac_decrypt(struct ieee80211_rx_data *rx,
						      unsigned int mic_len)
{
	return n80211_bip_decrypt(rx, mic_len == 8 ?
					      sizeof(struct ieee80211_mmie) :
					      sizeof(struct ieee80211_mmie_16));
}

ieee80211_rx_result ieee80211_crypto_aes_gmac_decrypt(struct ieee80211_rx_data *rx)
{
	return n80211_bip_decrypt(rx, sizeof(struct ieee80211_mmie_16));
}
