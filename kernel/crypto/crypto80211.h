/* LikeOS -- the cipher library of the wireless stack (kernel/crypto).
 *
 * Everything the SoftMAC stack (net80211) and the drivers need to protect
 * 802.11 frames in software:
 *
 *   AES-128/192/256        single blocks; the conventional library calls
 *                          aes_expandkey()/aes_encrypt()/aes_decrypt()
 *   CCM                    CCMP-128 (8-byte MIC), CCMP-256 (16-byte MIC)
 *   GCM / GMAC             GCMP-128/256, BIP-GMAC-128/256
 *   CMAC                   BIP-CMAC-128 (MIC truncated to 8), BIP-CMAC-256
 *   ARC4, Michael, TKIP    key mixing phase 1 and 2, the Michael MIC
 *   WEP                    RC4 + CRC-32 ICV (also the TKIP payload step)
 *   SHA-256, HMAC-SHA256
 *   802.11 helpers         CCMP/GCMP AAD and nonce, BIP AAD and nonce,
 *                          the Michael pseudo header, from a raw MPDU header
 *
 * Use pattern (net80211): a key context is set up once when the key is
 * installed (setkey: the AES key schedule, the CMAC subkeys, the GHASH key
 * powers) and wiped with the matching clear call when the key goes away.
 * Per packet there is no allocation and no lock: encrypt and decrypt work
 * in place on one contiguous buffer, the AAD and the nonce are passed in,
 * the MIC is written to / read from a separate pointer (normally the tail
 * of the same buffer).  A context is read-only after setkey, so any number
 * of CPUs may use it at the same time.
 *
 * Decrypt calls return 0 or -EBADMSG.  The tag compare is constant time.
 * On -EBADMSG the buffer has been wiped (no unauthenticated plaintext is
 * ever left behind); the frame must be dropped.
 *
 * Contexts: callable from any context -- process, softirq (ksoftirqd),
 * with spinlocks held, with interrupts off.  Nothing here sleeps or
 * allocates.  AES-NI and PCLMULQDQ are used when the CPU has them, the
 * self-test passed and the FPU may be borrowed right now
 * (crypto_simd_usable()); otherwise the generic code runs, with identical
 * results.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KERNEL_CRYPTO_CRYPTO80211_H
#define KERNEL_CRYPTO_CRYPTO80211_H

#ifdef CRYPTO80211_HOST
#include <stddef.h>
#include <stdint.h>
#else
#include <kernel/uapi/types.h>
#endif

/* ------------------------------------------------------------------ */
/* AES                                                                  */
/* ------------------------------------------------------------------ */
#ifndef AES_BLOCK_SIZE
#define AES_BLOCK_SIZE 16
#endif
#ifndef AES_KEYSIZE_128
#define AES_KEYSIZE_128 16
#define AES_KEYSIZE_192 24
#define AES_KEYSIZE_256 32
#endif
#ifndef AES_MIN_KEY_SIZE
#define AES_MIN_KEY_SIZE 16
#define AES_MAX_KEY_SIZE 32
#endif
#ifndef AES_MAX_KEYLENGTH
#define AES_MAX_KEYLENGTH (15 * 16)
#define AES_MAX_KEYLENGTH_U32 (AES_MAX_KEYLENGTH / sizeof(uint32_t))
#endif

/* The conventional library context: encryption and decryption schedules.
 * key_enc[] holds the FIPS-197 round keys as little-endian words, i.e. in
 * memory exactly the byte order of the key schedule. */
struct crypto_aes_ctx {
	uint32_t key_enc[AES_MAX_KEYLENGTH_U32];
	uint32_t key_dec[AES_MAX_KEYLENGTH_U32];
	uint32_t key_length;
};

/* 0, or -EINVAL for a key length other than 16/24/32. */
int aes_expandkey(struct crypto_aes_ctx *ctx, const uint8_t *in_key,
		  unsigned int key_len);
/* One block; out and in may be the same buffer. */
void aes_encrypt(const struct crypto_aes_ctx *ctx, uint8_t *out,
		 const uint8_t *in);
void aes_decrypt(const struct crypto_aes_ctx *ctx, uint8_t *out,
		 const uint8_t *in);

/* Encryption-only schedule, what all the modes below embed. */
struct crypto_aes_key {
	uint32_t rk[AES_MAX_KEYLENGTH_U32];
	uint32_t nrounds; /* 10, 12, 14 */
};

int crypto_aes_setkey(struct crypto_aes_key *k, const uint8_t *key,
		      size_t key_len);
void crypto_aes_encrypt_block(const struct crypto_aes_key *k, uint8_t *out,
			      const uint8_t *in);
/* Counter mode with a 128-bit big-endian counter block whose last 32 bits
 * are incremented per block (inc32, as GCM and CCM use it).  `ctr' is
 * advanced past the blocks consumed (a partial tail consumes one). */
