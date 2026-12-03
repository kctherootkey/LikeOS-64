/* LikeOS -- cipher library internals (kernel/crypto, not for other users).
 *
 * The sources build in two environments: the kernel (the WIFI block of the
 * Makefile) and the host harness (host/test-wifi.sh crypto, -DCRYPTO80211_HOST,
 * plain libc).  Everything environment-specific is here.
 *
 * Borrowing the vector unit (the kernel is built integer-only, -mno-sse):
 *
 *   cr_simd_begin()  kernel_fpu_begin() when kernel_fpu_usable() says this
 *                    CPU is not inside a kernel FPU section already (the code
 *                    an interrupt came in on, or a caller); returns 0 and
 *                    the generic code runs otherwise.  The section raises
 *                    the preemption gate and must not sleep.
 *   cr_simd_run()    one vector routine.  Calls are limited to
 *                    CR_SIMD_CHUNK bytes and keep no state in registers
 *                    between two calls (state lives in memory).
 *   cr_simd_end()    kernel_fpu_end().
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KERNEL_CRYPTO_CR_LOCAL_H
#define KERNEL_CRYPTO_CR_LOCAL_H

#include "crypto80211.h"

#ifdef CRYPTO80211_HOST
#include <string.h>
#include <stdio.h>
#define EINVAL 22
#define EIO 5
#define EBADMSG 74
#define EOPNOTSUPP 95
#define cr_log(...) printf(__VA_ARGS__)
static inline void cr_memcpy(void *d, const void *s, size_t n)
{
	if (n)
		memcpy(d, s, n);
}
static inline void cr_memset(void *d, int c, size_t n)
{
	if (n)
		memset(d, c, n);
}
#else
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h> /* errno values */
#include <kernel/ke/percpu.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#define cr_log(...) kprintf(__VA_ARGS__)
/* The kernel has no memcpy symbol: the code below never lets the compiler
 * synthesise one (no large aggregate copies or initialisers). */
static inline void cr_memcpy(void *d, const void *s, size_t n)
{
	if (n)
		mm_memcpy(d, s, n);
}
static inline void cr_memset(void *d, int c, size_t n)
{
	if (n)
		mm_memset(d, c, n);
}
#endif

#define CR_UNUSED __attribute__((unused))

/* ---- byte order ---- */
static inline uint32_t cr_get_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}
static inline void cr_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}
static inline uint32_t cr_get_le32(const uint8_t *p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[1] << 8 | p[0];
}
static inline void cr_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}
static inline uint64_t cr_get_be64(const uint8_t *p)
{
	return (uint64_t)cr_get_be32(p) << 32 | cr_get_be32(p + 4);
}
static inline void cr_put_be64(uint8_t *p, uint64_t v)
{
	cr_put_be32(p, (uint32_t)(v >> 32));
	cr_put_be32(p + 4, (uint32_t)v);
}
static inline uint32_t cr_rol32(uint32_t v, unsigned int n)
{
	return (v << n) | (v >> ((32 - n) & 31));
}
static inline uint32_t cr_ror32(uint32_t v, unsigned int n)
{
	return (v >> n) | (v << ((32 - n) & 31));
}
static inline void cr_xor(uint8_t *d, const uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n; i++)
		d[i] ^= s[i];
}
/* 16-byte XOR through 64-bit words (byte copies, no alignment needed;
 * the compiler turns these into plain moves). */
static inline void cr_xor16(uint8_t *d, const uint8_t *s)
{
	uint64_t a0, a1, b0, b1;

	__builtin_memcpy(&a0, d, 8);
	__builtin_memcpy(&a1, d + 8, 8);
	__builtin_memcpy(&b0, s, 8);
	__builtin_memcpy(&b1, s + 8, 8);
	a0 ^= b0;
	a1 ^= b1;
	__builtin_memcpy(d, &a0, 8);
	__builtin_memcpy(d + 8, &a1, 8);
}
static inline void cr_copy16(uint8_t *d, const uint8_t *s)
{
	uint64_t a0, a1;

	__builtin_memcpy(&a0, s, 8);
	__builtin_memcpy(&a1, s + 8, 8);
	__builtin_memcpy(d, &a0, 8);
	__builtin_memcpy(d + 8, &a1, 8);
}
/* inc32 of a counter block (big-endian last word). */
static inline void cr_inc32(uint8_t ctr[16])
{
	cr_put_be32(ctr + 12, cr_get_be32(ctr + 12) + 1);
}

