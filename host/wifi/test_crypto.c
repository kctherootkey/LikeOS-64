/* Host tests of the cipher library (kernel/crypto), host/test-wifi.sh crypto.
 *
 * Built with -DCRYPTO80211_HOST against plain libc, under ASan/UBSan (the
 * `crypto' group) or optimised without sanitizers (`crypto-bench').  The
 * vector-unit gate is a no-op on the host; the accelerated paths are
 * tested when this CPU has AES-NI/PCLMULQDQ.
 *
 *   known answers   every vector of crypto_vectors.h plus the IEEE 802.11
 *                   test frames (CCMP, CCMP-256, GCMP, GCMP-256, BIP-CMAC,
 *                   BIP-GMAC-128/256, TKIP/Michael), TKIP key mixing,
 *                   Michael, RFC 6229 ARC4 -- each with the generic code and
 *                   again with the acceleration
 *   cross-check     generic against accelerated for every length 0..2048,
 *                   random AAD lengths, misaligned buffers, both key sizes
 *   tamper          every single flipped bit of data, AAD and tag must give
 *                   -EBADMSG and a wiped buffer
 *   misc            parameter checks, context wiping, the 802.11 helpers
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/crypto/cr_local.h"
#include "crypto_vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static unsigned long n_checks, n_fail;

#define CHECK(cond, ...)                                                   \
	do {                                                               \
		n_checks++;                                                \
		if (!(cond)) {                                             \
			n_fail++;                                          \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);        \
			printf(__VA_ARGS__);                               \
			printf("\n");                                      \
			if (n_fail > 50)                                   \
				exit(1);                                   \
		}                                                          \
	} while (0)

#define N_ELEM(a) (sizeof(a) / sizeof((a)[0]))

static size_t unhex(const char *s, uint8_t *out, size_t max)
{
	size_t n = strlen(s) / 2;

	if (n > max) {
		printf("vector too long\n");
		exit(1);
	}
	for (size_t i = 0; i < n; i++) {
		unsigned int v;

		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			exit(1);
		out[i] = (uint8_t)v;
	}
	return n;
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}
static void rnd_fill(uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		p[i] = (uint8_t)rng();
}

static int all_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

/* ------------------------------------------------------------------ */
static void t_aes(const char *mode)
{
	for (size_t i = 0; i < N_ELEM(hv_aes); i++) {
		uint8_t k[32], p[16], c[16], o[16];
		size_t kl = unhex(hv_aes[i].key, k, 32);
		struct crypto_aes_ctx ctx;
		struct crypto_aes_key ek;

		unhex(hv_aes[i].pt, p, 16);
		unhex(hv_aes[i].ct, c, 16);
		CHECK(!aes_expandkey(&ctx, k, (unsigned int)kl), "expandkey");
		aes_encrypt(&ctx, o, p);
		CHECK(!memcmp(o, c, 16), "%s AES enc %zu", mode, i);
		aes_decrypt(&ctx, o, c);
		CHECK(!memcmp(o, p, 16), "%s AES dec %zu", mode, i);
		memcpy(o, p, 16);
		aes_encrypt(&ctx, o, o); /* in place */
		CHECK(!memcmp(o, c, 16), "%s AES in place %zu", mode, i);
		CHECK(!crypto_aes_setkey(&ek, k, kl), "setkey");
		CHECK(!memcmp(ek.rk, ctx.key_enc, 16 * (ek.nrounds + 1)),
		      "%s schedules differ %zu", mode, i);
		crypto_aes_encrypt_block(&ek, o, p);
		CHECK(!memcmp(o, c, 16), "%s AES block %zu", mode, i);
	}
}

static void t_ccm_vectors(const char *mode)
{
	static uint8_t k[32], n[16], a[128], p[2400], c[2400], t[16], buf[2400];

	for (size_t i = 0; i < N_ELEM(hv_ccm); i++) {
		struct crypto_ccm_ctx ctx;
		size_t kl = unhex(hv_ccm[i].key, k, sizeof(k));
		size_t nl = unhex(hv_ccm[i].nonce, n, sizeof(n));
		size_t al = unhex(hv_ccm[i].aad, a, sizeof(a));
		size_t pl = unhex(hv_ccm[i].pt, p, sizeof(p));
		size_t tl = unhex(hv_ccm[i].tag, t, sizeof(t));
		uint8_t mic[16];

		unhex(hv_ccm[i].ct, c, sizeof(c));
		CHECK(!crypto_ccm_setkey(&ctx, k, kl, tl), "ccm setkey %zu", i);
		memcpy(buf, p, pl);
		CHECK(!crypto_ccm_encrypt(&ctx, n, nl, a, al, buf, pl, mic),
		      "ccm enc rc");
		CHECK(!memcmp(buf, c, pl) && !memcmp(mic, t, tl),
		      "%s CCM vector %zu", mode, i);
		CHECK(!crypto_ccm_decrypt(&ctx, n, nl, a, al, buf, pl, t),
		      "%s CCM decrypt %zu", mode, i);
		CHECK(!memcmp(buf, p, pl), "%s CCM plaintext %zu", mode, i);
		crypto_ccm_clear(&ctx);
		CHECK(all_zero((uint8_t *)&ctx, sizeof(ctx)), "ccm clear");
	}
}