void crypto_aes_ctr32(const struct crypto_aes_key *k, uint8_t ctr[16],
		      uint8_t *data, size_t len);

/* One piece of a message given in several parts (MAC inputs); p == NULL
 * stands for `len' zero bytes (a zeroed MIC field, a masked timestamp). */
struct crypto_buf {
	const void *p;
	size_t len;
};

/* ------------------------------------------------------------------ */
/* CCM (SP 800-38C, RFC 3610): CCMP-128 = 16-byte key, MIC 8, nonce 13;  */
/* CCMP-256 = 32-byte key, MIC 16, nonce 13.                             */
/* ------------------------------------------------------------------ */
#define CRYPTO_CCMP_NONCE_LEN 13
#define CRYPTO_CCMP_MIC_LEN 8
#define CRYPTO_CCMP_256_MIC_LEN 16

struct crypto_ccm_ctx {
	struct crypto_aes_key aes;
	uint32_t mic_len;
};

/* mic_len 4, 6, ..., 16.  0 or -EINVAL (-EOPNOTSUPP after a failed
 * self-test). */
int crypto_ccm_setkey(struct crypto_ccm_ctx *c, const uint8_t *key,
		      size_t key_len, size_t mic_len);
/* nonce_len 7..13 (L = 15 - nonce_len), aad_len < 65280 (0 allowed),
 * len < 2^(8L).  Encrypts data[0..len) in place and writes mic_len bytes
 * to `mic'.  0 or -EINVAL for out-of-range lengths. */
int crypto_ccm_encrypt(const struct crypto_ccm_ctx *c, const uint8_t *nonce,
		       size_t nonce_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, uint8_t *mic);
/* Decrypts in place and checks `mic': 0, -EBADMSG (buffer wiped), or
 * -EINVAL. */
int crypto_ccm_decrypt(const struct crypto_ccm_ctx *c, const uint8_t *nonce,
		       size_t nonce_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, const uint8_t *mic);
void crypto_ccm_clear(struct crypto_ccm_ctx *c);

/* ------------------------------------------------------------------ */
/* GCM / GMAC (SP 800-38D): GCMP-128/256 = 16/32-byte key, 12-byte nonce  */
/* (A2 | PN), 16-byte MIC.  BIP-GMAC = GMAC over AAD | frame body.       */
/* ------------------------------------------------------------------ */
#define CRYPTO_GCMP_NONCE_LEN 12
#define CRYPTO_GCMP_MIC_LEN 16
#define CRYPTO_GCM_TAG_LEN 16
#define CRYPTO_GCM_HPOWERS 8

struct crypto_gcm_ctx {
	struct crypto_aes_key aes;
	/* H^1 .. H^8 in the GHASH working form: { low 64 bits, high 64
	 * bits } of the block read as a big-endian 128-bit number. */
	uint64_t h[CRYPTO_GCM_HPOWERS][2];
};

int crypto_gcm_setkey(struct crypto_gcm_ctx *c, const uint8_t *key,
		      size_t key_len);
/* iv_len >= 1 (12 is the fast and the 802.11 case); aad_len and len up
 * to 2^32 bytes.  Writes the 16-byte tag. */
int crypto_gcm_encrypt(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		       size_t iv_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, uint8_t *tag);
int crypto_gcm_decrypt(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		       size_t iv_len, const uint8_t *aad, size_t aad_len,
		       uint8_t *data, size_t len, const uint8_t *tag);
/* GMAC: the GCM tag of an empty plaintext with the concatenated parts as
 * AAD.  BIP-GMAC: iv = A2 | IPN, parts = { BIP AAD (20), frame body with
 * the MME MIC field as { NULL, 16 } }. */
int crypto_gmac(const struct crypto_gcm_ctx *c, const uint8_t *iv,
		size_t iv_len, const struct crypto_buf *parts,
		unsigned int nparts, uint8_t tag[16]);
void crypto_gcm_clear(struct crypto_gcm_ctx *c);

/* ------------------------------------------------------------------ */
/* CMAC (SP 800-38B, RFC 4493).  BIP-CMAC-128 uses the first 8 bytes of   */
/* the 16-byte MAC, BIP-CMAC-256 all 16.                                 */
/* ------------------------------------------------------------------ */
struct crypto_cmac_ctx {
	struct crypto_aes_key aes;
	uint8_t k1[16];
	uint8_t k2[16];
};

int crypto_cmac_setkey(struct crypto_cmac_ctx *c, const uint8_t *key,
		       size_t key_len);
void crypto_cmac(const struct crypto_cmac_ctx *c,
		 const struct crypto_buf *parts, unsigned int nparts,
		 uint8_t mac[16]);
void crypto_cmac_clear(struct crypto_cmac_ctx *c);

