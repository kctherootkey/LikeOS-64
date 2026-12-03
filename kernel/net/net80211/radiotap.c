/* LikeOS net80211 -- radiotap: the parser of radiotap headers (the
 * iterator the wireless API declares, used for injected frames and by
 * drivers), and the radiotap header received frames get on monitor
 * interfaces.
 *
 * The iterator walks the present bitmaps (extended by bit 31), the
 * namespace switches (bit 29: back to radiotap, bit 30: a vendor
 * namespace with OUI, sub-namespace and the length of its data), and the
 * fields with their alignment (relative to the header start) and size.
 * Fields of unknown vendor namespaces are skipped as a whole; an unknown
 * radiotap field ends the walk (its size is not known).  Every pointer
 * is checked against the header length before it is read.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "ieee80211_i.h"

/* alignment and size of the radiotap fields 0..28 */
static const struct radiotap_align_size rtap_namespace_sizes[] = {
	[IEEE80211_RADIOTAP_TSFT] = { .align = 8, .size = 8, },
	[IEEE80211_RADIOTAP_FLAGS] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_RATE] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_CHANNEL] = { .align = 2, .size = 4, },
	[IEEE80211_RADIOTAP_FHSS] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_DBM_ANTSIGNAL] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_DBM_ANTNOISE] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_LOCK_QUALITY] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_TX_ATTENUATION] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_DB_TX_ATTENUATION] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_DBM_TX_POWER] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_ANTENNA] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_DB_ANTSIGNAL] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_DB_ANTNOISE] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_RX_FLAGS] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_TX_FLAGS] = { .align = 2, .size = 2, },
	[IEEE80211_RADIOTAP_RTS_RETRIES] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_DATA_RETRIES] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_MCS] = { .align = 1, .size = 3, },
	[IEEE80211_RADIOTAP_AMPDU_STATUS] = { .align = 4, .size = 8, },
	[IEEE80211_RADIOTAP_VHT] = { .align = 2, .size = 12, },
	/* add more here as they are defined in radiotap.h; the table
	 * stores the size in four bits: fields of 12+ bytes and more need
	 * the special handling below */
	[IEEE80211_RADIOTAP_TIMESTAMP] = { .align = 8, .size = 12, },
	[IEEE80211_RADIOTAP_HE] = { .align = 2, .size = 12, },
	[IEEE80211_RADIOTAP_HE_MU] = { .align = 2, .size = 12, },
	[IEEE80211_RADIOTAP_ZERO_LEN_PSDU] = { .align = 1, .size = 1, },
	[IEEE80211_RADIOTAP_LSIG] = { .align = 2, .size = 4, },
};

static const struct ieee80211_radiotap_namespace radiotap_ns = {
	.n_bits = ARRAY_SIZE(rtap_namespace_sizes),
	.align_size = rtap_namespace_sizes,
};