static void t_gcm_vectors(const char *mode)
{
	static uint8_t k[32], n[64], a[128], p[2400], c[2400], t[16], buf[2400];

	for (size_t i = 0; i < N_ELEM(hv_gcm); i++) {
		struct crypto_gcm_ctx ctx;
		size_t kl = unhex(hv_gcm[i].key, k, sizeof(k));
		size_t nl = unhex(hv_gcm[i].nonce, n, sizeof(n));
		size_t al = unhex(hv_gcm[i].aad, a, sizeof(a));
		size_t pl = unhex(hv_gcm[i].pt, p, sizeof(p));
		uint8_t tag[16];
		struct crypto_buf part;

		unhex(hv_gcm[i].tag, t, sizeof(t));
		unhex(hv_gcm[i].ct, c, sizeof(c));
		CHECK(!crypto_gcm_setkey(&ctx, k, kl), "gcm setkey");
		memcpy(buf, p, pl);
		CHECK(!crypto_gcm_encrypt(&ctx, n, nl, a, al, buf, pl, tag),
		      "gcm enc");
		CHECK(!memcmp(buf, c, pl) && !memcmp(tag, t, 16),
		      "%s GCM vector %zu", mode, i);
		CHECK(!crypto_gcm_decrypt(&ctx, n, nl, a, al, buf, pl, t),
		      "%s GCM decrypt %zu", mode, i);
		CHECK(!memcmp(buf, p, pl), "%s GCM plaintext %zu", mode, i);
		if (!pl) { /* GMAC is GCM without plaintext */
			part.p = a;
			part.len = al;
			CHECK(!crypto_gmac(&ctx, n, nl, &part, 1, tag) &&
				      !memcmp(tag, t, 16),
			      "%s GMAC %zu", mode, i);
		}
		crypto_gcm_clear(&ctx);
		CHECK(all_zero((uint8_t *)&ctx, sizeof(ctx)), "gcm clear");
	}
}

static void t_cmac_vectors(void)
{
	static uint8_t k[32], m[256], t[16];

	for (size_t i = 0; i < N_ELEM(hv_cmac); i++) {
		struct crypto_cmac_ctx ctx;
		size_t kl = unhex(hv_cmac[i].key, k, sizeof(k));
		size_t ml = unhex(hv_cmac[i].msg, m, sizeof(m));
		uint8_t mac[16];
		struct crypto_buf parts[4];

		unhex(hv_cmac[i].mac, t, sizeof(t));
		CHECK(!crypto_cmac_setkey(&ctx, k, kl), "cmac setkey");
		parts[0].p = m;
		parts[0].len = ml;
		crypto_cmac(&ctx, parts, 1, mac);
		CHECK(!memcmp(mac, t, 16), "CMAC vector %zu", i);
		/* the same message split in three parts */
		parts[0].len = ml / 3;
		parts[1].p = m + ml / 3;
		parts[1].len = ml / 2 - ml / 3;
		parts[2].p = m + ml / 2;
		parts[2].len = ml - ml / 2;
		crypto_cmac(&ctx, parts, 3, mac);
		CHECK(!memcmp(mac, t, 16), "CMAC parts %zu", i);
		crypto_cmac_clear(&ctx);
		CHECK(all_zero((uint8_t *)&ctx, sizeof(ctx)), "cmac clear");
	}
}

static void t_sha(void)
{
	static uint8_t k[256], m[1024], d[32], o[32];
	struct crypto_sha256_state s;

	for (size_t i = 0; i < N_ELEM(hv_sha256); i++) {
		size_t ml = unhex(hv_sha256[i].msg, m, sizeof(m));

		unhex(hv_sha256[i].mac, d, 32);
		crypto_sha256(m, ml, o);
		CHECK(!memcmp(o, d, 32), "SHA-256 vector %zu", i);
		crypto_sha256_init(&s); /* byte by byte */
		for (size_t j = 0; j < ml; j++)
			crypto_sha256_update(&s, m + j, 1);
		crypto_sha256_final(&s, o);
		CHECK(!memcmp(o, d, 32), "SHA-256 bytewise %zu", i);
	}
	/* FIPS 180-4: one million 'a' */
	memset(m, 'a', 1000);
	crypto_sha256_init(&s);
	for (int i = 0; i < 1000; i++)
		crypto_sha256_update(&s, m, 1000);
	crypto_sha256_final(&s, o);
	unhex("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
	      d, 32);
	CHECK(!memcmp(o, d, 32), "SHA-256 million a");
	for (size_t i = 0; i < N_ELEM(hv_hmac); i++) {
		size_t kl = unhex(hv_hmac[i].key, k, sizeof(k));
		size_t ml = unhex(hv_hmac[i].msg, m, sizeof(m));

		unhex(hv_hmac[i].mac, d, 32);
		crypto_hmac_sha256(k, kl, m, ml, o);
		CHECK(!memcmp(o, d, 32), "HMAC-SHA256 vector %zu", i);
	}
}

static void t_arc4_wep(void)
{
	static uint8_t k[32], p[1600], c[1600], b[1600];
	struct arc4_ctx ctx;
	uint8_t ks[16], want[16];

	/* RFC 6229: 40-bit key 0102030405, offsets 0 and 16 */
	unhex("0102030405", k, 5);
	CHECK(!arc4_setkey(&ctx, k, 5), "arc4 setkey");
	memset(b, 0, 32);
	arc4_crypt(&ctx, b, b, 7); /* split calls keep the state */
	arc4_crypt(&ctx, b + 7, b + 7, 25);
	unhex("b2396305f03dc027ccc3524a0a1118a8", want, 16);
	CHECK(!memcmp(b, want, 16), "RFC 6229 offset 0");
	unhex("6982944f18fc82d589c403a47a0d0919", want, 16);
	CHECK(!memcmp(b + 16, want, 16), "RFC 6229 offset 16");
	/* RFC 6229: 128-bit key 0102..10, offset 0 */
	unhex("0102030405060708090a0b0c0d0e0f10", k, 16);
	arc4_setkey(&ctx, k, 16);
	memset(ks, 0, 16);
	arc4_crypt(&ctx, ks, ks, 16);
	unhex("9ac7cc9a609d1ef7b2932899cde41b97", want, 16);
	CHECK(!memcmp(ks, want, 16), "RFC 6229 128-bit");
	CHECK(arc4_setkey(&ctx, k, 0) == -EINVAL, "arc4 key 0");
	CHECK(arc4_setkey(&ctx, k, 257) == -EINVAL, "arc4 key 257");

	for (size_t i = 0; i < N_ELEM(hv_wep); i++) {
		size_t kl = unhex(hv_wep[i].key, k, sizeof(k));
		size_t pl = unhex(hv_wep[i].msg, p, sizeof(p));

		unhex(hv_wep[i].mac, c, sizeof(c));
		memcpy(b, p, pl);
		crypto_wep_encrypt(k, kl, b, pl);
		CHECK(!memcmp(b, c, pl + 4), "WEP vector %zu", i);
		CHECK(!crypto_wep_decrypt(k, kl, b, pl + 4), "WEP decrypt %zu",
		      i);
		CHECK(!memcmp(b, p, pl), "WEP plaintext %zu", i);
		/* every single-bit error is caught by the CRC */
		for (size_t bit = 0; bit < 8 * (pl + 4); bit += pl > 64 ? 7 : 1) {
			memcpy(b, c, pl + 4);
			b[bit / 8] ^= (uint8_t)(1u << (bit % 8));
			CHECK(crypto_wep_decrypt(k, kl, b, pl + 4) == -EBADMSG &&
				      all_zero(b, pl + 4),
			      "WEP tamper %zu bit %zu", i, bit);
		}
	}
	CHECK(crypto_wep_decrypt(k, 8, b, 3) == -EINVAL, "WEP short");
}