/* ------------------------------------------------------------------ */
/* ARC4 (the conventional library calls)                                */
/* ------------------------------------------------------------------ */
#define ARC4_MIN_KEY_SIZE 1
#define ARC4_MAX_KEY_SIZE 256
#define ARC4_BLOCK_SIZE 1

struct arc4_ctx {
	uint8_t S[256];
	uint8_t x, y;
};

/* 0 or -EINVAL (key_len outside 1..256). */
int arc4_setkey(struct arc4_ctx *ctx, const uint8_t *in_key,
		unsigned int key_len);
void arc4_crypt(struct arc4_ctx *ctx, uint8_t *out, const uint8_t *in,
		unsigned int len);

/* ------------------------------------------------------------------ */
/* WEP (and the per-packet RC4 step of TKIP)                            */
/* ------------------------------------------------------------------ */
#define CRYPTO_WEP_ICV_LEN 4

/* rc4key = IV (3) | WEP key (5 or 13), or the 16-byte TKIP per-packet key
 * from crypto_tkip_phase2().  Appends the ICV (CRC-32, little endian) at
 * data[len..len+4) -- the caller provides the room -- and RC4-encrypts
 * the len + 4 bytes in place. */
void crypto_wep_encrypt(const uint8_t *rc4key, size_t key_len, uint8_t *data,
			size_t len);
/* `len' includes the 4-byte ICV.  Decrypts in place and checks the ICV:
 * 0, -EBADMSG (buffer wiped) or -EINVAL (len < 4 or a bad key length). */
int crypto_wep_decrypt(const uint8_t *rc4key, size_t key_len, uint8_t *data,
		       size_t len);

/* ------------------------------------------------------------------ */
/* TKIP key mixing (IEEE 802.11-2020 12.5.2.5)                          */
/* ------------------------------------------------------------------ */
#define CRYPTO_TKIP_TK_LEN 16
#define CRYPTO_TKIP_P1K_LEN 5
#define CRYPTO_TKIP_RC4KEY_LEN 16

/* Phase 1: TTAK from the temporal key, the transmitter address and the
 * high 32 bits of the TSC.  Constant for 65536 packets: cache it. */
void crypto_tkip_phase1(const uint8_t tk[16], const uint8_t ta[6],
			uint32_t iv32, uint16_t p1k[5]);
/* Phase 2: the 16-byte RC4 key (WEP seed) for one packet from the TTAK
 * and the low 16 bits of the TSC.  rc4key[0..2] are the TKIP IV bytes. */
void crypto_tkip_phase2(const uint8_t tk[16], const uint16_t p1k[5],
			uint16_t iv16, uint8_t rc4key[16]);

/* ------------------------------------------------------------------ */
/* Michael (TKIP MSDU integrity)                                        */
/* ------------------------------------------------------------------ */
#define CRYPTO_MICHAEL_KEY_LEN 8
#define CRYPTO_MICHAEL_MIC_LEN 8

/* MIC over DA | SA | priority | 0 0 0 | data. */
void crypto_michael(const uint8_t key[8], const uint8_t da[6],
		    const uint8_t sa[6], unsigned int priority,
		    const uint8_t *data, size_t len, uint8_t mic[8]);
/* The same with DA, SA and priority taken from a raw 802.11 data frame
 * header (addresses by To/From DS, priority = QoS TID or 0): what the
 * conventional michael_mic(key, hdr, data, len, mic) computes.  The header
 * must be at least as long as its frame control says (24/30 bytes + QoS);
 * the caller has validated that. */
void crypto_michael_frame(const uint8_t key[8], const uint8_t *hdr,
			  const uint8_t *data, size_t len, uint8_t mic[8]);

/* ------------------------------------------------------------------ */
/* SHA-256 and HMAC-SHA256                                              */
/* ------------------------------------------------------------------ */
#define CRYPTO_SHA256_DIGEST_SIZE 32
#define CRYPTO_SHA256_BLOCK_SIZE 64

struct crypto_sha256_state {
	uint32_t h[8];
	uint64_t count; /* bytes */
	uint8_t buf[64];
};

void crypto_sha256_init(struct crypto_sha256_state *s);
void crypto_sha256_update(struct crypto_sha256_state *s, const void *data,
			  size_t len);
/* Writes the digest and wipes the state. */
void crypto_sha256_final(struct crypto_sha256_state *s, uint8_t out[32]);
void crypto_sha256(const void *data, size_t len, uint8_t out[32]);

struct crypto_hmac_sha256_state {
	struct crypto_sha256_state inner;
	struct crypto_sha256_state outer;
};

void crypto_hmac_sha256_init(struct crypto_hmac_sha256_state *s,
			     const uint8_t *key, size_t key_len);
void crypto_hmac_sha256_update(struct crypto_hmac_sha256_state *s,
			       const void *data, size_t len);
