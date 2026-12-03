/* LikeOS -- GCM and GMAC (NIST SP 800-38D): GCMP-128/256, BIP-GMAC-128/256.
 *
 * H = E(0); J0 = IV | 0^31 | 1 for a 96-bit IV, else GHASH(IV padded |
 * length); the data runs through counter mode from inc32(J0); the tag is
 * E(J0) ^ GHASH(AAD padded | C padded | len(A) | len(C)).
 *
 * setkey stores H^1..H^8 so that PCLMULQDQ can hash eight blocks with one
 * reduction (aes_ni.c).  Counter mode and GHASH are separate passes over
 * each chunk (CR_SIMD_CHUNK bytes, still in the cache for the second).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

int crypto_gcm_setkey(struct crypto_gcm_ctx *c, const uint8_t *key,
		      size_t key_len)
{
	uint8_t hb[16];
	int rc;

	if (!cr_alg_usable(CRYPTO80211_ALG_GCM))
		return -EOPNOTSUPP;
	rc = crypto_aes_setkey(&c->aes, key, key_len);
	if (rc)
		return rc;
	cr_memset(hb, 0, 16);
	crypto_aes_encrypt_block(&c->aes, hb, hb);
	c->h[0][1] = cr_get_be64(hb);
	c->h[0][0] = cr_get_be64(hb + 8);
	for (int i = 1; i < CRYPTO_GCM_HPOWERS; i++)
		cr_gf128_mul(c->h[i], c->h[i - 1], c->h[0]);
	crypto_wipe(hb, sizeof(hb));
	return 0;
}

void crypto_gcm_clear(struct crypto_gcm_ctx *c)
{
	crypto_wipe(c, sizeof(*c));
}

struct gcm_run {
	const struct crypto_gcm_ctx *c;
	int aesni, clmul; /* inside a vector section */
	uint8_t y[16]; /* GHASH state */
	uint8_t buf[16]; /* partial block of a streamed input */
	size_t fill;
};

static void gcm_hash_blocks(struct gcm_run *r, const uint8_t *data,
			    size_t nblocks)
{
	while (nblocks) {
		size_t n;

		if (!r->clmul) {
			cr_ghash_generic(r->c->h[0], r->y, data, nblocks);
			return;
		}
		n = nblocks < CR_SIMD_CHUNK / 16 ? nblocks : CR_SIMD_CHUNK / 16;
		cr_simd_run(cr_clmul_ghash(r->c->h, r->y, data, n));
		data += 16 * n;
		nblocks -= n;
	}
}

/* Hash a byte string that is zero padded at its end only (AAD as one
 * stream of parts, then padding). */
static void gcm_hash_stream(struct gcm_run *r, const uint8_t *p, size_t len)
{
	if (r->fill) {
		size_t n = 16 - r->fill;

		if (n > len)
			n = len;
		if (p)
			cr_memcpy(r->buf + r->fill, p, n);
		else
			cr_memset(r->buf + r->fill, 0, n);
		r->fill += n;
		len -= n;
		if (p)
			p += n;
		if (r->fill < 16)
			return;
		gcm_hash_blocks(r, r->buf, 1);
		r->fill = 0;
	}
	if (p) {
		gcm_hash_blocks(r, p, len / 16);
		p += len & ~(size_t)15;
	} else {
		cr_memset(r->buf, 0, 16);
		for (size_t i = len / 16; i; i--)
			gcm_hash_blocks(r, r->buf, 1);
	}
	len %= 16;
	if (len) {
		if (p)
			cr_memcpy(r->buf, p, len);
		else
			cr_memset(r->buf, 0, len);
		r->fill = len;
	}
}

static void gcm_hash_pad(struct gcm_run *r)
{
	if (r->fill) {
		cr_memset(r->buf + r->fill, 0, 16 - r->fill);
		gcm_hash_blocks(r, r->buf, 1);
		r->fill = 0;
	}
}

static void gcm_enc1(const struct gcm_run *r, uint8_t *out, const uint8_t *in)
{
	const struct crypto_aes_key *k = &r->c->aes;

	if (r->aesni)
		cr_simd_run(cr_ni_enc_block(k->rk, k->nrounds, out, in));
	else
		cr_aes_enc_generic(k->rk, k->nrounds, out, in);
}

static void gcm_ctr(const struct gcm_run *r, uint8_t ctr[16], uint8_t *data,
		    size_t nblocks)
{
	const struct crypto_aes_key *k = &r->c->aes;
	uint8_t ks[16];

	if (r->aesni) {
		cr_simd_run(cr_ni_ctr32(k->rk, k->nrounds, ctr, data, nblocks));
		return;
	}
	for (; nblocks; nblocks--, data += 16) {
		cr_aes_enc_generic(k->rk, k->nrounds, ks, ctr);
		cr_inc32(ctr);
		cr_xor16(data, ks);
	}
	crypto_wipe(ks, sizeof(ks));
}

static void gcm_begin(struct gcm_run *r, const struct crypto_gcm_ctx *c,
		      size_t total)
{
	unsigned int acc = __atomic_load_n(&cr_accel_on, __ATOMIC_RELAXED);

	r->c = c;
	r->fill = 0;
	cr_memset(r->y, 0, 16);
	r->aesni = r->clmul = 0;
	if (total >= CR_SIMD_MIN &&
	    (acc & (CRYPTO80211_ACCEL_AESNI | CRYPTO80211_ACCEL_PCLMUL)) &&
	    cr_simd_begin()) {
		r->aesni = !!(acc & CRYPTO80211_ACCEL_AESNI);
		r->clmul = !!(acc & CRYPTO80211_ACCEL_PCLMUL);
	}
	if (!r->aesni)
		cr_aes_prefetch();
}