static void t_tkip_michael(void)
{
	static const struct {
		const char *key, *msg, *mic;
	} mv[] = { /* Michael test vectors (IEEE 802.11 Annex) */
		{ "0000000000000000", "", "82925c1ca1d130b8" },
		{ "82925c1ca1d130b8", "M", "434721ca40639b3f" },
		{ "434721ca40639b3f", "Mi", "e8f9becae97e5d29" },
		{ "e8f9becae97e5d29", "Mic", "90038fc6cf13c1db" },
		{ "90038fc6cf13c1db", "Mich", "d55e100510128986" },
		{ "d55e100510128986", "Michael", "0a942b124ecaa546" },
	};
	/* IEEE 802.11 TKIP test MPDU (from-DS data frame) */
	static uint8_t tk[32], hdr[24], data[128], frame[256];
	uint8_t k[8], want[8], mic[8], ta[6], rc4[16], want16[16];
	uint16_t p1k[5];
	size_t dl;

	for (size_t i = 0; i < N_ELEM(mv); i++) {
		unhex(mv[i].key, k, 8);
		unhex(mv[i].mic, want, 8);
		cr_michael_raw(k, (const uint8_t *)mv[i].msg,
			       strlen(mv[i].msg), mic);
		CHECK(!memcmp(mic, want, 8), "Michael vector %zu", i);
	}

	unhex("1234567890123456789012345678901234567890123456789012345678901234",
	      tk, 32);
	unhex("08422c00020304050608020304050607020304050607d002", hdr, 24);
	dl = unhex("aaaa0300000008004500005400004000400"
		   "1a555c0a80a02c0a80a0108003ab000000000cd4c050000000000"
		   "08090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
		   "202122232425262728292a2b2c2d2e2f3031323334353637",
		   data, sizeof(data));
	/* the TX MIC key is TK[16..23] */
	crypto_michael_frame(tk + 16, hdr, data, dl, mic);
	unhex("6881a3f3d648d03c", want, 8);
	CHECK(!memcmp(mic, want, 8), "TKIP MPDU Michael");

	/* key mixing test vectors 1 and 2 (TK 00..0f, TA 10 22 33 44 55 66) */
	for (int i = 0; i < 16; i++)
		tk[i] = (uint8_t)i;
	unhex("102233445566", ta, 6);
	crypto_tkip_phase1(tk, ta, 0, p1k);
	CHECK(p1k[0] == 0x3dd2 && p1k[1] == 0x016e && p1k[2] == 0x76f4 &&
		      p1k[3] == 0x8697 && p1k[4] == 0xb2e8,
	      "TKIP phase 1 vector 1");
	crypto_tkip_phase2(tk, p1k, 0, rc4);
	unhex("00200033ea8d2f60ca6d1374234a660b", want16, 16);
	CHECK(!memcmp(rc4, want16, 16), "TKIP phase 2 vector 1");
	crypto_tkip_phase2(tk, p1k, 1, rc4);
	unhex("00200190ffdc314389a9d9d074fd20aa", want16, 16);
	CHECK(!memcmp(rc4, want16, 16), "TKIP phase 2 vector 2");

	/* a whole TKIP MPDU payload round trip: MIC, RC4 + ICV, back */
	unhex("1234567890123456789012345678901234567890123456789012345678901234",
	      tk, 32);
	crypto_tkip_phase1(tk, hdr + 10, 0, p1k);
	crypto_tkip_phase2(tk, p1k, 1, rc4);
	memcpy(frame, data, dl);
	crypto_michael_frame(tk + 16, hdr, frame, dl, frame + dl);
	crypto_wep_encrypt(rc4, 16, frame, dl + 8);
	CHECK(rc4[0] == 0x00 && rc4[1] == 0x20 && rc4[2] == 0x01,
	      "TKIP IV bytes");
	CHECK(!crypto_wep_decrypt(rc4, 16, frame, dl + 12), "TKIP decrypt");
	crypto_michael_frame(tk + 16, hdr, frame, dl, mic);
	CHECK(!memcmp(frame, data, dl) && !memcmp(frame + dl, mic, 8),
	      "TKIP round trip");

	/* QoS + 4-address header: priority from the QoS field, SA = A4 */
	{
		uint8_t h[32], d2[3] = { 1, 2, 3 }, m1[8], m2[8];

		rnd_fill(h, 32);
		h[0] = 0x88;
		h[1] = 0x03;
		h[30] = 0x05;
		crypto_michael_frame(tk + 16, h, d2, 3, m1);
		crypto_michael(tk + 16, h + 16, h + 24, 5, d2, 3, m2);
		CHECK(!memcmp(m1, m2, 8), "Michael 4-address QoS");
	}
}

