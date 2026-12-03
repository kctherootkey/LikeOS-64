/* LikeOS -- the vector routines of the cipher library: AES-NI (block,
 * key schedule, CTR, CBC-MAC, CCM) and PCLMULQDQ (GHASH).
 *
 * This file alone is compiled with SSE/SSSE3/SSE4.1/AES/PCLMUL code
 * generation enabled (the Makefile's WIFI_CRYPTO_SIMD_CFLAGS), so the
 * compiler may use vector registers anywhere in it: every function here
 * is called only between cr_simd_begin() and cr_simd_end() (through
 * cr_simd_run, see cr_local.h), and nothing else lives in this file.  All state goes in and out through memory.
 *
 * GHASH works on blocks byte-reversed into 128-bit integers (the GCM
 * "reflected" bit order then makes the carry-less product come out
 * shifted right by one bit): four 64x64 products (Karatsuba: three),
 * accumulated unreduced over up to eight blocks against H^8..H^1, then one
 * shift and one reduction modulo x^128 + x^7 + x^2 + x + 1, the same fold
 * as the generic code in ghash.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

typedef long long v2di __attribute__((vector_size(16)));
typedef long long v2di_u
	__attribute__((vector_size(16), aligned(1), may_alias));
typedef int v4si __attribute__((vector_size(16)));
typedef char v16qi __attribute__((vector_size(16)));

#define LOADU(p) (*(const v2di_u *)(const void *)(p))
#define STOREU(p, v) (*(v2di_u *)(void *)(p) = (v))
#define AESENC(x, k) __builtin_ia32_aesenc128((x), (k))
#define AESENCLAST(x, k) __builtin_ia32_aesenclast128((x), (k))
#define CLMUL(a, b, imm) __builtin_ia32_pclmulqdq128((a), (b), (imm))
#define SLLQ(v, n) __builtin_ia32_psllqi128((v), (n))
#define SRLQ(v, n) __builtin_ia32_psrlqi128((v), (n))
/* whole-register byte shifts; the builtins take a bit count */
#define SLLDQ8(v) __builtin_ia32_pslldqi128((v), 64)
#define SRLDQ8(v) __builtin_ia32_psrldqi128((v), 64)
#define SWAPQ(v) ((v2di)__builtin_ia32_pshufd((v4si)(v), 0x4e))

static inline v2di bswap128(v2di v)
{
	const v16qi m = { 15, 14, 13, 12, 11, 10, 9, 8,
			  7, 6, 5, 4, 3, 2, 1, 0 };

	return (v2di)__builtin_ia32_pshufb128((v16qi)v, m);
}

/* Counter in working form: byte-reversed, so lane 0 of the 32-bit view
 * is the big-endian inc32 field as a number. */
static inline v2di ctr_add(v2di c, int n)
{
	const v4si inc = { n, 0, 0, 0 };

	return (v2di)((v4si)c + inc);
}

static inline void load_keys(v2di *k, const uint32_t *rk, unsigned int nr)
{
	for (unsigned int i = 0; i <= nr; i++)
		k[i] = LOADU(rk + 4 * i);
}

static inline v2di enc1(const v2di *k, unsigned int nr, v2di x)
{
	x ^= k[0];
	for (unsigned int i = 1; i < nr; i++)
		x = AESENC(x, k[i]);
	return AESENCLAST(x, k[nr]);
}

/* ---- key schedule: AESKEYGENASSIST as the SubWord primitive ---- */
static inline uint32_t sub_word(uint32_t w)
{
	/* dword 1 = w; the result's dword 0 is SubWord(dword 1) */
	v2di v = { (long long)((uint64_t)w << 32), 0 };

	v = __builtin_ia32_aeskeygenassist128(v, 0);
	return (uint32_t)(uint64_t)v[0];
}

void cr_ni_expand_enc(uint32_t *rk, const uint8_t *key, size_t key_len)
{
	unsigned int nk = (unsigned int)key_len / 4;
	unsigned int total = 4 * ((unsigned int)cr_aes_nrounds(key_len) + 1);
	uint32_t rcon = 1;

	for (unsigned int i = 0; i < nk; i++)
		rk[i] = cr_get_le32(key + 4 * i);
	for (unsigned int i = nk; i < total; i++) {
		uint32_t t = rk[i - 1];

		if (i % nk == 0) {
			t = sub_word(cr_ror32(t, 8)) ^ rcon;
			rcon = (rcon << 1) ^ ((rcon >> 7) * 0x11b);
		} else if (nk > 6 && i % nk == 4) {
			t = sub_word(t);
		}
		rk[i] = rk[i - nk] ^ t;
	}
}

void cr_ni_enc_block(const uint32_t *rk, unsigned int nr, uint8_t *out,
		     const uint8_t *in)
{
	v2di k[15];

	load_keys(k, rk, nr);
	STOREU(out, enc1(k, nr, LOADU(in)));
}

/* ---- CTR, eight blocks in flight ---- */
void cr_ni_ctr32(const uint32_t *rk, unsigned int nr, uint8_t ctr[16],
		 uint8_t *data, size_t nblocks)
{
	v2di k[15], c;

	load_keys(k, rk, nr);
	c = bswap128(LOADU(ctr));
	while (nblocks >= 8) {
		v2di b[8];

#pragma GCC unroll 8
		for (int j = 0; j < 8; j++)
			b[j] = bswap128(ctr_add(c, j)) ^ k[0];
		c = ctr_add(c, 8);
		for (unsigned int i = 1; i < nr; i++) {
#pragma GCC unroll 8
			for (int j = 0; j < 8; j++)
				b[j] = AESENC(b[j], k[i]);
		}
#pragma GCC unroll 8
		for (int j = 0; j < 8; j++) {
			b[j] = AESENCLAST(b[j], k[nr]);
			STOREU(data + 16 * j, LOADU(data + 16 * j) ^ b[j]);
		}
		data += 128;
		nblocks -= 8;
	}
	while (nblocks) {
		v2di b = enc1(k, nr, bswap128(c));

		c = ctr_add(c, 1);
		STOREU(data, LOADU(data) ^ b);
		data += 16;
		nblocks--;
	}
	STOREU(ctr, bswap128(c));
}