/* ---- algorithm health and acceleration (selftest.c) ---- */
extern unsigned int cr_alg_broken; /* bit per enum crypto80211_alg */
extern unsigned int cr_accel_on; /* CRYPTO80211_ACCEL_* in use */

static inline int cr_alg_usable(enum crypto80211_alg a)
{
	return !(__atomic_load_n(&cr_alg_broken, __ATOMIC_RELAXED) &
		 (1u << a));
}

/* ---- generic AES (aes.c) ---- */
/* Te0[x]: bytes 2S(x), S(x), S(x), 3S(x) (little-endian word) */
extern const uint32_t cr_te0[256];
void cr_aes_expand_enc(uint32_t *rk, const uint8_t *key, size_t key_len);
void cr_aes_enc_generic(const uint32_t *rk, unsigned int nr, uint8_t *out,
			const uint8_t *in);
void cr_aes_prefetch(void);
int cr_aes_nrounds(size_t key_len);

/* ---- Michael over the bytes alone (tkip.c) ---- */
void cr_michael_raw(const uint8_t key[8], const uint8_t *data, size_t len,
		    uint8_t mic[8]);

/* ---- generic GHASH (ghash.c): y = (y ^ block) * H, per block ---- */
void cr_ghash_generic(const uint64_t h[2], uint8_t y[16], const uint8_t *data,
		      size_t nblocks);
/* r = a * b in GF(2^128), working form { lo, hi } */
void cr_gf128_mul(uint64_t r[2], const uint64_t a[2], const uint64_t b[2]);

/* ---- vector routines (aes_ni.c; only inside cr_simd_begin/end, through
 * cr_simd_run) ---- */
void cr_ni_expand_enc(uint32_t *rk, const uint8_t *key, size_t key_len);
void cr_ni_enc_block(const uint32_t *rk, unsigned int nr, uint8_t *out,
		     const uint8_t *in);
/* data ^= E(ctr), E(ctr+1), ... over nblocks full blocks; ctr advanced */
void cr_ni_ctr32(const uint32_t *rk, unsigned int nr, uint8_t ctr[16],
		 uint8_t *data, size_t nblocks);
/* CBC-MAC: mac = E(mac ^ block) over nblocks */
void cr_ni_cbcmac(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		  const uint8_t *data, size_t nblocks);
/* CCM on full blocks: MAC over the plaintext, CTR from ctr; ctr and mac
 * updated */
void cr_ni_ccm_enc(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		   uint8_t ctr[16], uint8_t *data, size_t nblocks);
void cr_ni_ccm_dec(const uint32_t *rk, unsigned int nr, uint8_t mac[16],
		   uint8_t ctr[16], uint8_t *data, size_t nblocks);
/* GHASH over nblocks with the H powers of the context */
void cr_clmul_ghash(const uint64_t (*h)[2], uint8_t y[16],
		    const uint8_t *data, size_t nblocks);

/* Bytes per vector call (~1-2 us). */
#define CR_SIMD_CHUNK 2048u
/* Below this many bytes the FPU save/restore costs more than it buys. */
#define CR_SIMD_MIN 64u

#ifdef CRYPTO80211_HOST
static inline int cr_simd_begin(void)
{
	return 1;
}
static inline void cr_simd_end(void)
{
}
#define cr_simd_run(call) \
	do {              \
		call;     \
	} while (0)
#else
int cr_simd_begin(void);
void cr_simd_end(void);
#define cr_simd_run(call) \
	do {              \
		call;     \
	} while (0)
#endif

#endif /* KERNEL_CRYPTO_CR_LOCAL_H */