int ieee80211_radiotap_iterator_init(struct ieee80211_radiotap_iterator *iterator,
				     struct ieee80211_radiotap_header *radiotap_header,
				     int max_length,
				     const struct ieee80211_radiotap_vendor_namespaces *vns)
{
	const u8 *start = (const u8 *)radiotap_header;
	const u8 *bitmap;
	int len;

	/* check the radiotap header can actually be present */
	if (max_length < (int)sizeof(struct ieee80211_radiotap_header))
		return -EINVAL;
	/* only version 0 of the format exists */
	if (radiotap_header->it_version)
		return -EINVAL;
	len = get_unaligned_le16(&radiotap_header->it_len);
	/* sanity check for allowed length and radiotap length field */
	if (max_length < len || len < (int)sizeof(struct ieee80211_radiotap_header))
		return -EINVAL;

	memset(iterator, 0, sizeof(*iterator));
	iterator->_rtheader = radiotap_header;
	iterator->_max_length = len;
	iterator->_arg_index = 0;
	iterator->_bitmap_shifter = get_unaligned_le32(&radiotap_header->it_present);
	iterator->_next_bitmap = (__le32 *)((u8 *)radiotap_header +
					    offsetof(struct ieee80211_radiotap_header_fixed,
						     it_present));
	iterator->_reset_on_ext = 0;
	iterator->_vns = vns;
	iterator->current_namespace = &radiotap_ns;
	iterator->is_radiotap_ns = 1;

	/* find payload start allowing for extended bitmap(s) */
	bitmap = (const u8 *)&radiotap_header->it_present;
	while (get_unaligned_le32(bitmap) & BIT(IEEE80211_RADIOTAP_EXT)) {
		bitmap += sizeof(u32);
		/* check for insanity where the present bitmaps keep
		 * claiming to extend up to or even beyond the stated
		 * radiotap header length */
		if (bitmap + sizeof(u32) > start + len)
			return -EINVAL;
	}
	iterator->_arg = (unsigned char *)bitmap + sizeof(u32);
	iterator->_next_ns_data = NULL;
	/* we are all initialized happily */
	return 0;
}
EXPORT_SYMBOL(ieee80211_radiotap_iterator_init);

static void find_ns(struct ieee80211_radiotap_iterator *iterator, u32 oui,
		    u8 subns)
{
	int i;

	iterator->current_namespace = NULL;
	if (!iterator->_vns)
		return;
	for (i = 0; i < iterator->_vns->n_ns; i++) {
		if (iterator->_vns->ns[i].oui != oui)
			continue;
		if (iterator->_vns->ns[i].subns != subns)
			continue;
		iterator->current_namespace = &iterator->_vns->ns[i];
		break;
	}
}

