/* LikeOS -- cipher library bring-up: CPU feature detection, the vector
 * unit gate (cr_simd_begin/end, crypto_simd_usable), and the known-answer
 * self-tests run once at wireless bring-up.
 *
 * Self-test policy: a generic algorithm that fails its known answer is
 * disabled (its setkey returns -EOPNOTSUPP, crypto80211_alg_ok() says 0);
 * an accelerated routine that disagrees with the (already tested) generic
 * code disables that acceleration.  Logged, never fatal.  Keys and data of
 * the tests are public test vectors; nothing secret is logged anywhere.
 *
 * Vectors: FIPS-197 C.1-C.3, IEEE 802.11 CCMP/GCMP/BIP test frames (the
 * Annex test vectors), RFC 4493, RFC 6229, RFC 4231, FIPS 180-4 examples.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

unsigned int cr_alg_broken;
unsigned int cr_accel_on;
static unsigned int cr_accel_tested; /* passed the self-test */
static int cr_init_state; /* 0 not run, 1 running, 2 done */

/* ------------------------------------------------------------------ */
/* CPU features and the vector-unit gate                                */
/* ------------------------------------------------------------------ */
static unsigned int cr_cpu_accel(void)
{
	uint32_t a = 1, b, c = 0, d;
	unsigned int r = 0;

	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	/* the vector file is built for SSSE3 + SSE4.1 as well */
	if (!(c & (1u << 9)) || !(c & (1u << 19)))
		return 0;
	if (c & (1u << 25))
		r |= CRYPTO80211_ACCEL_AESNI;
	if (c & (1u << 1))
		r |= CRYPTO80211_ACCEL_PCLMUL;
	return r;
}

#ifndef CRYPTO80211_HOST
extern int g_smp_initialized; /* kernel/ke/sched.c: per-CPU areas exist */

/* See cr_local.h for the rules. */
int cr_simd_begin(void)
{
	if (!__atomic_load_n(&g_smp_initialized, __ATOMIC_ACQUIRE) ||
	    !kernel_fpu_usable())
		return 0;
	kernel_fpu_begin();
	return 1;
}

void cr_simd_end(void)
{
	kernel_fpu_end();
}

int crypto_simd_usable(void)
{
	return __atomic_load_n(&cr_accel_on, __ATOMIC_RELAXED) &&
	       __atomic_load_n(&g_smp_initialized, __ATOMIC_ACQUIRE) &&
	       kernel_fpu_usable();
}
#else
int crypto_simd_usable(void)
{
	return __atomic_load_n(&cr_accel_on, __ATOMIC_RELAXED) != 0;
}
#endif

int crypto80211_alg_ok(enum crypto80211_alg alg)
{
	if ((unsigned int)alg >= CRYPTO80211_ALG_COUNT)
		return 0;
	return cr_alg_usable(alg);
}

unsigned int crypto80211_accel(void)
{
	return __atomic_load_n(&cr_accel_on, __ATOMIC_RELAXED);
}

unsigned int crypto80211_accel_limit(unsigned int mask)
{
	unsigned int v = mask & cr_accel_tested;

	__atomic_store_n(&cr_accel_on, v, __ATOMIC_RELAXED);
	return v;
}

/* ------------------------------------------------------------------ */
/* Known answers                                                        */
/* ------------------------------------------------------------------ */
static const uint8_t kat_aes_pt[16] = {
	0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
	0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
};
static const uint8_t kat_aes_ct[3][16] = {
	{ 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
	  0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a },
	{ 0xdd, 0xa9, 0x7c, 0xa4, 0x86, 0x4c, 0xdf, 0xe0,
	  0x6e, 0xaf, 0x70, 0xa0, 0xec, 0x0d, 0x71, 0x91 },
	{ 0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf,
	  0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 },
};

