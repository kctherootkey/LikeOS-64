/* LikeOS -- CMAC (NIST SP 800-38B, RFC 4493): BIP-CMAC-128 and -256.
 *
 * K1 = dbl(E(0)), K2 = dbl(K1); the last block is XORed with K1 when it is
 * complete, else padded 10* and XORed with K2.  The message is given in
 * parts (the BIP AAD, the frame body, a zeroed MIC field) and streamed
 * through one 16-byte buffer.  Management frames are short: this runs the
 * generic cipher only (the FPU save would cost more than the AES).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

static void cmac_dbl(uint8_t out[16], const uint8_t in[16])
{
	uint8_t carry = in[0] >> 7;

	for (int i = 0; i < 15; i++)
		out[i] = (uint8_t)(in[i] << 1 | in[i + 1] >> 7);
	/* constant time: the reduction mask without a branch */
	out[15] = (uint8_t)(in[15] << 1) ^ (uint8_t)(0x87 & (0u - carry));
}

int crypto_cmac_setkey(struct crypto_cmac_ctx *c, const uint8_t *key,
		       size_t key_len)
{
	uint8_t l[16];
	int rc;

	if (!cr_alg_usable(CRYPTO80211_ALG_CMAC))
		return -EOPNOTSUPP;
	rc = crypto_aes_setkey(&c->aes, key, key_len);
	if (rc)
		return rc;
	cr_memset(l, 0, 16);
	crypto_aes_encrypt_block(&c->aes, l, l);
	cmac_dbl(c->k1, l);
	cmac_dbl(c->k2, c->k1);
	crypto_wipe(l, sizeof(l));
	return 0;
}

void crypto_cmac_clear(struct crypto_cmac_ctx *c)
{
	crypto_wipe(c, sizeof(*c));
}

void crypto_cmac(const struct crypto_cmac_ctx *c,
		 const struct crypto_buf *parts, unsigned int nparts,
		 uint8_t mac[16])
{
	const uint32_t *rk = c->aes.rk;
	unsigned int nr = c->aes.nrounds;
	uint8_t x[16], buf[16];
	size_t fill = 0;

	cr_aes_prefetch();
	cr_memset(x, 0, 16);
	for (unsigned int i = 0; i < nparts; i++) {
		const uint8_t *p = (const uint8_t *)parts[i].p;
		size_t len = parts[i].len;

		while (len) {
			size_t n;

			/* a full buffer is processed only once more input
			 * follows: the last block is special */
			if (fill == 16) {
				cr_xor16(x, buf);
				cr_aes_enc_generic(rk, nr, x, x);
				fill = 0;
			}
			n = 16 - fill;
			if (n > len)
				n = len;
			if (p) {
				cr_memcpy(buf + fill, p, n);
				p += n;
			} else {
				cr_memset(buf + fill, 0, n);
			}
			fill += n;
			len -= n;
		}
	}
	if (fill == 16) {
		cr_xor16(buf, c->k1);
	} else {
		buf[fill] = 0x80;
		cr_memset(buf + fill + 1, 0, 15 - fill);
		cr_xor16(buf, c->k2);
	}
	cr_xor16(x, buf);
	cr_aes_enc_generic(rk, nr, mac, x);
	crypto_wipe(x, sizeof(x));
	crypto_wipe(buf, sizeof(buf));
}
