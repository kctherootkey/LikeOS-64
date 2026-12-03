/* LikeOS -- SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

/* First 32 bits of the fractional parts of the cube roots of the first
 * 64 primes (FIPS 180-4 4.2.2). */
static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
	0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_block(uint32_t h[8], const uint8_t *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, hh;

	for (int i = 0; i < 16; i++)
		w[i] = cr_get_be32(p + 4 * i);
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = cr_ror32(w[i - 15], 7) ^ cr_ror32(w[i - 15], 18) ^
			      (w[i - 15] >> 3);
		uint32_t s1 = cr_ror32(w[i - 2], 17) ^ cr_ror32(w[i - 2], 19) ^
			      (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0];
	b = h[1];
	c = h[2];
	d = h[3];
	e = h[4];
	f = h[5];
	g = h[6];
	hh = h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = cr_ror32(e, 6) ^ cr_ror32(e, 11) ^ cr_ror32(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = hh + S1 + ch + sha256_k[i] + w[i];
		uint32_t S0 = cr_ror32(a, 2) ^ cr_ror32(a, 13) ^ cr_ror32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;

		hh = g;
		g = f;
		f = e;
		e = d + t1;
		d = c;
		c = b;
		b = a;
		a = t1 + t2;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
	h[5] += f;
	h[6] += g;
	h[7] += hh;
	crypto_wipe(w, sizeof(w));
}

void crypto_sha256_init(struct crypto_sha256_state *s)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372,
					0xa54ff53a, 0x510e527f, 0x9b05688c,
					0x1f83d9ab, 0x5be0cd19 };

	for (int i = 0; i < 8; i++)
		s->h[i] = iv[i];
	s->count = 0;
}

void crypto_sha256_update(struct crypto_sha256_state *s, const void *data,
			  size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t fill = (size_t)(s->count & 63);

	s->count += len;
	if (fill) {
		size_t n = 64 - fill;

		if (n > len) {
			cr_memcpy(s->buf + fill, p, len);
			return;
		}
		cr_memcpy(s->buf + fill, p, n);
		sha256_block(s->h, s->buf);
		p += n;
		len -= n;
	}
	for (; len >= 64; len -= 64, p += 64)
		sha256_block(s->h, p);
	cr_memcpy(s->buf, p, len);
}

void crypto_sha256_final(struct crypto_sha256_state *s, uint8_t out[32])
{
	uint64_t bits = s->count * 8;
	size_t fill = (size_t)(s->count & 63);

	s->buf[fill++] = 0x80;
	if (fill > 56) {
		cr_memset(s->buf + fill, 0, 64 - fill);
		sha256_block(s->h, s->buf);
		fill = 0;
	}
	cr_memset(s->buf + fill, 0, 56 - fill);
	cr_put_be64(s->buf + 56, bits);
	sha256_block(s->h, s->buf);
	for (int i = 0; i < 8; i++)
		cr_put_be32(out + 4 * i, s->h[i]);
	crypto_wipe(s, sizeof(*s));
}

void crypto_sha256(const void *data, size_t len, uint8_t out[32])
{
	struct crypto_sha256_state s;

	crypto_sha256_init(&s);
	crypto_sha256_update(&s, data, len);
	crypto_sha256_final(&s, out);
}

void crypto_hmac_sha256_init(struct crypto_hmac_sha256_state *s,
			     const uint8_t *key, size_t key_len)
{
	uint8_t k[64];

	cr_memset(k, 0, sizeof(k));
	if (key_len > 64)
		crypto_sha256(key, key_len, k);
	else
		cr_memcpy(k, key, key_len);
	for (int i = 0; i < 64; i++)
		k[i] ^= 0x36;
	crypto_sha256_init(&s->inner);
	crypto_sha256_update(&s->inner, k, 64);
	for (int i = 0; i < 64; i++)
		k[i] ^= 0x36 ^ 0x5c;
	crypto_sha256_init(&s->outer);
	crypto_sha256_update(&s->outer, k, 64);
	crypto_wipe(k, sizeof(k));
}

void crypto_hmac_sha256_update(struct crypto_hmac_sha256_state *s,
			       const void *data, size_t len)
{
	crypto_sha256_update(&s->inner, data, len);
}

void crypto_hmac_sha256_final(struct crypto_hmac_sha256_state *s,
			      uint8_t out[32])
{
	uint8_t d[32];

	crypto_sha256_final(&s->inner, d);
	crypto_sha256_update(&s->outer, d, 32);
	crypto_sha256_final(&s->outer, out);
	crypto_wipe(d, sizeof(d));
	crypto_wipe(s, sizeof(*s));
}

void crypto_hmac_sha256(const uint8_t *key, size_t key_len, const void *data,
			size_t len, uint8_t out[32])
{
	struct crypto_hmac_sha256_state s;

	crypto_hmac_sha256_init(&s, key, key_len);
	crypto_hmac_sha256_update(&s, data, len);
	crypto_hmac_sha256_final(&s, out);
}