/* The IEEE 802.11 protected-frame test vectors through the AAD/nonce
 * helpers. */
static void t_80211_frames(const char *mode)
{
	static uint8_t tk[32], hdr[32], pt[300], exp[400], buf[400];
	uint8_t aad[CRYPTO80211_AAD_MAX], nonce[13], mic[16];
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	struct crypto_cmac_ctx cmac;
	struct crypto_buf parts[3];
	size_t al, pl, el;

	/* CCMP-128 */
	unhex("c97c1f67ce371185514a8a19f2bdd52f", tk, 16);
	unhex("0848c32c0fd2e128a57c5030f1844408abaea5b8fcba8033", hdr, 24);
	pl = unhex("f8ba1a55d02f85ae967bb62fb6cda8eb7e78a050", pt, sizeof(pt));
	el = unhex("f3d0a2fe9a3dbf2342a643e43246e80c3c04d019"
		   "7845ce0b16f97623", exp, sizeof(exp));
	al = crypto80211_ccmp_aad(hdr, 24, 0, aad);
	CHECK(al == 22, "CCMP AAD length");
	unhex("08400fd2e128a57c5030f1844408abaea5b8fcba0000", buf, 22);
	CHECK(!memcmp(aad, buf, 22), "CCMP AAD bytes");
	CHECK(!crypto80211_ccmp_nonce(hdr, 24, 0xb5039776e70cull, nonce),
	      "nonce");
	unhex("005030f1844408b5039776e70c", buf, 13);
	CHECK(!memcmp(nonce, buf, 13), "CCMP nonce bytes");
	crypto_ccm_setkey(&ccm, tk, 16, 8);
	memcpy(buf, pt, pl);
	crypto_ccm_encrypt(&ccm, nonce, 13, aad, al, buf, pl, buf + pl);
	CHECK(!memcmp(buf, exp, el), "%s CCMP test MPDU", mode);
	CHECK(!crypto_ccm_decrypt(&ccm, nonce, 13, aad, al, buf, pl, buf + pl),
	      "%s CCMP test MPDU decrypt", mode);

	/* CCMP-256: TK | 00..0f */
	for (int i = 0; i < 16; i++)
		tk[16 + i] = (uint8_t)i;
	el = unhex("6d155d8832668256d6a92b78e11d8e54495dd174"
		   "80aa56c9492e882b97642f80d50fe97b", exp, sizeof(exp));
	crypto_ccm_setkey(&ccm, tk, 32, 16);
	memcpy(buf, pt, pl);
	crypto_ccm_encrypt(&ccm, nonce, 13, aad, al, buf, pl, buf + pl);
	CHECK(!memcmp(buf, exp, el), "%s CCMP-256 test MPDU", mode);
	crypto_ccm_clear(&ccm);

	/* GCMP #1: 256 zero bytes.  This vector's MIC was computed over the
	 * frame control as it stands in the plaintext frame (20 02: neither
	 * masked nor with Protected set), unlike every other test frame; the
	 * encrypted data does not depend on the AAD and is checked as is, the
	 * MIC against that raw AAD. */
	memset(tk, 0xaa, 16);
	unhex("20020000000000000000ffffffffffffffffffffffff0000", hdr, 24);
	al = crypto80211_ccmp_aad(hdr, 24, 0, aad);
	CHECK(al == 22 && aad[0] == 0x20 && aad[1] == 0x42, "mgmt AAD FC");
	aad[1] = 0x02;
	crypto80211_gcmp_nonce(hdr, 24, 1, nonce);
	memset(buf, 0, 256);
	crypto_gcm_setkey(&gcm, tk, 16);
	crypto_gcm_encrypt(&gcm, nonce, 12, aad, al, buf, 256, mic);
	unhex("5f5578c18f137ad279bf3f2b24c7bd8f277a1be6770da1d98b70c6d28ae01c55"
	      "9ecba6a01db067c5a27e4db08cdadc7752ad637eaf0a18ed13fbaa143bafef18"
	      "f8fbce4c65e86bd02a87b601b7eab93f2bbc874c8a710580f502341a6a533931"
	      "43de4c9ec6a286f125718378aedc84eba2b30f5c28bb5d75c6b025466d0651c7"
	      "22dc71151f212d6887828a0382e9288a7f43d52b7d25086157646954bb43b57e"
	      "a587a025f40ce74511e4dd2285b40ba3f3b96262cbc28c6aa7be443e7b41e1eb"
	      "ff524857a6816897750115b0231ab7c28472c06dd0b49be9f369a8c39ccd0db7"
	      "983510e1ae8f05d77545e0235cdbd612f3150754cee5ce6a1225d99525026f74",
	      exp, sizeof(exp));
	CHECK(!memcmp(buf, exp, 256), "%s GCMP MPDU 1 data", mode);
	unhex("80cb0662ea71abfd9f04c7f872f58090", exp, 16);
	CHECK(!memcmp(mic, exp, 16), "%s GCMP MPDU 1 MIC", mode);

	/* GCMP #2: QoS data, 40 bytes */
	unhex("c97c1f67ce371185514a8a19f2bdd52f", tk, 16);
	unhex("88480b000fd2e128a57c5030f18444085030f18444088033" "0300", hdr,
	      26);
	al = crypto80211_ccmp_aad(hdr, 26, 0, aad);
	CHECK(al == 24, "GCMP QoS AAD length");
	crypto80211_gcmp_nonce(hdr, 26, 0x00895f5f2b08ull, nonce);
	for (int i = 0; i < 40; i++)
		buf[i] = (uint8_t)i;
	crypto_gcm_setkey(&gcm, tk, 16);
	crypto_gcm_encrypt(&gcm, nonce, 12, aad, al, buf, 40, mic);
	unhex("60e9700cc4d40ac6d288b201c38f5bf08b807442640a1596e5dbdad41d1f3623"
	      "f45d7a12db7afb23",
	      exp, 40);
	CHECK(!memcmp(buf, exp, 40), "%s GCMP MPDU 2 data", mode);
	unhex("def619c2a374b6df66ffa53b6c69d79e", exp, 16);
	CHECK(!memcmp(mic, exp, 16), "%s GCMP MPDU 2 MIC", mode);

	/* GCMP-256 */
	for (int i = 0; i < 16; i++)
		tk[16 + i] = (uint8_t)i;
	for (int i = 0; i < 40; i++)
		buf[i] = (uint8_t)i;
	crypto_gcm_setkey(&gcm, tk, 32);
	crypto_gcm_encrypt(&gcm, nonce, 12, aad, al, buf, 40, mic);
	unhex("658343c8b14447d9211defd46ad89c710c6fc33333236e3997b9176a5a8be779"
	      "b21266555e70ad79",
	      exp, 40);
	CHECK(!memcmp(buf, exp, 40), "%s GCMP-256 data", mode);
	unhex("114316859095473d5b1bd596b3dea3bf", exp, 16);
	CHECK(!memcmp(mic, exp, 16), "%s GCMP-256 MIC", mode);

	/* BIP: broadcast Deauthentication, IPN 4, key ID 4 */
	unhex("4ea9543e09cf2b1eca66ffc58bdecbcf000102030405060708090a0b0c0d0e0f",
	      tk, 32);
	/* Retry, PwrMgt, MoreData set: masked in the AAD */
	unhex("c0380000ffffffffffff0200000000000200000000000900", hdr, 24);
	CHECK(!crypto80211_bip_aad(hdr, 24, aad), "bip aad");
	CHECK(aad[0] == 0xc0 && aad[1] == 0x00 && !memcmp(aad + 2, hdr + 4, 18),
	      "BIP AAD bytes");
	unhex("02004c100400040000000000", pt, 12);
	parts[0].p = aad;
	parts[0].len = 20;
	parts[1].p = pt;
	parts[1].len = 12;
	parts[2].p = NULL;
	parts[2].len = 8;
	crypto_cmac_setkey(&cmac, tk, 16);
	crypto_cmac(&cmac, parts, 3, mic);
	unhex("48dfbfa7b8278872", exp, 8);
	CHECK(!memcmp(mic, exp, 8), "BIP-CMAC-128 MIC");
	crypto_cmac_clear(&cmac);

	pt[3] = 0x18; /* MME length 24 for the 16-byte MIC */
	parts[2].len = 16;
	crypto80211_gcmp_nonce(hdr, 24, 4, nonce);
	crypto_gcm_setkey(&gcm, tk, 16);
	crypto_gmac(&gcm, nonce, 12, parts, 3, mic);
	unhex("3ed862fb0f3338dd3386c897e2ed053d", exp, 16);
	CHECK(!memcmp(mic, exp, 16), "%s BIP-GMAC-128 MIC", mode);
	crypto_gcm_setkey(&gcm, tk, 32);
	crypto_gmac(&gcm, nonce, 12, parts, 3, mic);
	unhex("23be59dcc7022ee383627ebb1017ddfc", exp, 16);
	CHECK(!memcmp(mic, exp, 16), "%s BIP-GMAC-256 MIC", mode);
	crypto_gcm_clear(&gcm);
}