int ieee80211_radiotap_iterator_next(struct ieee80211_radiotap_iterator *iterator)
{
	const u8 *start = (const u8 *)iterator->_rtheader;
	const u8 *end = start + iterator->_max_length;

	while (1) {
		int hit = 0;
		int pad, align, size, subns;
		u32 oui;

		/* if no more EXT bits, that's it */
		if ((iterator->_arg_index % 32) == IEEE80211_RADIOTAP_EXT &&
		    !(iterator->_bitmap_shifter & 1))
			return -ENOENT;

		if (!(iterator->_bitmap_shifter & 1))
			goto next_entry; /* arg not present */

		/* get alignment/size of data */
		switch (iterator->_arg_index % 32) {
		case IEEE80211_RADIOTAP_RADIOTAP_NAMESPACE:
		case IEEE80211_RADIOTAP_EXT:
			align = 1;
			size = 0;
			break;
		case IEEE80211_RADIOTAP_VENDOR_NAMESPACE:
			align = 2;
			size = 6;
			break;
		default:
			if (!iterator->current_namespace ||
			    iterator->_arg_index >=
				    iterator->current_namespace->n_bits) {
				if (iterator->current_namespace == &radiotap_ns)
					return -ENOENT;
				align = 0;
				size = 0;
			} else {
				align = iterator->current_namespace->align_size[iterator->_arg_index].align;
				size = iterator->current_namespace->align_size[iterator->_arg_index].size;
			}
			if (!align) {
				/* a radiotap field of unknown size ends the
				 * walk; a vendor namespace's data is skipped */
				if (iterator->current_namespace == &radiotap_ns)
					return -ENOENT;
				if (!iterator->_next_ns_data)
					return -EINVAL;
				/* skip all subsequent data */
				iterator->_arg = iterator->_next_ns_data;
				/* give up on this namespace */
				iterator->current_namespace = NULL;
				goto next_entry;
			}
			break;
		}

		/* arg is present, account for alignment padding: the
		 * alignment is relative to the start of the header */
		pad = (int)(((const u8 *)iterator->_arg - start) & (align - 1));
		if (pad)
			iterator->_arg += align - pad;

		if (iterator->_arg_index % 32 == IEEE80211_RADIOTAP_VENDOR_NAMESPACE) {
			int vnslen;

			if ((const u8 *)iterator->_arg + size > end)
				return -EINVAL;
			oui = ((u32)iterator->_arg[0] << 16) |
			      ((u32)iterator->_arg[1] << 8) | iterator->_arg[2];
			subns = iterator->_arg[3];
			find_ns(iterator, oui, (u8)subns);
			vnslen = get_unaligned_le16(iterator->_arg + 4);
			iterator->_next_ns_data = iterator->_arg + size + vnslen;
			if (!iterator->current_namespace)
				size += vnslen;
		}

		/* this is what we will return to user, but we need to move
		 * on first so next call has something fresh to test */
		iterator->this_arg_index = iterator->_arg_index;
		iterator->this_arg = iterator->_arg;
		iterator->this_arg_size = size;

		/* internally move on the size of this arg */
		iterator->_arg += size;

		/* check for insanity where we are given a bitmap that
		 * claims to have more arg content than the length of the
		 * radiotap section.  We will normally end up equalling this
		 * max_length on the last arg, never exceeding it. */
		if ((const u8 *)iterator->_arg > end)
			return -EINVAL;

		/* these special ones are valid in each bitmap word */
		switch (iterator->_arg_index % 32) {
		case IEEE80211_RADIOTAP_VENDOR_NAMESPACE:
			iterator->_reset_on_ext = 1;
			iterator->is_radiotap_ns = 0;
			/* a vendor namespace the caller did not register
			 * is returned raw, as the vendor namespace index */
			iterator->this_arg_index =
				IEEE80211_RADIOTAP_VENDOR_NAMESPACE;
			if (!iterator->current_namespace)
				hit = 1;
			goto next_entry;
		case IEEE80211_RADIOTAP_RADIOTAP_NAMESPACE:
			iterator->_reset_on_ext = 1;
			iterator->current_namespace = &radiotap_ns;
			iterator->is_radiotap_ns = 1;
			goto next_entry;
		case IEEE80211_RADIOTAP_EXT:
			/* bit 31 was set, there is more -- move to next u32
			 * bitmap */
			iterator->_next_bitmap++;
			if ((const u8 *)iterator->_next_bitmap + sizeof(u32) >
			    end)
				return -EINVAL;
			iterator->_bitmap_shifter =
				get_unaligned_le32(iterator->_next_bitmap);
			if (iterator->_reset_on_ext)
				iterator->_arg_index = 0;
			else
				iterator->_arg_index++;
			iterator->_reset_on_ext = 0;
			break;
		default:
			/* we've got a hit! */
			hit = 1;
 next_entry:
			iterator->_bitmap_shifter >>= 1;
			iterator->_arg_index++;
		}

		/* if we found a valid arg earlier, return it now */
		if (hit)
			return 0;
	}
}
EXPORT_SYMBOL(ieee80211_radiotap_iterator_next);

/* ===========================================================================
 * Received frames on monitor interfaces
 * ======================================================================== */

int ieee80211_rx_radiotap_hdrlen(struct ieee80211_local *local,
				 struct ieee80211_rx_status *status,
				 sk_buff_t *skb)
{
	int len;

	(void)skb;
	/* always present fields */
	len = sizeof(struct ieee80211_radiotap_header) + 8;
	/* allocate extra bitmaps */
	if (ieee80211_have_rx_timestamp(status)) {
		len = ALIGN(len, 8);
		len += 8;
	}
	if (ieee80211_hw_check(&local->hw, SIGNAL_DBM))
		len += 1;
	/* antenna field, if we don't have per-chain info */
	if (!status->chains)
		len += 1;
	/* padding for RX_FLAGS if necessary */
	len = ALIGN(len, 2);
	if (status->encoding == RX_ENC_HT) /* HT info */
		len += 3;
	if (status->flag & RX_FLAG_AMPDU_DETAILS) {
		len = ALIGN(len, 4);
		len += 8;
	}
	if (status->encoding == RX_ENC_VHT) {
		len = ALIGN(len, 2);
		len += 12;
	}
	return len;
}

