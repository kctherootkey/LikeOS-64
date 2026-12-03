/* LikeOS -- CCM (NIST SP 800-38C, RFC 3610): CCMP-128 and CCMP-256.
 *
 * B0 = flags | nonce | message length, then the AAD with its 2-byte length
 * prefix, zero padded, then the plaintext, zero padded, through CBC-MAC;
 * the data is encrypted with counter blocks 1, 2, ... and the MAC with
 * counter block 0.  With AES-NI the CBC-MAC step and the counter block of
 * the same 16 bytes go through the rounds together (aes_ni.c).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

#define CCM_AAD_MAX 0xfeffu /* the 2-byte AAD length encoding */

int crypto_ccm_setkey(struct crypto_ccm_ctx *c, const uint8_t *key,
		      size_t key_len, size_t mic_len)
{
	if (mic_len < 4 || mic_len > 16 || (mic_len & 1))
		return -EINVAL;
	if (!cr_alg_usable(CRYPTO80211_ALG_CCM))
		return -EOPNOTSUPP;
	c->mic_len = (uint32_t)mic_len;
	return crypto_aes_setkey(&c->aes, key, key_len);
}

void crypto_ccm_clear(struct crypto_ccm_ctx *c)
{
	crypto_wipe(c, sizeof(*c));
}

struct ccm_run {
	const struct crypto_aes_key *k;
	int simd;
};

static void ccm_enc1(const struct ccm_run *r, uint8_t *out, const uint8_t *in)
{
	if (r->simd)
		cr_simd_run(cr_ni_enc_block(r->k->rk, r->k->nrounds, out, in));
	else
		cr_aes_enc_generic(r->k->rk, r->k->nrounds, out, in);
}

/* mac = E(mac ^ block) for one block */
static void ccm_mac1(const struct ccm_run *r, uint8_t mac[16],
		     const uint8_t *blk)
{
	if (r->simd) {
		cr_simd_run(cr_ni_cbcmac(r->k->rk, r->k->nrounds, mac, blk, 1));
	} else {
		cr_xor16(mac, blk);
		cr_aes_enc_generic(r->k->rk, r->k->nrounds, mac, mac);
	}
}

/* Full blocks of payload: MAC and counter mode. */
static void ccm_full(const struct ccm_run *r, int enc, uint8_t mac[16],
		     uint8_t ctr[16], uint8_t *data, size_t nblocks)
{
	uint8_t ks[16];

	if (r->simd) {
		while (nblocks) {
			size_t n = nblocks < CR_SIMD_CHUNK / 16 ?
					   nblocks :
					   CR_SIMD_CHUNK / 16;

			if (enc)
				cr_simd_run(cr_ni_ccm_enc(r->k->rk,
							  r->k->nrounds, mac,
							  ctr, data, n));
			else
				cr_simd_run(cr_ni_ccm_dec(r->k->rk,
							  r->k->nrounds, mac,
							  ctr, data, n));
			data += 16 * n;
			nblocks -= n;
		}
		return;
	}
	for (; nblocks; nblocks--, data += 16) {
		cr_aes_enc_generic(r->k->rk, r->k->nrounds, ks, ctr);
		cr_inc32(ctr);
		if (enc) {
			cr_xor16(mac, data);
			cr_xor16(data, ks);
		} else {
			cr_xor16(data, ks);
			cr_xor16(mac, data);
		}
		cr_aes_enc_generic(r->k->rk, r->k->nrounds, mac, mac);
	}
	crypto_wipe(ks, sizeof(ks));
}

/* The whole computation; on return `tag' holds the full 16-byte
 * encrypted MAC (the caller uses its first mic_len bytes). */
