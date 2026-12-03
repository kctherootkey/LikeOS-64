/* LikeOS -- 802.11 frame helpers of the cipher library: the CCMP/GCMP AAD
 * and nonces, the BIP AAD (IEEE 802.11-2020 12.5.3.3, 12.5.5.3, 12.5.4.5),
 * and the constant-time utilities.
 *
 * The header is the raw MPDU header as it goes on the air (frame control
 * and sequence control little endian).  For MLO links the stack passes a
 * header copy that already carries the addresses the AAD/nonce must use.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

#define FC0_TYPE_MASK 0x0c
#define FC0_TYPE_MGMT 0x00
#define FC0_TYPE_DATA 0x08
#define FC0_QOS 0x80 /* data subtype bit 3 */
#define FC1_TODS 0x01
#define FC1_FROMDS 0x02
#define FC1_RETRY 0x08
#define FC1_PM 0x10
#define FC1_MOREDATA 0x20
#define FC1_PROTECTED 0x40
#define FC1_ORDER 0x80

static int hdr_is_qos_data(const uint8_t *hdr)
{
	return (hdr[0] & FC0_TYPE_MASK) == FC0_TYPE_DATA && (hdr[0] & FC0_QOS);
}

static int hdr_has_a4(const uint8_t *hdr)
{
	return (hdr[1] & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS);
}

/* Bytes needed up to and including the QoS control field (or A4). */
static size_t hdr_needed(const uint8_t *hdr)
{
	size_t n = 24;

	if ((hdr[0] & FC0_TYPE_MASK) != FC0_TYPE_MGMT && hdr_has_a4(hdr))
		n += 6;
	if (hdr_is_qos_data(hdr))
		n += 2;
	return n;
}

static unsigned int hdr_tid(const uint8_t *hdr)
{
	if (!hdr_is_qos_data(hdr))
		return 0;
	return hdr[hdr_has_a4(hdr) ? 30 : 24] & 0x0f;
}

size_t crypto80211_ccmp_aad(const uint8_t *hdr, size_t hdr_len, int spp_amsdu,
			    uint8_t aad[CRYPTO80211_AAD_MAX])
{
	int mgmt, a4, qos;
	size_t n;

	if (!hdr || hdr_len < 24 || hdr_len < hdr_needed(hdr))
		return 0;
	mgmt = (hdr[0] & FC0_TYPE_MASK) == FC0_TYPE_MGMT;
	a4 = !mgmt && hdr_has_a4(hdr);
	qos = hdr_is_qos_data(hdr);

	/* FC: subtype bits 4-6 zero for data frames; Retry, PwrMgt and
	 * MoreData zero; Protected one; Order zero when a QoS Control field
	 * is present */
	aad[0] = mgmt ? hdr[0] : (uint8_t)(hdr[0] & ~0x70);
	aad[1] = (uint8_t)((hdr[1] & ~(FC1_RETRY | FC1_PM | FC1_MOREDATA)) |
			   FC1_PROTECTED);
	if (qos)
		aad[1] &= (uint8_t)~FC1_ORDER;
	cr_memcpy(aad + 2, hdr + 4, 18); /* A1 A2 A3 */
	/* SC: fragment number kept, sequence number zero */
	aad[20] = hdr[22] & 0x0f;
	aad[21] = 0;
	n = 22;
	if (a4) {
		cr_memcpy(aad + n, hdr + 24, 6);
		n += 6;
	}
	if (qos) {
		/* QC: TID, plus A-MSDU Present when SPP A-MSDU is in use */
		aad[n] = hdr[a4 ? 30 : 24] & (spp_amsdu ? 0x8f : 0x0f);
		aad[n + 1] = 0;
		n += 2;
	}
	return n;
}

int crypto80211_ccmp_nonce(const uint8_t *hdr, size_t hdr_len, uint64_t pn,
			   uint8_t nonce[CRYPTO_CCMP_NONCE_LEN])
{
	if (!hdr || hdr_len < 24 || hdr_len < hdr_needed(hdr))
		return -EINVAL;
	nonce[0] = (uint8_t)(hdr_tid(hdr) |
			     ((hdr[0] & FC0_TYPE_MASK) == FC0_TYPE_MGMT ?
				      0x10 :
				      0));
	cr_memcpy(nonce + 1, hdr + 10, 6);
	for (int i = 0; i < 6; i++)
		nonce[7 + i] = (uint8_t)(pn >> (8 * (5 - i)));
	return 0;
}

int crypto80211_gcmp_nonce(const uint8_t *hdr, size_t hdr_len, uint64_t pn,
			   uint8_t nonce[CRYPTO_GCMP_NONCE_LEN])
{
	if (!hdr || hdr_len < 24)
		return -EINVAL;
	cr_memcpy(nonce, hdr + 10, 6);
	for (int i = 0; i < 6; i++)
		nonce[6 + i] = (uint8_t)(pn >> (8 * (5 - i)));
	return 0;
}

int crypto80211_bip_aad(const uint8_t *hdr, size_t hdr_len,
			uint8_t aad[CRYPTO80211_BIP_AAD_LEN])
{
	if (!hdr || hdr_len < 24)
		return -EINVAL;
	aad[0] = hdr[0];
	aad[1] = (uint8_t)(hdr[1] & ~(FC1_RETRY | FC1_PM | FC1_MOREDATA));
	cr_memcpy(aad + 2, hdr + 4, 18);
	return 0;
}

/* ---- utilities ---- */
int crypto_memneq(const void *a, const void *b, size_t n)
{
	const volatile uint8_t *x = (const volatile uint8_t *)a;
	const volatile uint8_t *y = (const volatile uint8_t *)b;
	uint8_t d = 0;

	for (size_t i = 0; i < n; i++)
		d |= x[i] ^ y[i];
	return d != 0;
}

void crypto_wipe(void *p, size_t n)
{
	if (!p || !n)
		return;
	cr_memset(p, 0, n);
	/* the stores must happen even though nothing reads them */
	__asm__ volatile("" : : "r"(p) : "memory");
}