void ieee80211_add_rx_radiotap_header(struct ieee80211_local *local,
				      sk_buff_t *skb,
				      struct ieee80211_rate *rate,
				      int rtap_len, bool has_fcs)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	struct ieee80211_rx_status st = *status; /* the cb is overwritten */
	struct ieee80211_radiotap_header *rthdr;
	unsigned char *pos, *start;
	u32 present;
	u16 rx_flags = 0, channel_flags;

	if (skb_headroom(skb) < (unsigned int)rtap_len)
		return;
	rthdr = (struct ieee80211_radiotap_header *)skb_push(skb,
							     (unsigned int)rtap_len);
	memset(rthdr, 0, (size_t)rtap_len);
	start = (unsigned char *)rthdr;
	rthdr->it_len = cpu_to_le16((u16)rtap_len);
	present = BIT(IEEE80211_RADIOTAP_FLAGS) |
		  BIT(IEEE80211_RADIOTAP_CHANNEL) |
		  BIT(IEEE80211_RADIOTAP_RX_FLAGS);
	if (!st.chains)
		present |= BIT(IEEE80211_RADIOTAP_ANTENNA);
	pos = (unsigned char *)(rthdr + 1);

	/* the order of the fields is their bit order */
	if (ieee80211_have_rx_timestamp(&st)) {
		present |= BIT(IEEE80211_RADIOTAP_TSFT);
		/* padding */
		while ((pos - start) & 7)
			*pos++ = 0;
		put_unaligned_le64(st.mactime, pos);
		pos += 8;
	}
	/* IEEE80211_RADIOTAP_FLAGS */
	*pos = 0;
	if (has_fcs)
		*pos |= IEEE80211_RADIOTAP_F_FCS;
	if (st.flag & (RX_FLAG_FAILED_FCS_CRC | RX_FLAG_FAILED_PLCP_CRC))
		*pos |= IEEE80211_RADIOTAP_F_BADFCS;
	if (st.enc_flags & RX_ENC_FLAG_SHORTPRE)
		*pos |= IEEE80211_RADIOTAP_F_SHORTPRE;
	pos++;
	/* IEEE80211_RADIOTAP_RATE */
	if (!rate || st.encoding != RX_ENC_LEGACY) {
		/* Without rate information don't add it. If we have, MCS
		 * information is a separate field in radiotap, added below.
		 * The byte here is needed as padding for the channel though,
		 * so initialise it to 0. */
		*pos = 0;
	} else {
		present |= BIT(IEEE80211_RADIOTAP_RATE);
		*pos = (unsigned char)DIV_ROUND_UP(rate->bitrate, 5);
	}
	pos++;
	/* IEEE80211_RADIOTAP_CHANNEL */
	put_unaligned_le16(st.freq, pos);
	pos += 2;
	if (st.band == NL80211_BAND_5GHZ || st.band == NL80211_BAND_6GHZ)
		channel_flags = IEEE80211_CHAN_OFDM | IEEE80211_CHAN_5GHZ;
	else if (st.encoding != RX_ENC_LEGACY)
		channel_flags = IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ;
	else if (rate && rate->flags & IEEE80211_RATE_ERP_G)
		channel_flags = IEEE80211_CHAN_OFDM | IEEE80211_CHAN_2GHZ;
	else if (rate)
		channel_flags = IEEE80211_CHAN_CCK | IEEE80211_CHAN_2GHZ;
	else
		channel_flags = IEEE80211_CHAN_2GHZ;
	put_unaligned_le16(channel_flags, pos);
	pos += 2;
	/* IEEE80211_RADIOTAP_DBM_ANTSIGNAL */
	if (ieee80211_hw_check(&local->hw, SIGNAL_DBM) &&
	    !(st.flag & RX_FLAG_NO_SIGNAL_VAL)) {
		*pos = (unsigned char)st.signal;
		present |= BIT(IEEE80211_RADIOTAP_DBM_ANTSIGNAL);
		pos++;
	} else if (ieee80211_hw_check(&local->hw, SIGNAL_DBM)) {
		pos++; /* keep the computed length */
	}
	/* IEEE80211_RADIOTAP_ANTENNA */
	if (!st.chains) {
		*pos = st.antenna;
		pos++;
	}
	/* IEEE80211_RADIOTAP_RX_FLAGS */
	/* ensure 2 byte alignment for the 2 byte field as required */
	if ((pos - start) & 1)
		pos++;
	if (st.flag & RX_FLAG_FAILED_PLCP_CRC)
		rx_flags |= IEEE80211_RADIOTAP_F_RX_BADPLCP;
	put_unaligned_le16(rx_flags, pos);
	pos += 2;

	if (st.encoding == RX_ENC_HT) {
		unsigned int stbc;

		present |= BIT(IEEE80211_RADIOTAP_MCS);
		*pos = local->hw.radiotap_mcs_details;
		if (st.enc_flags & RX_ENC_FLAG_HT_GF)
			*pos |= IEEE80211_RADIOTAP_MCS_HAVE_FMT;
		if (st.enc_flags & RX_ENC_FLAG_LDPC)
			*pos |= IEEE80211_RADIOTAP_MCS_HAVE_FEC;
		pos++;
		*pos = 0;
		if (st.enc_flags & RX_ENC_FLAG_SHORT_GI)
			*pos |= IEEE80211_RADIOTAP_MCS_SGI;
		if (st.bw == RATE_INFO_BW_40)
			*pos |= IEEE80211_RADIOTAP_MCS_BW_40;
		if (st.enc_flags & RX_ENC_FLAG_HT_GF)
			*pos |= IEEE80211_RADIOTAP_MCS_FMT_GF;
		if (st.enc_flags & RX_ENC_FLAG_LDPC)
			*pos |= IEEE80211_RADIOTAP_MCS_FEC_LDPC;
		stbc = (st.enc_flags & RX_ENC_FLAG_STBC_MASK) >>
		       RX_ENC_FLAG_STBC_SHIFT;
		if (stbc)
			*pos |= IEEE80211_RADIOTAP_MCS_HAVE_STBC;
		*pos |= (u8)(stbc << IEEE80211_RADIOTAP_MCS_STBC_SHIFT);
		pos++;
		*pos++ = st.rate_idx;
	}
	if (st.flag & RX_FLAG_AMPDU_DETAILS) {
		u16 flags = 0;

		/* ensure 4 byte alignment */
		while ((pos - start) & 3)
			pos++;
		present |= BIT(IEEE80211_RADIOTAP_AMPDU_STATUS);
		put_unaligned_le32(st.ampdu_reference, pos);
		pos += 4;
		if (st.flag & RX_FLAG_AMPDU_LAST_KNOWN)
			flags |= IEEE80211_RADIOTAP_AMPDU_LAST_KNOWN;
		if (st.flag & RX_FLAG_AMPDU_IS_LAST)
			flags |= IEEE80211_RADIOTAP_AMPDU_IS_LAST;
		if (st.flag & RX_FLAG_AMPDU_DELIM_CRC_ERROR)
			flags |= IEEE80211_RADIOTAP_AMPDU_DELIM_CRC_ERR;
		put_unaligned_le16(flags, pos);
		pos += 2;
		*pos++ = 0;
		*pos++ = 0;
	}
	if (st.encoding == RX_ENC_VHT) {
		u16 known = local->hw.radiotap_vht_details;

		/* ensure 2 byte alignment */
		while ((pos - start) & 1)
			pos++;
		present |= BIT(IEEE80211_RADIOTAP_VHT);
		put_unaligned_le16(known, pos);
		pos += 2;
		/* flags */
		if (st.enc_flags & RX_ENC_FLAG_SHORT_GI)
			*pos |= IEEE80211_RADIOTAP_VHT_FLAG_SGI;
		/* in VHT, STBC is binary */
		if (st.enc_flags & RX_ENC_FLAG_STBC_MASK)
			*pos |= IEEE80211_RADIOTAP_VHT_FLAG_STBC;
		if (st.enc_flags & RX_ENC_FLAG_BF)
			*pos |= IEEE80211_RADIOTAP_VHT_FLAG_BEAMFORMED;
		pos++;
		/* bandwidth */
		switch (st.bw) {
		case RATE_INFO_BW_80:
			*pos++ = 4;
			break;
		case RATE_INFO_BW_160:
			*pos++ = 11;
			break;
		case RATE_INFO_BW_40:
			*pos++ = 1;
			break;
		default:
			*pos++ = 0;
			break;
		}
		/* MCS/NSS */
		*pos = (u8)((st.rate_idx << 4) | st.nss);
		pos += 4;
		/* coding field */
		if (st.enc_flags & RX_ENC_FLAG_LDPC)
			*pos |= IEEE80211_RADIOTAP_CODING_LDPC_USER0;
		pos++;
		/* group ID */
		pos++;
		/* partial_aid */
		pos += 2;
	}
	rthdr->it_present = cpu_to_le32(present);
	WARN_ON_ONCE(pos - start > rtap_len);
}