static int ccm_crypt(const struct crypto_ccm_ctx *c, int enc,
		     const uint8_t *nonce, size_t nonce_len,
		     const uint8_t *aad, size_t aad_len, uint8_t *data,
		     size_t len, uint8_t tag[16])
{
	struct ccm_run r;
	uint8_t mac[16], ctr[16], blk[16], s0[16];
	size_t L, tail;

	if (nonce_len < 7 || nonce_len > 13 || aad_len > CCM_AAD_MAX ||
	    (aad_len && !aad) || (len && !data))
		return -EINVAL;
	L = 15 - nonce_len;
	if (L < 8 && (uint64_t)len >> (8 * L))
		return -EINVAL;

	r.k = &c->aes;
	r.simd = len + aad_len >= CR_SIMD_MIN &&
		 (__atomic_load_n(&cr_accel_on, __ATOMIC_RELAXED) &
		  CRYPTO80211_ACCEL_AESNI) &&
		 cr_simd_begin();
	if (!r.simd)
		cr_aes_prefetch();

	/* B0 */
	mac[0] = (uint8_t)((aad_len ? 0x40 : 0) | ((c->mic_len - 2) / 2) << 3 |
			   (L - 1));
	cr_memcpy(mac + 1, nonce, nonce_len);
	for (size_t i = 0; i < L; i++)
		mac[15 - i] = (uint8_t)((uint64_t)len >> (8 * i));
	ccm_enc1(&r, mac, mac);

	/* AAD: 2-byte length, the bytes, zero padding */
	if (aad_len) {
		size_t fill = 2, off = 0;

		blk[0] = (uint8_t)(aad_len >> 8);
		blk[1] = (uint8_t)aad_len;
		while (off < aad_len) {
			size_t n = 16 - fill;

			if (n > aad_len - off)
				n = aad_len - off;
			cr_memcpy(blk + fill, aad + off, n);
			fill += n;
			off += n;
			if (fill < 16)
				cr_memset(blk + fill, 0, 16 - fill);
			ccm_mac1(&r, mac, blk);
			fill = 0;
		}
	}

	/* counter block 0 encrypts the MAC, data starts at counter 1 */
	ctr[0] = (uint8_t)(L - 1);
	cr_memcpy(ctr + 1, nonce, nonce_len);
	cr_memset(ctr + 1 + nonce_len, 0, L);
	ccm_enc1(&r, s0, ctr);
	ctr[15] = 1;

	ccm_full(&r, enc, mac, ctr, data, len / 16);
	tail = len % 16;
	if (tail) {
		uint8_t *p = data + (len - tail);

		ccm_enc1(&r, blk, ctr); /* key stream */
		if (enc) {
			uint8_t pt[16];

			cr_memset(pt, 0, 16);
			cr_memcpy(pt, p, tail);
			ccm_mac1(&r, mac, pt);
			cr_xor(p, blk, tail);
			crypto_wipe(pt, sizeof(pt));
		} else {
			cr_xor(p, blk, tail);
			cr_memset(blk, 0, 16);
			cr_memcpy(blk, p, tail);
			ccm_mac1(&r, mac, blk);
		}
	}
	if (r.simd)
		cr_simd_end();

	for (int i = 0; i < 16; i++)
		tag[i] = mac[i] ^ s0[i];
	crypto_wipe(mac, sizeof(mac));
	crypto_wipe(s0, sizeof(s0));
	crypto_wipe(blk, sizeof(blk));
	return 0;
}

int crypto_ccm_encrypt(const struct crypto_ccm_ctx *c, const uint8_t *nonce,
		       size_t nonce_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, uint8_t *mic)
{
	uint8_t tag[16];
	int rc = ccm_crypt(c, 1, nonce, nonce_len, aad, aad_len, data, len,
			   tag);

	if (!rc)
		cr_memcpy(mic, tag, c->mic_len);
	crypto_wipe(tag, sizeof(tag));
	return rc;
}

int crypto_ccm_decrypt(const struct crypto_ccm_ctx *c, const uint8_t *nonce,
		       size_t nonce_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, const uint8_t *mic)
{
	uint8_t tag[16];
	int rc = ccm_crypt(c, 0, nonce, nonce_len, aad, aad_len, data, len,
			   tag);

	if (!rc && crypto_memneq(tag, mic, c->mic_len)) {
		crypto_wipe(data, len);
		rc = -EBADMSG;
	}
	crypto_wipe(tag, sizeof(tag));
	return rc;
}