static void gcm_end(struct gcm_run *r)
{
	if (r->aesni || r->clmul)
		cr_simd_end();
	crypto_wipe(r->y, sizeof(r->y));
	crypto_wipe(r->buf, sizeof(r->buf));
}

/* J0 from the IV (in a run whose GHASH state is still empty). */
static void gcm_j0(struct gcm_run *r, const uint8_t *iv, size_t iv_len,
		   uint8_t j0[16])
{
	uint8_t lb[16];

	if (iv_len == 12) {
		cr_memcpy(j0, iv, 12);
		j0[12] = j0[13] = j0[14] = 0;
		j0[15] = 1;
		return;
	}
	gcm_hash_stream(r, iv, iv_len);
	gcm_hash_pad(r);
	cr_memset(lb, 0, 8);
	cr_put_be64(lb + 8, (uint64_t)iv_len * 8);
	gcm_hash_blocks(r, lb, 1);
	cr_copy16(j0, r->y);
	cr_memset(r->y, 0, 16);
}

/* Final GHASH block and the tag. */
static void gcm_tag(struct gcm_run *r, const uint8_t j0[16], uint64_t alen,
		    uint64_t clen, uint8_t tag[16])
{
	uint8_t lb[16], s[16];

	cr_put_be64(lb, alen * 8);
	cr_put_be64(lb + 8, clen * 8);
	gcm_hash_blocks(r, lb, 1);
	gcm_enc1(r, s, j0);
	for (int i = 0; i < 16; i++)
		tag[i] = r->y[i] ^ s[i];
	crypto_wipe(s, sizeof(s));
}

static int gcm_crypt(const struct crypto_gcm_ctx *c, int enc,
		     const uint8_t *iv, size_t iv_len, const uint8_t *aad,
		     size_t aad_len, uint8_t *data, size_t len, uint8_t tag[16])
{
	struct gcm_run r;
	uint8_t j0[16], ctr[16];
	size_t tail;

	if (!iv_len || !iv || (aad_len && !aad) || (len && !data) ||
	    (uint64_t)len > 0xfffffffe0ull)
		return -EINVAL;
	gcm_begin(&r, c, len + aad_len);
	gcm_j0(&r, iv, iv_len, j0);
	gcm_hash_stream(&r, aad, aad_len);
	gcm_hash_pad(&r);

	cr_copy16(ctr, j0);
	cr_inc32(ctr);
	tail = len % 16;
	for (size_t done = 0; done < len - tail;) {
		size_t n = len - tail - done;

		if (n > CR_SIMD_CHUNK)
			n = CR_SIMD_CHUNK;
		if (enc) {
			gcm_ctr(&r, ctr, data + done, n / 16);
			gcm_hash_blocks(&r, data + done, n / 16);
		} else {
			gcm_hash_blocks(&r, data + done, n / 16);
			gcm_ctr(&r, ctr, data + done, n / 16);
		}
		done += n;
	}
	if (tail) {
		uint8_t *p = data + (len - tail);
		uint8_t ks[16];

		gcm_enc1(&r, ks, ctr);
		if (!enc)
			gcm_hash_stream(&r, p, tail);
		cr_xor(p, ks, tail);
		if (enc)
			gcm_hash_stream(&r, p, tail);
		gcm_hash_pad(&r);
		crypto_wipe(ks, sizeof(ks));
	}
	gcm_tag(&r, j0, aad_len, len, tag);
	gcm_end(&r);
	crypto_wipe(j0, sizeof(j0));
	crypto_wipe(ctr, sizeof(ctr));
	return 0;
}

int crypto_gcm_encrypt(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		       size_t iv_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, uint8_t *tag)
{
	return gcm_crypt(c, 1, iv, iv_len, aad, aad_len, data, len, tag);
}

int crypto_gcm_decrypt(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		       size_t iv_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, const uint8_t *tag)
{
	uint8_t t[16];
	int rc = gcm_crypt(c, 0, iv, iv_len, aad, aad_len, data, len, t);

	if (!rc && crypto_memneq(t, tag, 16)) {
		crypto_wipe(data, len);
		rc = -EBADMSG;
	}
	crypto_wipe(t, sizeof(t));
	return rc;
}

int crypto_gmac(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		size_t iv_len, const struct crypto_buf *parts,
		unsigned int nparts, uint8_t tag[16])
{
	struct gcm_run r;
	uint8_t j0[16];
	uint64_t total = 0;

	if (!iv_len || !iv || (nparts && !parts))
		return -EINVAL;
	for (unsigned int i = 0; i < nparts; i++)
		total += parts[i].len;
	gcm_begin(&r, c, (size_t)total);
	gcm_j0(&r, iv, iv_len, j0);
	for (unsigned int i = 0; i < nparts; i++)
		gcm_hash_stream(&r, (const uint8_t *)parts[i].p, parts[i].len);
	gcm_hash_pad(&r);
	gcm_tag(&r, j0, total, 0, tag);
	gcm_end(&r);
	crypto_wipe(j0, sizeof(j0));
	return 0;
}