/* ===========================================================================
 * Injected frames
 * ======================================================================== */

bool ieee80211_parse_tx_radiotap(struct sk_buff *skb, struct net_device *dev,
				 const struct cfg80211_chan_def *chandef)
{
	struct ieee80211_radiotap_iterator iterator;
	struct ieee80211_radiotap_header *rthdr =
		(struct ieee80211_radiotap_header *)skb->data;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	int ret;

	(void)dev;
	(void)chandef;
	if (skb->len < sizeof(*rthdr))
		return false;
	ret = ieee80211_radiotap_iterator_init(&iterator, rthdr, (int)skb->len,
					       NULL);
	if (ret)
		return false;
	info->flags |= IEEE80211_TX_INTFL_DONT_ENCRYPT |
		       IEEE80211_TX_CTL_DONTFRAG;
	/* for every radiotap entry that is present (ieee80211_radiotap_
	 * iterator_next returns -ENOENT when no more entries are present) */
	while (!ret) {
		ret = ieee80211_radiotap_iterator_next(&iterator);
		if (ret)
			continue;
		/* see if this argument is something we can use */
		switch (iterator.this_arg_index) {
		case IEEE80211_RADIOTAP_FLAGS:
			if (*iterator.this_arg & IEEE80211_RADIOTAP_F_FCS) {
				/* the FCS is the hardware's job: drop it */
				if (skb->len < (unsigned int)get_unaligned_le16(&rthdr->it_len) +
						       FCS_LEN + 2)
					return false;
				skb_trim(skb, skb->len - FCS_LEN);
			}
			if (*iterator.this_arg & IEEE80211_RADIOTAP_F_WEP)
				info->flags &= ~IEEE80211_TX_INTFL_DONT_ENCRYPT;
			if (*iterator.this_arg & IEEE80211_RADIOTAP_F_FRAG)
				info->flags &= ~IEEE80211_TX_CTL_DONTFRAG;
			break;
		case IEEE80211_RADIOTAP_TX_FLAGS:
			if (get_unaligned_le16(iterator.this_arg) &
			    IEEE80211_RADIOTAP_F_TX_NOACK)
				info->flags |= IEEE80211_TX_CTL_NO_ACK;
			if (get_unaligned_le16(iterator.this_arg) &
			    IEEE80211_RADIOTAP_F_TX_NOSEQNO)
				info->control.flags |= IEEE80211_TX_CTRL_NO_SEQNO;
			break;
		default:
			break;
		}
	}
	if (ret != -ENOENT) /* ie, if we didn't simply run out of fields */
		return false;
	return true;
}
EXPORT_SYMBOL(ieee80211_parse_tx_radiotap);