static void t_80211_helpers(void)
{
	uint8_t h[40], aad[CRYPTO80211_AAD_MAX], nonce[13];

	/* 4-address QoS data with HT control: A4 and QC in, Order masked,
	 * A-MSDU Present only with SPP */
	memset(h, 0x11, sizeof(h));
	h[0] = 0x88 | 0x70; /* QoS data, subtype bits set */
	h[1] = 0x03 | 0x08 | 0x10 | 0x20 | 0x80;
	h[22] = 0x37; /* frag 7, seq bits */
	h[23] = 0x12;
	h[30] = 0xa5; /* A-MSDU present, EOSP, TID 5 */
	h[31] = 0x77;
	CHECK(crypto80211_ccmp_aad(h, 32, 0, aad) == 30, "A4 QoS AAD len");
	CHECK(aad[0] == 0x88 && aad[1] == 0x43, "A4 FC mask %02x %02x", aad[0],
	      aad[1]);
	CHECK(aad[20] == 0x07 && aad[21] == 0, "SC mask");
	CHECK(!memcmp(aad + 22, h + 24, 6), "A4");
	CHECK(aad[28] == 0x05 && aad[29] == 0, "QC mask");
	crypto80211_ccmp_aad(h, 32, 1, aad);
	CHECK(aad[28] == 0x85, "QC mask SPP");
	CHECK(crypto80211_ccmp_aad(h, 31, 0, aad) == 0, "short header");
	CHECK(!crypto80211_ccmp_nonce(h, 32, 0x0102030405060ull, nonce) &&
		      nonce[0] == 0x05 && !memcmp(nonce + 1, h + 10, 6) &&
		      nonce[7] == 0x10 && nonce[8] == 0x20 && nonce[12] == 0x60,
	      "CCMP nonce QoS");
	CHECK(crypto80211_ccmp_nonce(h, 31, 1, nonce) == -EINVAL,
	      "nonce short header");
	/* management frame: subtype kept, nonce management bit */
	h[0] = 0xd0;
	h[1] = 0x08;
	CHECK(crypto80211_ccmp_aad(h, 24, 0, aad) == 22 && aad[0] == 0xd0 &&
		      aad[1] == 0x40,
	      "mgmt AAD");
	crypto80211_ccmp_nonce(h, 24, 1, nonce);
	CHECK(nonce[0] == 0x10, "mgmt nonce flag");
	CHECK(crypto80211_bip_aad(h, 23, aad) == -EINVAL, "bip short");
}