/* IEEE 802.11 CCMP test MPDU (TK, PN B5039776E70C) */
static const uint8_t kat_ccmp_tk[16] = {
	0xc9, 0x7c, 0x1f, 0x67, 0xce, 0x37, 0x11, 0x85,
	0x51, 0x4a, 0x8a, 0x19, 0xf2, 0xbd, 0xd5, 0x2f,
};
static const uint8_t kat_ccmp_hdr[24] = {
	0x08, 0x48, 0xc3, 0x2c, 0x0f, 0xd2, 0xe1, 0x28, 0xa5, 0x7c, 0x50, 0x30,
	0xf1, 0x84, 0x44, 0x08, 0xab, 0xae, 0xa5, 0xb8, 0xfc, 0xba, 0x80, 0x33,
};
static const uint8_t kat_ccmp_pt[20] = {
	0xf8, 0xba, 0x1a, 0x55, 0xd0, 0x2f, 0x85, 0xae, 0x96, 0x7b,
	0xb6, 0x2f, 0xb6, 0xcd, 0xa8, 0xeb, 0x7e, 0x78, 0xa0, 0x50,
};
static const uint8_t kat_ccmp_ct[28] = {
	0xf3, 0xd0, 0xa2, 0xfe, 0x9a, 0x3d, 0xbf, 0x23, 0x42, 0xa6,
	0x43, 0xe4, 0x32, 0x46, 0xe8, 0x0c, 0x3c, 0x04, 0xd0, 0x19,
	0x78, 0x45, 0xce, 0x0b, 0x16, 0xf9, 0x76, 0x23,
};
/* the same frame with CCMP-256 (TK | 00..0f) */
static const uint8_t kat_ccmp256_ct[36] = {
	0x6d, 0x15, 0x5d, 0x88, 0x32, 0x66, 0x82, 0x56, 0xd6, 0xa9, 0x2b, 0x78,
	0xe1, 0x1d, 0x8e, 0x54, 0x49, 0x5d, 0xd1, 0x74, 0x80, 0xaa, 0x56, 0xc9,
	0x49, 0x2e, 0x88, 0x2b, 0x97, 0x64, 0x2f, 0x80, 0xd5, 0x0f, 0xe9, 0x7b,
};

/* IEEE 802.11 GCMP test MPDU #2 (QoS data, PN 00895F5F2B08) */
static const uint8_t kat_gcmp_hdr[26] = {
	0x88, 0x48, 0x0b, 0x00, 0x0f, 0xd2, 0xe1, 0x28, 0xa5,
	0x7c, 0x50, 0x30, 0xf1, 0x84, 0x44, 0x08, 0x50, 0x30,
	0xf1, 0x84, 0x44, 0x08, 0x80, 0x33, 0x03, 0x00,
};
static const uint8_t kat_gcmp_ct[40 + 16] = {
	0x60, 0xe9, 0x70, 0x0c, 0xc4, 0xd4, 0x0a, 0xc6, 0xd2, 0x88, 0xb2, 0x01,
	0xc3, 0x8f, 0x5b, 0xf0, 0x8b, 0x80, 0x74, 0x42, 0x64, 0x0a, 0x15, 0x96,
	0xe5, 0xdb, 0xda, 0xd4, 0x1d, 0x1f, 0x36, 0x23, 0xf4, 0x5d, 0x7a, 0x12,
	0xdb, 0x7a, 0xfb, 0x23, 0xde, 0xf6, 0x19, 0xc2, 0xa3, 0x74, 0xb6, 0xdf,
	0x66, 0xff, 0xa5, 0x3b, 0x6c, 0x69, 0xd7, 0x9e,
};

/* IEEE 802.11 BIP test: broadcast Deauthentication, IPN 4, key ID 4 */
static const uint8_t kat_bip_igtk[32] = {
	0x4e, 0xa9, 0x54, 0x3e, 0x09, 0xcf, 0x2b, 0x1e, 0xca, 0x66, 0xff,
	0xc5, 0x8b, 0xde, 0xcb, 0xcf, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
	0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};
