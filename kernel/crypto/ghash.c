/* LikeOS -- generic GHASH (GCM's universal hash over GF(2^128)).
 *
 * Constant time: no tables indexed by key or data.  A 64x64 carry-less
 * product is computed with ordinary integer multiplications on operands
 * split into four interleaved bit classes (every fourth bit), which keeps
 * the carries of each class out of its own result bits; the high half of
 * the product comes from the same routine on bit-reversed operands.
 *
 * Working form of a block: the 16 bytes read as one big-endian 128-bit
 * number, kept as { low 64 bits, high 64 bits }.  In that form GCM's
 * bit-reflected field elements multiply as plain carry-less integers,
 * except that the product comes out one bit short (shifted right by one);
 * it is shifted back and then reduced modulo x^128 + x^7 + x^2 + x + 1,
 * folding the low 128 bits into the high ones in two 64-bit steps.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

/* Low 64 bits of the carry-less product. */
static uint64_t bmul64(uint64_t x, uint64_t y)
{
	const uint64_t m0 = 0x1111111111111111ull, m1 = 0x2222222222222222ull,
		       m2 = 0x4444444444444444ull, m3 = 0x8888888888888888ull;
	uint64_t x0 = x & m0, x1 = x & m1, x2 = x & m2, x3 = x & m3;
	uint64_t y0 = y & m0, y1 = y & m1, y2 = y & m2, y3 = y & m3;
	uint64_t z0, z1, z2, z3;

	z0 = (x0 * y0) ^ (x1 * y3) ^ (x2 * y2) ^ (x3 * y1);
	z1 = (x0 * y1) ^ (x1 * y0) ^ (x2 * y3) ^ (x3 * y2);
	z2 = (x0 * y2) ^ (x1 * y1) ^ (x2 * y0) ^ (x3 * y3);
	z3 = (x0 * y3) ^ (x1 * y2) ^ (x2 * y1) ^ (x3 * y0);
	return (z0 & m0) | (z1 & m1) | (z2 & m2) | (z3 & m3);
}

static uint64_t rev64(uint64_t x)
{
	x = ((x >> 1) & 0x5555555555555555ull) |
	    ((x & 0x5555555555555555ull) << 1);
	x = ((x >> 2) & 0x3333333333333333ull) |
	    ((x & 0x3333333333333333ull) << 2);
	x = ((x >> 4) & 0x0f0f0f0f0f0f0f0full) |
	    ((x & 0x0f0f0f0f0f0f0f0full) << 4);
	x = ((x >> 8) & 0x00ff00ff00ff00ffull) |
	    ((x & 0x00ff00ff00ff00ffull) << 8);
	x = ((x >> 16) & 0x0000ffff0000ffffull) |
	    ((x & 0x0000ffff0000ffffull) << 16);
	return (x >> 32) | (x << 32);
}

/* 64x64 -> 128 carry-less: { lo, hi } */
static void clmul64(uint64_t x, uint64_t y, uint64_t *lo, uint64_t *hi)
{
	*lo = bmul64(x, y);
	*hi = rev64(bmul64(rev64(x), rev64(y))) >> 1;
}

void cr_gf128_mul(uint64_t r[2], const uint64_t a[2], const uint64_t b[2])
{
	uint64_t a0, a1, b0, b1, c0, c1;
	uint64_t z0, z1, z2, z3;

	/* Karatsuba */
	clmul64(a[0], b[0], &a0, &a1);
	clmul64(a[1], b[1], &b0, &b1);
	clmul64(a[0] ^ a[1], b[0] ^ b[1], &c0, &c1);
	c0 ^= a0 ^ b0;
	c1 ^= a1 ^ b1;
	z0 = a0;
	z1 = a1 ^ c0;
	z2 = b0 ^ c1;
	z3 = b1;
	/* the product of two reflected operands is one bit short */
	z3 = (z3 << 1) | (z2 >> 63);
	z2 = (z2 << 1) | (z1 >> 63);
	z1 = (z1 << 1) | (z0 >> 63);
	z0 <<= 1;
	/* reduce: x^128 = x^7 + x^2 + x + 1, reflected */
	z2 ^= z0 ^ (z0 >> 1) ^ (z0 >> 2) ^ (z0 >> 7);
	z1 ^= (z0 << 63) ^ (z0 << 62) ^ (z0 << 57);
	z3 ^= z1 ^ (z1 >> 1) ^ (z1 >> 2) ^ (z1 >> 7);
	z2 ^= (z1 << 63) ^ (z1 << 62) ^ (z1 << 57);
	r[0] = z2;
	r[1] = z3;
}

void cr_ghash_generic(const uint64_t h[2], uint8_t y[16], const uint8_t *data,
		      size_t nblocks)
{
	uint64_t acc[2];

	acc[1] = cr_get_be64(y);
	acc[0] = cr_get_be64(y + 8);
	for (; nblocks; nblocks--, data += 16) {
		acc[1] ^= cr_get_be64(data);
		acc[0] ^= cr_get_be64(data + 8);
		cr_gf128_mul(acc, acc, h);
	}
	cr_put_be64(y, acc[1]);
	cr_put_be64(y + 8, acc[0]);
}