/* ------------------------------------------------------------------ */
/* generic vs accelerated                                               */
/* ------------------------------------------------------------------ */
#define XMAX 2048
static void t_cross(unsigned int accel)
{
	static uint8_t base[XMAX + 64], g[XMAX + 64], v[XMAX + 64], key[32],
		aad[96], nonce[13];
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	unsigned long bad = 0;

	if (!accel) {
		printf("crypto: no acceleration on this CPU, cross-check skipped\n");
		return;
	}
	for (int ks = 16; ks <= 32; ks += 16) {
		rnd_fill(key, 32);
		crypto80211_accel_limit(0);
		crypto_ccm_setkey(&ccm, key, (size_t)ks, ks == 16 ? 8 : 16);
		crypto_gcm_setkey(&gcm, key, (size_t)ks);
		for (size_t len = 0; len <= XMAX; len++) {
			size_t ga = rng() % 16, va = rng() % 16;
			size_t al = rng() % 31, gl = rng() % 96;
			uint8_t t1[16], t2[16], c1[16], c2[16];
			struct crypto_buf parts[2];

			rnd_fill(base, len);
			rnd_fill(aad, sizeof(aad));
			rnd_fill(nonce, 13);

			/* CCM */
			crypto80211_accel_limit(0);
			memcpy(g + ga, base, len);
			crypto_ccm_encrypt(&ccm, nonce, 13, aad, al, g + ga, len,
					   t1);
			crypto80211_accel_limit(accel);
			memcpy(v + va, base, len);
			crypto_ccm_encrypt(&ccm, nonce, 13, aad, al, v + va, len,
					   t2);
			bad += memcmp(g + ga, v + va, len) != 0 ||
			       memcmp(t1, t2, ccm.mic_len) != 0;
			bad += crypto_ccm_decrypt(&ccm, nonce, 13, aad, al,
						  v + va, len, t2) != 0 ||
			       memcmp(v + va, base, len) != 0;

			/* GCM */
			crypto80211_accel_limit(0);
			memcpy(g + ga, base, len);
			crypto_gcm_encrypt(&gcm, nonce, 12, aad, gl, g + ga, len,
					   t1);
			crypto80211_accel_limit(accel);
			memcpy(v + va, base, len);
			crypto_gcm_encrypt(&gcm, nonce, 12, aad, gl, v + va, len,
					   t2);
			bad += memcmp(g + ga, v + va, len) != 0 ||
			       memcmp(t1, t2, 16) != 0;
			bad += crypto_gcm_decrypt(&gcm, nonce, 12, aad, gl,
						  v + va, len, t2) != 0 ||
			       memcmp(v + va, base, len) != 0;

			/* GMAC over two parts, CTR */
			parts[0].p = aad;
			parts[0].len = gl;
			parts[1].p = (len & 1) ? NULL : base;
			parts[1].len = len;
			crypto80211_accel_limit(0);
			crypto_gmac(&gcm, nonce, 12, parts, 2, t1);
			memcpy(c1, nonce, 13);
			memcpy(g + ga, base, len);
			crypto_aes_ctr32(&gcm.aes, c1, g + ga, len);
			crypto80211_accel_limit(accel);
			crypto_gmac(&gcm, nonce, 12, parts, 2, t2);
			memcpy(c2, nonce, 13);
			memcpy(v + va, base, len);
			crypto_aes_ctr32(&gcm.aes, c2, v + va, len);
			bad += memcmp(t1, t2, 16) != 0;
			bad += memcmp(g + ga, v + va, len) != 0 ||
			       memcmp(c1, c2, 16) != 0;
		}
		crypto_ccm_clear(&ccm);
		crypto_gcm_clear(&gcm);
	}
	CHECK(bad == 0, "generic/accelerated mismatches: %lu", bad);
	n_checks += 2 * (XMAX + 1) * 8;

	/* the raw vector routines against the generic ones */
	if (accel & CRYPTO80211_ACCEL_AESNI) {
		uint32_t rk1[60], rk2[60];

		for (size_t kl = 16; kl <= 32; kl += 8) {
			for (int i = 0; i < 50; i++) {
				rnd_fill(key, kl);
				cr_aes_expand_enc(rk1, key, kl);
				cr_ni_expand_enc(rk2, key, kl);
				CHECK(!memcmp(rk1, rk2,
					      16 * (cr_aes_nrounds(kl) + 1)),
				      "AESKEYGENASSIST schedule %zu", kl);
			}
		}
	}
	if (accel & CRYPTO80211_ACCEL_PCLMUL) {
		uint64_t h[CRYPTO_GCM_HPOWERS][2];
		uint8_t y1[16], y2[16];

		for (int i = 0; i < 200; i++) {
			size_t nb = rng() % 40;

			h[0][0] = rng();
			h[0][1] = rng();
			for (int j = 1; j < CRYPTO_GCM_HPOWERS; j++)
				cr_gf128_mul(h[j], h[j - 1], h[0]);
			rnd_fill(y1, 16);
			memcpy(y2, y1, 16);
			rnd_fill(base, 16 * nb);
			cr_ghash_generic(h[0], y1, base, nb);
			cr_clmul_ghash(h, y2, base, nb);
			CHECK(!memcmp(y1, y2, 16), "PCLMUL GHASH %zu blocks", nb);
		}
	}
}

