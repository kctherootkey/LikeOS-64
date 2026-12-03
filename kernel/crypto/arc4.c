/* LikeOS -- ARC4 (the RC4 stream cipher of WEP and TKIP) and the WEP
 * payload step: RC4 over data | ICV, the ICV being the CRC-32 of the data
 * (little endian).  The CRC-32 is the wireless compat layer's crc32_le().
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

/* kernel/dev/nic/wireless/compat/wl_crc.c */
uint32_t crc32_le(uint32_t crc, const void *p, size_t len);

int arc4_setkey(struct arc4_ctx *ctx, const uint8_t *in_key,
		unsigned int key_len)
{
	uint8_t j = 0;

	if (key_len < ARC4_MIN_KEY_SIZE || key_len > ARC4_MAX_KEY_SIZE)
		return -EINVAL;
	for (unsigned int i = 0; i < 256; i++)
		ctx->S[i] = (uint8_t)i;
	for (unsigned int i = 0, k = 0; i < 256; i++) {
		uint8_t a = ctx->S[i];

		j = (uint8_t)(j + a + in_key[k]);
		ctx->S[i] = ctx->S[j];
		ctx->S[j] = a;
		if (++k == key_len)
			k = 0;
	}
	ctx->x = 0;
	ctx->y = 0;
	return 0;
}

void arc4_crypt(struct arc4_ctx *ctx, uint8_t *out, const uint8_t *in,
		unsigned int len)
{
	uint8_t *S = ctx->S;
	uint8_t x = ctx->x, y = ctx->y;

	for (unsigned int n = 0; n < len; n++) {
		uint8_t a, b;

		x = (uint8_t)(x + 1);
		a = S[x];
		y = (uint8_t)(y + a);
		b = S[y];
		S[x] = b;
		S[y] = a;
		out[n] = in[n] ^ S[(uint8_t)(a + b)];
	}
	ctx->x = x;
	ctx->y = y;
}

static int wep_key_ok(const uint8_t *rc4key, size_t key_len)
{
	return rc4key && key_len >= 1 && key_len <= ARC4_MAX_KEY_SIZE;
}

void crypto_wep_encrypt(const uint8_t *rc4key, size_t key_len, uint8_t *data,
			size_t len)
{
	struct arc4_ctx ctx;
	uint32_t icv;

	if (!wep_key_ok(rc4key, key_len))
		return;
	icv = ~crc32_le(~0u, data, len);
	cr_put_le32(data + len, icv);
	arc4_setkey(&ctx, rc4key, (unsigned int)key_len);
	arc4_crypt(&ctx, data, data, (unsigned int)(len + CRYPTO_WEP_ICV_LEN));
	crypto_wipe(&ctx, sizeof(ctx));
}

int crypto_wep_decrypt(const uint8_t *rc4key, size_t key_len, uint8_t *data,
		       size_t len)
{
	struct arc4_ctx ctx;
	uint8_t icv[CRYPTO_WEP_ICV_LEN];
	size_t plen;

	if (!wep_key_ok(rc4key, key_len) || len < CRYPTO_WEP_ICV_LEN ||
	    len > 0xffffffffu)
		return -EINVAL;
	plen = len - CRYPTO_WEP_ICV_LEN;
	arc4_setkey(&ctx, rc4key, (unsigned int)key_len);
	arc4_crypt(&ctx, data, data, (unsigned int)len);
	crypto_wipe(&ctx, sizeof(ctx));
	cr_put_le32(icv, ~crc32_le(~0u, data, plen));
	if (crypto_memneq(icv, data + plen, CRYPTO_WEP_ICV_LEN)) {
		crypto_wipe(data, len);
		return -EBADMSG;
	}
	return 0;
}