/* ---- CBC-MAC and CCM ---- */
void cr_ni_cbcmac(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		  const uint8_t *data, size_t nblocks)
{
	v2di k[15], m;

	load_keys(k, rk, nr);
	m = LOADU(mac);
	for (; nblocks; nblocks--, data += 16)
		m = enc1(k, nr, m ^ LOADU(data));
	STOREU(mac, m);
}

/* The MAC chain is serial; the counter block of the same step runs
 * through the rounds next to it. */
void cr_ni_ccm_enc(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		   uint8_t ctr[16], uint8_t *data, size_t nblocks)
{
	v2di k[15], m, c;

	load_keys(k, rk, nr);
	m = LOADU(mac);
	c = bswap128(LOADU(ctr));
	for (; nblocks; nblocks--, data += 16) {
		v2di p = LOADU(data);
		v2di s = bswap128(c) ^ k[0];

		c = ctr_add(c, 1);
		m = m ^ p ^ k[0];
		for (unsigned int i = 1; i < nr; i++) {
			m = AESENC(m, k[i]);
			s = AESENC(s, k[i]);
		}
		m = AESENCLAST(m, k[nr]);
		s = AESENCLAST(s, k[nr]);
		STOREU(data, p ^ s);
	}
	STOREU(mac, m);
	STOREU(ctr, bswap128(c));
}

/* Decrypting, the MAC of block i needs its plaintext first: the key
 * stream of block i + 1 is computed next to the MAC step of block i. */
void cr_ni_ccm_dec(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		   uint8_t ctr[16], uint8_t *data, size_t nblocks)
{
	v2di k[15], m, c, s;

	if (!nblocks)
		return;
	load_keys(k, rk, nr);
	m = LOADU(mac);
	c = bswap128(LOADU(ctr));
	s = enc1(k, nr, bswap128(c));
	c = ctr_add(c, 1);
	for (;;) {
		v2di p = LOADU(data) ^ s;

		STOREU(data, p);
		data += 16;
		m = m ^ p ^ k[0];
		if (--nblocks == 0) {
			for (unsigned int i = 1; i < nr; i++)
				m = AESENC(m, k[i]);
			m = AESENCLAST(m, k[nr]);
			break;
		}
		s = bswap128(c) ^ k[0];
		c = ctr_add(c, 1);
		for (unsigned int i = 1; i < nr; i++) {
			m = AESENC(m, k[i]);
			s = AESENC(s, k[i]);
		}
		m = AESENCLAST(m, k[nr]);
		s = AESENCLAST(s, k[nr]);
	}
	STOREU(mac, m);
	STOREU(ctr, bswap128(c));
}

/* ---- GHASH ---- */
/* Unreduced product accumulators (Karatsuba). */
struct acc {
	v2di lo, hi, mid;
};

static inline void mul_acc(struct acc *a, v2di x, v2di h)
{
	a->lo ^= CLMUL(x, h, 0x00);
	a->hi ^= CLMUL(x, h, 0x11);
	a->mid ^= CLMUL(x ^ SWAPQ(x), h ^ SWAPQ(h), 0x00);
}

/* 256-bit [hi:lo] -> shifted left by one bit -> reduced, as in ghash.c */
static inline v2di reduce(const struct acc *a)
{
	v2di mid = a->mid ^ a->lo ^ a->hi;
	v2di lo = a->lo ^ SLLDQ8(mid);
	v2di hi = a->hi ^ SRLDQ8(mid);
	v2di clo = SRLQ(lo, 63), chi = SRLQ(hi, 63);
	v2di t, u;

	lo = SLLQ(lo, 1) | SLLDQ8(clo);
	hi = SLLQ(hi, 1) | SLLDQ8(chi) | SRLDQ8(clo);
	/* fold the low word into the next, then both into the high half */
	t = SLLQ(lo, 63) ^ SLLQ(lo, 62) ^ SLLQ(lo, 57);
	lo ^= SLLDQ8(t);
	u = SLLQ(lo, 63) ^ SLLQ(lo, 62) ^ SLLQ(lo, 57);
	return hi ^ lo ^ SRLQ(lo, 1) ^ SRLQ(lo, 2) ^ SRLQ(lo, 7) ^ SRLDQ8(u);
}

void cr_clmul_ghash(const uint64_t (*h)[2], uint8_t y[16],
		    const uint8_t *data, size_t nblocks)
{
	v2di hp[CRYPTO_GCM_HPOWERS], acc_y;
	const v2di zero = { 0, 0 };

	for (int i = 0; i < CRYPTO_GCM_HPOWERS; i++)
		hp[i] = LOADU(h[i]);
	acc_y = bswap128(LOADU(y));
	while (nblocks) {
		size_t n = nblocks < 8 ? nblocks : 8;
		struct acc a = { zero, zero, zero };

		/* Y' = (Y ^ X1) H^n ^ X2 H^(n-1) ^ ... ^ Xn H */
		for (size_t j = 0; j < n; j++) {
			v2di x = bswap128(LOADU(data + 16 * j));

			if (j == 0)
				x ^= acc_y;
			mul_acc(&a, x, hp[n - 1 - j]);
		}
		acc_y = reduce(&a);
		data += 16 * n;
		nblocks -= n;
	}
	STOREU(y, bswap128(acc_y));
}