/* ------------------------------------------------------------------ */
/* tamper: every flipped bit must fail and wipe                          */
/* ------------------------------------------------------------------ */
static void t_tamper(const char *mode)
{
	static const size_t lens[] = { 0, 1, 16, 37, 300 };
	uint8_t key[32], nonce[13], aad[30], pt[300], ct[300], tag[16], buf[300];
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	unsigned long bad = 0, tries = 0;

	rnd_fill(key, 32);
	rnd_fill(nonce, 13);
	rnd_fill(aad, 30);
	for (int alg = 0; alg < 4; alg++) {
		size_t ks = (alg & 1) ? 32 : 16, tl = 16;

		if (alg < 2) {
			tl = ks == 16 ? 8 : 16;
			crypto_ccm_setkey(&ccm, key, ks, tl);
		} else {
			crypto_gcm_setkey(&gcm, key, ks);
		}
		for (size_t li = 0; li < N_ELEM(lens); li++) {
			size_t len = lens[li];
			size_t total = len + sizeof(aad) + tl;

			rnd_fill(pt, len);
			memcpy(ct, pt, len);
			if (alg < 2)
				crypto_ccm_encrypt(&ccm, nonce, 13, aad, 30, ct,
						   len, tag);
			else
				crypto_gcm_encrypt(&gcm, nonce, 12, aad, 30, ct,
						   len, tag);
			for (size_t bit = 0; bit < 8 * total; bit++) {
				size_t byte = bit / 8;
				uint8_t m = (uint8_t)(1u << (bit % 8));
				int rc;

				memcpy(buf, ct, len);
				if (byte < len)
					buf[byte] ^= m;
				else if (byte < len + 30)
					aad[byte - len] ^= m;
				else
					tag[byte - len - 30] ^= m;
				if (alg < 2)
					rc = crypto_ccm_decrypt(&ccm, nonce, 13,
								aad, 30, buf,
								len, tag);
				else
					rc = crypto_gcm_decrypt(&gcm, nonce, 12,
								aad, 30, buf,
								len, tag);
				bad += rc != -EBADMSG || !all_zero(buf, len);
				tries++;
				/* undo */
				if (byte >= len && byte < len + 30)
					aad[byte - len] ^= m;
				else if (byte >= len + 30)
					tag[byte - len - 30] ^= m;
			}
			/* untouched still verifies */
			memcpy(buf, ct, len);
			if (alg < 2)
				bad += crypto_ccm_decrypt(&ccm, nonce, 13, aad, 30,
							  buf, len, tag) != 0;
			else
				bad += crypto_gcm_decrypt(&gcm, nonce, 12, aad, 30,
							  buf, len, tag) != 0;
			bad += memcmp(buf, pt, len) != 0;
		}
	}
	CHECK(bad == 0, "%s tamper: %lu of %lu not refused", mode, bad, tries);
	n_checks += tries;
	crypto_ccm_clear(&ccm);
	crypto_gcm_clear(&gcm);
}

static void t_params(void)
{
	uint8_t k[32] = { 0 }, n[16] = { 0 }, b[64] = { 0 }, t[16];
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	struct crypto_aes_ctx actx;
	struct crypto_aes_key ak;

	CHECK(aes_expandkey(&actx, k, 15) == -EINVAL, "aes 15");
	CHECK(crypto_aes_setkey(&ak, k, 33) == -EINVAL, "aes 33");
	CHECK(crypto_ccm_setkey(&ccm, k, 16, 7) == -EINVAL, "ccm mic 7");
	CHECK(crypto_ccm_setkey(&ccm, k, 16, 18) == -EINVAL, "ccm mic 18");
	CHECK(crypto_ccm_setkey(&ccm, k, 20, 8) == -EINVAL, "ccm key 20");
	CHECK(!crypto_ccm_setkey(&ccm, k, 16, 8), "ccm ok");
	CHECK(crypto_ccm_encrypt(&ccm, n, 6, NULL, 0, b, 16, t) == -EINVAL,
	      "ccm nonce 6");
	CHECK(crypto_ccm_encrypt(&ccm, n, 14, NULL, 0, b, 16, t) == -EINVAL,
	      "ccm nonce 14");
	CHECK(crypto_ccm_encrypt(&ccm, n, 13, b, 0xff00, b, 16, t) == -EINVAL,
	      "ccm aad too long");
	/* L = 2: at most 65535 bytes */
	CHECK(crypto_ccm_encrypt(&ccm, n, 13, NULL, 0, NULL, 65536, t) ==
		      -EINVAL,
	      "ccm len 65536");
	CHECK(crypto_gcm_setkey(&gcm, k, 24) == 0, "gcm 192");
	CHECK(crypto_gcm_encrypt(&gcm, n, 0, NULL, 0, b, 16, t) == -EINVAL,
	      "gcm iv 0");
	CHECK(crypto_memneq("abc", "abc", 3) == 0 &&
		      crypto_memneq("abc", "abd", 3) != 0 &&
		      crypto_memneq("x", "y", 0) == 0,
	      "memneq");
	for (int a = 0; a < CRYPTO80211_ALG_COUNT; a++)
		CHECK(crypto80211_alg_ok((enum crypto80211_alg)a), "alg %d", a);
	CHECK(!crypto80211_alg_ok(CRYPTO80211_ALG_COUNT), "alg range");

	/* what a failed self-test leaves behind: the algorithm refuses keys */
	cr_alg_broken = 1u << CRYPTO80211_ALG_CCM | 1u << CRYPTO80211_ALG_AES;
	CHECK(!crypto80211_alg_ok(CRYPTO80211_ALG_CCM), "ccm disabled");
	CHECK(crypto_ccm_setkey(&ccm, k, 16, 8) == -EOPNOTSUPP, "ccm refused");
	CHECK(crypto_gcm_setkey(&gcm, k, 16) == -EOPNOTSUPP,
	      "gcm refused without AES");
	cr_alg_broken = 0;
	CHECK(!crypto_gcm_setkey(&gcm, k, 16), "gcm back");
}

/* ------------------------------------------------------------------ */
/* benchmark                                                            */
/* ------------------------------------------------------------------ */
static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