static const uint8_t kat_bip_hdr[24] = {
	0xc0, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00,
};
/* reason code 2, then the MME up to its MIC field */
static const uint8_t kat_bip_cmac_body[12] = {
	0x02, 0x00, 0x4c, 0x10, 0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kat_bip_gmac_body[12] = {
	0x02, 0x00, 0x4c, 0x18, 0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t kat_bip_cmac128_mic[8] = {
	0x48, 0xdf, 0xbf, 0xa7, 0xb8, 0x27, 0x88, 0x72,
};
static const uint8_t kat_bip_gmac256_mic[16] = {
	0x23, 0xbe, 0x59, 0xdc, 0xc7, 0x02, 0x2e, 0xe3,
	0x83, 0x62, 0x7e, 0xbb, 0x10, 0x17, 0xdd, 0xfc,
};

/* RFC 4493 example 3 (40 bytes) */
static const uint8_t kat_cmac_key[16] = {
	0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
	0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
};
static const uint8_t kat_cmac_msg[40] = {
	0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d,
	0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a, 0xae, 0x2d, 0x8a, 0x57,
	0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf,
	0x8e, 0x51, 0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11,
};
static const uint8_t kat_cmac_mac[16] = {
	0xdf, 0xa6, 0x67, 0x47, 0xde, 0x9a, 0xe6, 0x30,
	0x30, 0xca, 0x32, 0x61, 0x14, 0x97, 0xc8, 0x27,
};

/* RFC 6229, 40-bit key, key stream offset 0 */
static const uint8_t kat_arc4_key[5] = { 0x01, 0x02, 0x03, 0x04, 0x05 };
static const uint8_t kat_arc4_ks[16] = {
	0xb2, 0x39, 0x63, 0x05, 0xf0, 0x3d, 0xc0, 0x27,
	0xcc, 0xc3, 0x52, 0x4a, 0x0a, 0x11, 0x18, 0xa8,
};

/* WEP: IV fb 02 02 | 40-bit key 01..05 over "LikeOS WEP known answer" */
static const uint8_t kat_wep_key[8] = { 0xfb, 0x02, 0x02, 0x01,
					0x02, 0x03, 0x04, 0x05 };
static const char kat_wep_pt[] = "LikeOS WEP known answer";
static const uint8_t kat_wep_ct[23 + 4] = {
	0x43, 0x36, 0x8a, 0xb3, 0x63, 0x0a, 0x5a, 0xe6, 0x15,
	0xda, 0xf7, 0xe6, 0xd4, 0x7e, 0xc4, 0x65, 0xd3, 0x4b,
	0x75, 0xa5, 0x58, 0x68, 0x39, 0x02, 0xac, 0x48, 0xb7,
};

/* TKIP key mixing test vector 1 (TK 00..0f, TA 10 22 33 44 55 66,
 * IV32 0, IV16 0) */
static const uint8_t kat_tkip_ta[6] = { 0x10, 0x22, 0x33, 0x44, 0x55, 0x66 };
static const uint16_t kat_tkip_p1k[5] = { 0x3dd2, 0x016e, 0x76f4, 0x8697,
					  0xb2e8 };
static const uint8_t kat_tkip_rc4[16] = {
	0x00, 0x20, 0x00, 0x33, 0xea, 0x8d, 0x2f, 0x60,
	0xca, 0x6d, 0x13, 0x74, 0x23, 0x4a, 0x66, 0x0b,
};

/* Michael: key d55e100510128986 over "Michael" */
static const uint8_t kat_mich_key[8] = { 0xd5, 0x5e, 0x10, 0x05,
					 0x10, 0x12, 0x89, 0x86 };
static const uint8_t kat_mich_mic[8] = { 0x0a, 0x94, 0x2b, 0x12,
					 0x4e, 0xca, 0xa5, 0x46 };

static const uint8_t kat_sha256_abc[32] = {
	0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
	0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
	0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
};
/* RFC 4231 test case 2 */
static const uint8_t kat_hmac_tc2[32] = {
	0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24,
	0x26, 0x08, 0x95, 0x75, 0xc7, 0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27,
	0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
};

/* scratch for the tests (init runs once, on one thread) */
static union {
	struct crypto_aes_ctx aes;
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	struct crypto_cmac_ctx cmac;
	struct arc4_ctx arc4;
} kt_ctx;
static uint8_t kt_buf[640], kt_ref[640];
static uint8_t kt_key[32];

static int kat_aes(void)
{
	int bad = 0;

	for (unsigned int i = 0; i < 32; i++)
		kt_key[i] = (uint8_t)i;
	for (int v = 0; v < 3; v++) {
		uint8_t out[16];

		if (aes_expandkey(&kt_ctx.aes, kt_key, 16 + 8 * v))
			return 1;
		aes_encrypt(&kt_ctx.aes, out, kat_aes_pt);
		bad |= crypto_memneq(out, kat_aes_ct[v], 16);
		aes_decrypt(&kt_ctx.aes, out, out);
		bad |= crypto_memneq(out, kat_aes_pt, 16);
	}
	crypto_wipe(&kt_ctx, sizeof(kt_ctx));
	return bad;
}

static int kat_ccm_one(const uint8_t *key, size_t key_len, size_t mic_len,
		       const uint8_t *expect)
{
	uint8_t aad[CRYPTO80211_AAD_MAX], nonce[13];
	size_t aad_len = crypto80211_ccmp_aad(kat_ccmp_hdr, 24, 0, aad);
	int bad = 0;

	if (aad_len != 22 ||
	    crypto80211_ccmp_nonce(kat_ccmp_hdr, 24, 0xb5039776e70cull, nonce))
		return 1;
	if (crypto_ccm_setkey(&kt_ctx.ccm, key, key_len, mic_len))
		return 1;
	cr_memcpy(kt_buf, kat_ccmp_pt, 20);
	crypto_ccm_encrypt(&kt_ctx.ccm, nonce, 13, aad, aad_len, kt_buf, 20,
			   kt_buf + 20);
	bad |= crypto_memneq(kt_buf, expect, 20 + mic_len);
	bad |= crypto_ccm_decrypt(&kt_ctx.ccm, nonce, 13, aad, aad_len, kt_buf,
				  20, kt_buf + 20) != 0;
	bad |= crypto_memneq(kt_buf, kat_ccmp_pt, 20);
	kt_buf[20] ^= 1; /* a bad MIC must be refused */
	bad |= crypto_ccm_decrypt(&kt_ctx.ccm, nonce, 13, aad, aad_len, kt_buf,
				  20, kt_buf + 20) != -EBADMSG;
	crypto_ccm_clear(&kt_ctx.ccm);
	return bad;
}

static int kat_ccm(void)
{
	cr_memcpy(kt_key, kat_ccmp_tk, 16);
	for (unsigned int i = 0; i < 16; i++)
		kt_key[16 + i] = (uint8_t)i;
	return kat_ccm_one(kt_key, 16, 8, kat_ccmp_ct) |
	       kat_ccm_one(kt_key, 32, 16, kat_ccmp256_ct);
}

static int kat_gcm(void)
{
	uint8_t aad[CRYPTO80211_AAD_MAX], nonce[12], tag[16];
	struct crypto_buf parts[3];
	size_t aad_len = crypto80211_ccmp_aad(kat_gcmp_hdr, 26, 0, aad);
	int bad = 0;

	if (aad_len != 24 ||
	    crypto80211_gcmp_nonce(kat_gcmp_hdr, 26, 0x00895f5f2b08ull, nonce) ||
	    crypto_gcm_setkey(&kt_ctx.gcm, kat_ccmp_tk, 16))
		return 1;
	for (unsigned int i = 0; i < 40; i++)
		kt_buf[i] = (uint8_t)i;
	crypto_gcm_encrypt(&kt_ctx.gcm, nonce, 12, aad, aad_len, kt_buf, 40,
			   kt_buf + 40);
	bad |= crypto_memneq(kt_buf, kat_gcmp_ct, 56);
	bad |= crypto_gcm_decrypt(&kt_ctx.gcm, nonce, 12, aad, aad_len, kt_buf,
				  40, kt_buf + 40) != 0;
	for (unsigned int i = 0; i < 40; i++)
		bad |= kt_buf[i] != i;
	kt_buf[0] ^= 0x80;
	bad |= crypto_gcm_decrypt(&kt_ctx.gcm, nonce, 12, aad, aad_len, kt_buf,
				  40, kt_buf + 40) != -EBADMSG;
	crypto_gcm_clear(&kt_ctx.gcm);

	/* BIP-GMAC-256 */
	if (crypto_gcm_setkey(&kt_ctx.gcm, kat_bip_igtk, 32) ||
	    crypto80211_bip_aad(kat_bip_hdr, 24, aad) ||
	    crypto80211_gcmp_nonce(kat_bip_hdr, 24, 4, nonce))
		return 1;
	parts[0].p = aad;
	parts[0].len = CRYPTO80211_BIP_AAD_LEN;
	parts[1].p = kat_bip_gmac_body;
	parts[1].len = sizeof(kat_bip_gmac_body);
	parts[2].p = NULL;
	parts[2].len = 16;
	crypto_gmac(&kt_ctx.gcm, nonce, 12, parts, 3, tag);
	bad |= crypto_memneq(tag, kat_bip_gmac256_mic, 16);
	crypto_gcm_clear(&kt_ctx.gcm);
	return bad;
}

static int kat_cmac(void)
{
	uint8_t aad[CRYPTO80211_BIP_AAD_LEN], mac[16];
	struct crypto_buf parts[3];
	int bad = 0;

	if (crypto_cmac_setkey(&kt_ctx.cmac, kat_cmac_key, 16))
		return 1;
	parts[0].p = kat_cmac_msg;
	parts[0].len = 40;
	crypto_cmac(&kt_ctx.cmac, parts, 1, mac);
	bad |= crypto_memneq(mac, kat_cmac_mac, 16);
	/* BIP-CMAC-128 */
	if (crypto_cmac_setkey(&kt_ctx.cmac, kat_bip_igtk, 16) ||
	    crypto80211_bip_aad(kat_bip_hdr, 24, aad))
		return 1;
	parts[0].p = aad;
	parts[0].len = sizeof(aad);
	parts[1].p = kat_bip_cmac_body;
	parts[1].len = sizeof(kat_bip_cmac_body);
	parts[2].p = NULL;
	parts[2].len = 8;
	crypto_cmac(&kt_ctx.cmac, parts, 3, mac);
	bad |= crypto_memneq(mac, kat_bip_cmac128_mic, 8);
	crypto_cmac_clear(&kt_ctx.cmac);
	return bad;
}

static int kat_arc4(void)
{
	int bad;

	cr_memset(kt_buf, 0, 16);
	if (arc4_setkey(&kt_ctx.arc4, kat_arc4_key, 5))
		return 1;
	arc4_crypt(&kt_ctx.arc4, kt_buf, kt_buf, 16);
	bad = crypto_memneq(kt_buf, kat_arc4_ks, 16);
	crypto_wipe(&kt_ctx, sizeof(kt_ctx));
	return bad;
}

static int kat_wep(void)
{
	int bad;

	cr_memcpy(kt_buf, kat_wep_pt, 23);
	crypto_wep_encrypt(kat_wep_key, 8, kt_buf, 23);
	bad = crypto_memneq(kt_buf, kat_wep_ct, 27);
	bad |= crypto_wep_decrypt(kat_wep_key, 8, kt_buf, 27) != 0;
	bad |= crypto_memneq(kt_buf, kat_wep_pt, 23);
	cr_memcpy(kt_buf, kat_wep_ct, 27);
	kt_buf[26] ^= 0x10;
	bad |= crypto_wep_decrypt(kat_wep_key, 8, kt_buf, 27) != -EBADMSG;
	return bad;
}

static int kat_tkip(void)
{
	uint16_t p1k[5];
	uint8_t rc4[16];
	int bad = 0;

	for (unsigned int i = 0; i < 16; i++)
		kt_key[i] = (uint8_t)i;
	crypto_tkip_phase1(kt_key, kat_tkip_ta, 0, p1k);
	for (int i = 0; i < 5; i++)
		bad |= p1k[i] != kat_tkip_p1k[i];
	crypto_tkip_phase2(kt_key, p1k, 0, rc4);
	bad |= crypto_memneq(rc4, kat_tkip_rc4, 16);
	return bad;
}

static int kat_michael(void)
{
	uint8_t mic[8];

	cr_michael_raw(kat_mich_key, (const uint8_t *)"Michael", 7, mic);
	return crypto_memneq(mic, kat_mich_mic, 8);
}

static int kat_sha256(void)
{
	uint8_t d[32];
	int bad;

	crypto_sha256("abc", 3, d);
	bad = crypto_memneq(d, kat_sha256_abc, 32);
	crypto_hmac_sha256((const uint8_t *)"Jefe", 4,
			   "what do ya want for nothing?", 28, d);
	bad |= crypto_memneq(d, kat_hmac_tc2, 32);
	return bad;
}

/* ------------------------------------------------------------------ */
/* Accelerated paths against the (tested) generic code                  */
/* ------------------------------------------------------------------ */
static void kt_fill(uint8_t *p, size_t n, uint32_t seed)
{
	for (size_t i = 0; i < n; i++) {
		seed = seed * 1103515245u + 12345u;
		p[i] = (uint8_t)(seed >> 16);
	}
}

static unsigned int test_aesni(void)
{
	static uint32_t rk_g[60], rk_v[60];
	uint8_t c1[16], c2[16], m1[16], m2[16];
	int bad = 0;

	if (!cr_simd_begin())
		return 0;
	kt_fill(kt_key, 32, 7);
	for (size_t kl = 16; kl <= 32; kl += 8) {
		unsigned int nr = (unsigned int)cr_aes_nrounds(kl);

		cr_aes_expand_enc(rk_g, kt_key, kl);
		cr_simd_run(cr_ni_expand_enc(rk_v, kt_key, kl));
		bad |= crypto_memneq(rk_g, rk_v, 16 * (nr + 1));

		/* block */
		cr_aes_enc_generic(rk_g, nr, m1, kat_aes_pt);
		cr_simd_run(cr_ni_enc_block(rk_v, nr, m2, kat_aes_pt));
		bad |= crypto_memneq(m1, m2, 16);

		/* CTR: 8-way and single blocks, a counter crossing 2^32 */
		kt_fill(kt_ref, 23 * 16, (uint32_t)kl);
		cr_memcpy(kt_buf, kt_ref, 23 * 16);
		kt_fill(c1, 16, 3);
		c1[12] = c1[13] = c1[14] = 0xff;
		c1[15] = 0xf9;
		cr_memcpy(c2, c1, 16);
		for (int i = 0; i < 23; i++) {
			cr_aes_enc_generic(rk_g, nr, m1, c1);
			cr_inc32(c1);
			cr_xor16(kt_ref + 16 * i, m1);
		}
		cr_simd_run(cr_ni_ctr32(rk_v, nr, c2, kt_buf, 23));
		bad |= crypto_memneq(kt_buf, kt_ref, 23 * 16) |
		       crypto_memneq(c1, c2, 16);

		/* CBC-MAC */
		cr_memset(m1, 0, 16);
		cr_memset(m2, 0, 16);
		for (int i = 0; i < 5; i++) {
			cr_xor16(m1, kt_ref + 16 * i);
			cr_aes_enc_generic(rk_g, nr, m1, m1);
		}
		cr_simd_run(cr_ni_cbcmac(rk_v, nr, m2, kt_ref, 5));
		bad |= crypto_memneq(m1, m2, 16);

		/* CCM full blocks, both directions */
		cr_memcpy(kt_buf, kt_ref, 9 * 16);
		cr_memset(m1, 0x5a, 16);
		cr_memset(m2, 0x5a, 16);
		kt_fill(c1, 16, 9);
		cr_memcpy(c2, c1, 16);
		for (int i = 0; i < 9; i++) {
			uint8_t ks[16];

			cr_xor16(m1, kt_ref + 16 * i);
			cr_aes_enc_generic(rk_g, nr, m1, m1);
			cr_aes_enc_generic(rk_g, nr, ks, c1);
			cr_inc32(c1);
			cr_xor16(kt_ref + 16 * i, ks);
		}
		cr_simd_run(cr_ni_ccm_enc(rk_v, nr, m2, c2, kt_buf, 9));
		bad |= crypto_memneq(kt_buf, kt_ref, 9 * 16) |
		       crypto_memneq(m1, m2, 16) | crypto_memneq(c1, c2, 16);
		cr_memset(m2, 0x5a, 16);
		kt_fill(c2, 16, 9);
		cr_simd_run(cr_ni_ccm_dec(rk_v, nr, m2, c2, kt_buf, 9));
		bad |= crypto_memneq(m1, m2, 16) | crypto_memneq(c1, c2, 16);
	}
	cr_simd_end();
	crypto_wipe(rk_g, sizeof(rk_g));
	crypto_wipe(rk_v, sizeof(rk_v));
	return bad ? 0 : CRYPTO80211_ACCEL_AESNI;
}

static unsigned int test_pclmul(void)
{
	uint8_t y1[16], y2[16];
	int bad = 0;

	kt_fill(kt_key, 16, 11);
	cr_memset(kt_ctx.gcm.h, 0, sizeof(kt_ctx.gcm.h));
	kt_ctx.gcm.h[0][0] = cr_get_be64(kt_key + 8);
	kt_ctx.gcm.h[0][1] = cr_get_be64(kt_key);
	for (int i = 1; i < CRYPTO_GCM_HPOWERS; i++)
		cr_gf128_mul(kt_ctx.gcm.h[i], kt_ctx.gcm.h[i - 1],
			     kt_ctx.gcm.h[0]);
	kt_fill(kt_ref, 19 * 16, 12);
	kt_fill(y1, 16, 13);
	cr_memcpy(y2, y1, 16);
	cr_ghash_generic(kt_ctx.gcm.h[0], y1, kt_ref, 19);
	if (!cr_simd_begin())
		return 0;
	cr_simd_run(cr_clmul_ghash(kt_ctx.gcm.h, y2, kt_ref, 19));
	cr_simd_end();
	bad |= crypto_memneq(y1, y2, 16);
	crypto_wipe(&kt_ctx, sizeof(kt_ctx));
	return bad ? 0 : CRYPTO80211_ACCEL_PCLMUL;
}

/* End to end through the public calls: accelerated == generic (CCM, then
 * GCM over the CCM output, 597 bytes: chunks, 8-way and single blocks, a
 * tail), and back. */
static int test_modes_e2e(unsigned int accel)
{
	static struct crypto_ccm_ctx ccm;
	static struct crypto_gcm_ctx gcm;
	uint8_t t1[24], t2[24], nonce[13];
	int bad = 0;

	kt_fill(kt_key, 32, 21);
	kt_fill(nonce, 13, 22);

	crypto80211_accel_limit(0);
	if (crypto_ccm_setkey(&ccm, kt_key, 16, 8) ||
	    crypto_gcm_setkey(&gcm, kt_key, 32))
		return 1;
	kt_fill(kt_buf, 597, 23);
	crypto_ccm_encrypt(&ccm, nonce, 13, kt_key, 30, kt_buf, 597, t1);
	crypto_gcm_encrypt(&gcm, nonce, 12, kt_key, 30, kt_buf, 597, t1 + 8);

	crypto80211_accel_limit(accel);
	kt_fill(kt_ref, 597, 23);
	crypto_ccm_encrypt(&ccm, nonce, 13, kt_key, 30, kt_ref, 597, t2);
	crypto_gcm_encrypt(&gcm, nonce, 12, kt_key, 30, kt_ref, 597, t2 + 8);
	bad |= crypto_memneq(t1, t2, 24) | crypto_memneq(kt_buf, kt_ref, 597);
	bad |= crypto_gcm_decrypt(&gcm, nonce, 12, kt_key, 30, kt_ref, 597,
				  t2 + 8) != 0;
	bad |= crypto_ccm_decrypt(&ccm, nonce, 13, kt_key, 30, kt_ref, 597,
				  t2) != 0;
	kt_fill(kt_buf, 597, 23);
	bad |= crypto_memneq(kt_buf, kt_ref, 597);
	crypto_ccm_clear(&ccm);
	crypto_gcm_clear(&gcm);
	return bad;
}

/* ------------------------------------------------------------------ */
static const struct {
	enum crypto80211_alg alg;
	const char *name;
	int (*fn)(void);
} cr_kats[] = {
	{ CRYPTO80211_ALG_AES, "AES", kat_aes },
	{ CRYPTO80211_ALG_CCM, "CCM", kat_ccm },
	{ CRYPTO80211_ALG_GCM, "GCM", kat_gcm },
	{ CRYPTO80211_ALG_CMAC, "CMAC", kat_cmac },
	{ CRYPTO80211_ALG_ARC4, "ARC4", kat_arc4 },
	{ CRYPTO80211_ALG_WEP, "WEP", kat_wep },
	{ CRYPTO80211_ALG_TKIP, "TKIP", kat_tkip },
	{ CRYPTO80211_ALG_MICHAEL, "Michael", kat_michael },
	{ CRYPTO80211_ALG_SHA256, "SHA-256", kat_sha256 },
};

int crypto80211_init(void)
{
	int expect = 0, failed = 0;
	unsigned int cpu, ok = 0;

	if (!__atomic_compare_exchange_n(&cr_init_state, &expect, 1, 0,
					 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return 0;

	/* generic first, with every acceleration off */
	__atomic_store_n(&cr_accel_on, 0, __ATOMIC_RELAXED);
	for (unsigned int i = 0; i < sizeof(cr_kats) / sizeof(cr_kats[0]);
	     i++) {
		if (cr_kats[i].fn()) {
			__atomic_fetch_or(&cr_alg_broken, 1u << cr_kats[i].alg,
					  __ATOMIC_RELAXED);
			cr_log("crypto80211: %s self-test FAILED: disabled\n",
			       cr_kats[i].name);
			failed = 1;
		}
	}

	cpu = cr_cpu_accel();
	if (cr_alg_usable(CRYPTO80211_ALG_AES)) {
		if (cpu & CRYPTO80211_ACCEL_AESNI)
			ok |= test_aesni();
		if (cpu & CRYPTO80211_ACCEL_PCLMUL)
			ok |= test_pclmul();
		if (ok) {
			cr_accel_tested = ok;
			if (cr_alg_usable(CRYPTO80211_ALG_CCM) &&
			    cr_alg_usable(CRYPTO80211_ALG_GCM) &&
			    test_modes_e2e(ok))
				ok = 0;
		}
		if ((cpu & ~ok) != 0) {
			cr_log("crypto80211: accelerated self-test FAILED "
			       "(cpu %x, passed %x): generic code used\n",
			       cpu, ok);
			failed = 1;
		}
	}
	cr_accel_tested = ok;
	crypto80211_accel_limit(ok);
	crypto_wipe(&kt_ctx, sizeof(kt_ctx));
	crypto_wipe(kt_buf, sizeof(kt_buf));
	crypto_wipe(kt_ref, sizeof(kt_ref));
	crypto_wipe(kt_key, sizeof(kt_key));

	cr_log("crypto80211: self-test %s; AES-NI %s, PCLMULQDQ %s\n",
	       failed ? "had failures" : "passed",
	       (ok & CRYPTO80211_ACCEL_AESNI) ? "on" : "off",
	       (ok & CRYPTO80211_ACCEL_PCLMUL) ? "on" : "off");
	__atomic_store_n(&cr_init_state, 2, __ATOMIC_RELEASE);
	return failed ? -EIO : 0;
}

int wl_init_crypto80211(void)
{
	/* failures are logged and handled by disabling; never a reason to
	 * hold up the rest of the wireless bring-up */
	(void)crypto80211_init();
	return 0;
}