/* Writes the MAC and wipes the state. */
void crypto_hmac_sha256_final(struct crypto_hmac_sha256_state *s,
			      uint8_t out[32]);
void crypto_hmac_sha256(const uint8_t *key, size_t key_len, const void *data,
			size_t len, uint8_t out[32]);

/* ------------------------------------------------------------------ */
/* 802.11 frame helpers (raw MPDU header bytes, little-endian fields)    */
/* ------------------------------------------------------------------ */
#define CRYPTO80211_AAD_MAX 30
#define CRYPTO80211_BIP_AAD_LEN 20

/* CCMP/GCMP AAD (IEEE 802.11-2020 12.5.3.3.3): masked FC | A1 | A2 | A3 |
 * masked SC | [A4] | [masked QC], without CCM's length prefix.
 * spp_amsdu: both ends negotiated SPP A-MSDU, the A-MSDU Present bit of the
 * QC field is then protected.  `hdr_len' is the length of the header
 * buffer (for the bounds check).  Returns the AAD length (22..30), or 0
 * if hdr_len is too short for what the frame control announces. */
size_t crypto80211_ccmp_aad(const uint8_t *hdr, size_t hdr_len, int spp_amsdu,
			    uint8_t aad[CRYPTO80211_AAD_MAX]);
/* CCMP nonce: flags (priority = QoS TID or 0, bit 4 for management
 * frames) | A2 | PN (big endian).  pn: the 48-bit packet number.
 * Same bounds rule; 0 on success, -EINVAL if hdr_len is too short. */
int crypto80211_ccmp_nonce(const uint8_t *hdr, size_t hdr_len, uint64_t pn,
			   uint8_t nonce[CRYPTO_CCMP_NONCE_LEN]);
/* GCMP nonce and the BIP-GMAC nonce: A2 | PN/IPN (big endian). */
int crypto80211_gcmp_nonce(const uint8_t *hdr, size_t hdr_len, uint64_t pn,
			   uint8_t nonce[CRYPTO_GCMP_NONCE_LEN]);
/* BIP AAD: FC with Retry/PwrMgt/MoreData masked | A1 | A2 | A3.  0 or
 * -EINVAL (hdr_len < 24). */
int crypto80211_bip_aad(const uint8_t *hdr, size_t hdr_len,
			uint8_t aad[CRYPTO80211_BIP_AAD_LEN]);

/* ------------------------------------------------------------------ */
/* Utilities                                                            */
/* ------------------------------------------------------------------ */
/* Constant-time compare: 0 when equal, non-zero otherwise. */
int crypto_memneq(const void *a, const void *b, size_t n);
/* Zero memory in a way the compiler may not drop (secrets). */
void crypto_wipe(void *p, size_t n);

/* ------------------------------------------------------------------ */
/* Bring-up, self-test, acceleration                                    */
/* ------------------------------------------------------------------ */
enum crypto80211_alg {
	CRYPTO80211_ALG_AES,
	CRYPTO80211_ALG_CCM,
	CRYPTO80211_ALG_GCM,
	CRYPTO80211_ALG_CMAC,
	CRYPTO80211_ALG_ARC4,
	CRYPTO80211_ALG_WEP,
	CRYPTO80211_ALG_TKIP,
	CRYPTO80211_ALG_MICHAEL,
	CRYPTO80211_ALG_SHA256,
	CRYPTO80211_ALG_COUNT,
};

#define CRYPTO80211_ACCEL_AESNI 0x1u /* AES-NI block, CTR, CCM */
#define CRYPTO80211_ACCEL_PCLMUL 0x2u /* PCLMULQDQ GHASH */

/* Runs the known-answer self-tests of every algorithm, detects and tests
 * the accelerated paths.  Idempotent.  A failing generic test disables
 * that algorithm (crypto80211_alg_ok() == 0, its setkey returns
 * -EOPNOTSUPP); a failing accelerated test disables that acceleration.
 * Logged, never fatal.  Returns 0, or -EIO when anything failed. */
int crypto80211_init(void);
/* 1 when the algorithm passed its self-test (or the test has not run). */
int crypto80211_alg_ok(enum crypto80211_alg alg);
/* The acceleration in use (CRYPTO80211_ACCEL_*). */
unsigned int crypto80211_accel(void);
/* Restrict the acceleration to `mask' (tests and benchmarks; the
 * self-tested set is never widened).  Returns the resulting set. */
unsigned int crypto80211_accel_limit(unsigned int mask);
/* 1 when the vector unit may be borrowed here and now. */
int crypto_simd_usable(void);

/* The wireless bring-up's core-table entry (kernel/dev/nic/wireless). */
int wl_init_crypto80211(void);

#endif /* KERNEL_CRYPTO_CRYPTO80211_H */