#define BENCH(label, bytes, stmt)                                         \
	do {                                                              \
		double t0 = now(), t;                                     \
		unsigned long it = 0;                                     \
		do {                                                      \
			for (int r = 0; r < 64; r++) {                    \
				stmt;                                     \
			}                                                 \
			it += 64;                                         \
			t = now() - t0;                                   \
		} while (t < 0.4);                                        \
		printf("  %-34s %9.1f MB/s\n", label,                      \
		       (double)(bytes) * (double)it / t / 1e6);           \
	} while (0)

static void bench(unsigned int accel)
{
	static uint8_t buf[1500 + 16], key[32], nonce[13], aad[30];
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	struct crypto_cmac_ctx cmac;
	struct crypto_aes_ctx actx;
	struct arc4_ctx arc;
	struct crypto_buf part = { buf, 1500 };
	uint8_t tag[32], ctr[16], rc4[16];
	uint16_t p1k[5];
	volatile int sink = 0;

	rnd_fill(key, 32);
	rnd_fill(buf, sizeof(buf));
	for (int pass = 0; pass < 2; pass++) {
		unsigned int a = pass ? accel : 0;

		if (pass && !accel)
			break;
		crypto80211_accel_limit(a);
		printf("crypto benchmark, %s (1500-byte packets):\n",
		       a ? "accelerated" : "generic");
		crypto_ccm_setkey(&ccm, key, 16, 8);
		crypto_gcm_setkey(&gcm, key, 16);
		aes_expandkey(&actx, key, 16);
		BENCH("AES-128 single block", 16,
		      aes_encrypt(&actx, buf, buf));
		memset(ctr, 0, 16);
		BENCH("AES-128 CTR", 1500,
		      crypto_aes_ctr32(&gcm.aes, ctr, buf, 1500));
		BENCH("CCMP-128 encrypt", 1500,
		      crypto_ccm_encrypt(&ccm, nonce, 13, aad, 24, buf, 1500,
					 tag));
		crypto_ccm_encrypt(&ccm, nonce, 13, aad, 24, buf, 1500, tag);
		BENCH("CCMP-128 decrypt+encrypt / 2", 3000,
		      sink += crypto_ccm_decrypt(&ccm, nonce, 13, aad, 24, buf,
						 1500, tag);
		      crypto_ccm_encrypt(&ccm, nonce, 13, aad, 24, buf, 1500,
					 tag));
		crypto_ccm_setkey(&ccm, key, 32, 16);
		BENCH("CCMP-256 encrypt", 1500,
		      crypto_ccm_encrypt(&ccm, nonce, 13, aad, 24, buf, 1500,
					 tag));
		BENCH("GCMP-128 encrypt", 1500,
		      crypto_gcm_encrypt(&gcm, nonce, 12, aad, 24, buf, 1500,
					 tag));
		BENCH("GCMP-128 decrypt+encrypt / 2", 3000,
		      sink += crypto_gcm_decrypt(&gcm, nonce, 12, aad, 24, buf,
						 1500, tag);
		      crypto_gcm_encrypt(&gcm, nonce, 12, aad, 24, buf, 1500,
					 tag));
		crypto_gcm_setkey(&gcm, key, 32);
		BENCH("GCMP-256 encrypt", 1500,
		      crypto_gcm_encrypt(&gcm, nonce, 12, aad, 24, buf, 1500,
					 tag));
		BENCH("GMAC-256 (BIP-GMAC)", 1500,
		      crypto_gmac(&gcm, nonce, 12, &part, 1, tag));
		if (!pass) {
			crypto_cmac_setkey(&cmac, key, 16);
			BENCH("CMAC-128 (BIP-CMAC)", 1500,
			      crypto_cmac(&cmac, &part, 1, tag));
			arc4_setkey(&arc, key, 16);
			BENCH("ARC4", 1500, arc4_crypt(&arc, buf, buf, 1500));
			BENCH("TKIP (phase 2 + RC4/ICV)", 1496,
			      crypto_tkip_phase2(key, p1k, 7, rc4);
			      crypto_wep_encrypt(rc4, 16, buf, 1496));
			BENCH("Michael", 1500,
			      crypto_michael(key, key, key, 0, buf, 1500, tag));
			BENCH("SHA-256", 1500, crypto_sha256(buf, 1500, tag));
		}
	}
	(void)sink;
	crypto80211_accel_limit(~0u);
}

int main(int argc, char **argv)
{
	unsigned int accel;

	CHECK(crypto80211_init() == 0, "self-test at init");
	CHECK(crypto80211_init() == 0, "init again (idempotent)");
	accel = crypto80211_accel();
	printf("crypto: acceleration available: AES-NI %s, PCLMULQDQ %s\n",
	       (accel & CRYPTO80211_ACCEL_AESNI) ? "yes" : "no",
	       (accel & CRYPTO80211_ACCEL_PCLMUL) ? "yes" : "no");
	if (argc > 1 && !strcmp(argv[1], "bench")) {
		bench(accel);
		return 0;
	}

	/* generic, each acceleration alone (CPUs with AES-NI but no
	 * PCLMULQDQ exist, and the other way round), both */
	for (unsigned int m = 0; m < 4; m++) {
		static const char *const names[] = { "generic", "AES-NI only",
						     "PCLMULQDQ only",
						     "accelerated" };
		const char *mode = names[m];

		if (m && (m & accel) != m)
			continue;
		crypto80211_accel_limit(m);
		t_aes(mode);
		t_ccm_vectors(mode);
		t_gcm_vectors(mode);
		t_80211_frames(mode);
		t_tamper(mode);
	}
	crypto80211_accel_limit(accel);
	t_cmac_vectors();
	t_sha();
	t_arc4_wep();
	t_tkip_michael();
	t_80211_helpers();
	t_params();
	t_cross(accel);

	printf("crypto: %lu checks, %lu failed\n", n_checks, n_fail);
	return n_fail ? 1 : 0;
}
