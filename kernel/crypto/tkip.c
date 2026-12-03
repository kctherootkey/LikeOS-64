/* LikeOS -- TKIP: key mixing (IEEE 802.11-2020 12.5.2.5) and the Michael
 * MIC (12.5.2.3).
 *
 * Split with the SoftMAC stack: this file has the pure functions -- phase
 * 1 (TK, TA, IV32 -> TTAK), phase 2 (TK, TTAK, IV16 -> 16-byte RC4 key),
 * Michael over a buffer.  The per-packet RC4 + ICV step is
 * crypto_wep_encrypt/decrypt() with that RC4 key.  The stack keeps the
 * state: TSC/IV handling, the cached TTAK per IV32 (TX and per RX queue),
 * replay counters, MIC-failure countermeasures, building the TKIP header.
 *
 * The 16-bit S-box of the key mixing is two AES S-box columns:
 * S(v) = T[lo(v)] ^ swap16(T[hi(v)]) with T[x] = 2*S(x) << 8 | 3*S(x),
 * read off the AES table (cr_te0).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "cr_local.h"

static inline uint16_t tkip_t(uint32_t x)
{
	uint32_t te = cr_te0[x & 0xff];

	return (uint16_t)((te & 0xff) << 8 | te >> 24);
}

static inline uint16_t tkip_s(uint16_t v)
{
	uint16_t hi = tkip_t((uint32_t)v >> 8);

	return tkip_t(v) ^ (uint16_t)(hi << 8 | hi >> 8);
}

static inline uint16_t tk16(const uint8_t *tk, unsigned int off)
{
	return (uint16_t)(tk[off] | tk[off + 1] << 8);
}

static inline uint16_t ror16_1(uint16_t v)
{
	return (uint16_t)(v >> 1 | v << 15);
}

void crypto_tkip_phase1(const uint8_t tk[16], const uint8_t ta[6],
			uint32_t iv32, uint16_t p1k[5])
{
	uint16_t t[5];

	t[0] = (uint16_t)iv32;
	t[1] = (uint16_t)(iv32 >> 16);
	t[2] = tk16(ta, 0);
	t[3] = tk16(ta, 2);
	t[4] = tk16(ta, 4);
	for (unsigned int i = 0; i < 8; i++) {
		unsigned int j = 2 * (i & 1);

		t[0] = (uint16_t)(t[0] + tkip_s(t[4] ^ tk16(tk, 0 + j)));
		t[1] = (uint16_t)(t[1] + tkip_s(t[0] ^ tk16(tk, 4 + j)));
		t[2] = (uint16_t)(t[2] + tkip_s(t[1] ^ tk16(tk, 8 + j)));
		t[3] = (uint16_t)(t[3] + tkip_s(t[2] ^ tk16(tk, 12 + j)));
		t[4] = (uint16_t)(t[4] + tkip_s(t[3] ^ tk16(tk, 0 + j)) + i);
	}
	for (int i = 0; i < 5; i++)
		p1k[i] = t[i];
}

void crypto_tkip_phase2(const uint8_t tk[16], const uint16_t p1k[5],
			uint16_t iv16, uint8_t rc4key[16])
{
	uint16_t p[6];

	for (int i = 0; i < 5; i++)
		p[i] = p1k[i];
	p[5] = (uint16_t)(p1k[4] + iv16);

	p[0] = (uint16_t)(p[0] + tkip_s(p[5] ^ tk16(tk, 0)));
	p[1] = (uint16_t)(p[1] + tkip_s(p[0] ^ tk16(tk, 2)));
	p[2] = (uint16_t)(p[2] + tkip_s(p[1] ^ tk16(tk, 4)));
	p[3] = (uint16_t)(p[3] + tkip_s(p[2] ^ tk16(tk, 6)));
	p[4] = (uint16_t)(p[4] + tkip_s(p[3] ^ tk16(tk, 8)));
	p[5] = (uint16_t)(p[5] + tkip_s(p[4] ^ tk16(tk, 10)));
	p[0] = (uint16_t)(p[0] + ror16_1(p[5] ^ tk16(tk, 12)));
	p[1] = (uint16_t)(p[1] + ror16_1(p[0] ^ tk16(tk, 14)));
	p[2] = (uint16_t)(p[2] + ror16_1(p[1]));
	p[3] = (uint16_t)(p[3] + ror16_1(p[2]));
	p[4] = (uint16_t)(p[4] + ror16_1(p[3]));
	p[5] = (uint16_t)(p[5] + ror16_1(p[4]));

	/* WEP seed: the IV bytes (the middle one avoids weak RC4 keys),
	 * then the mixed key */
	rc4key[0] = (uint8_t)(iv16 >> 8);
	rc4key[1] = (uint8_t)(((iv16 >> 8) | 0x20) & 0x7f);
	rc4key[2] = (uint8_t)iv16;
	rc4key[3] = (uint8_t)(((p[5] ^ tk16(tk, 0)) >> 1) & 0xff);
	for (int i = 0; i < 6; i++) {
		rc4key[4 + 2 * i] = (uint8_t)p[i];
		rc4key[5 + 2 * i] = (uint8_t)(p[i] >> 8);
	}
	crypto_wipe(p, sizeof(p));
}

/* ---- Michael ---- */
struct michael {
	uint32_t l, r;
};

static inline void michael_block(struct michael *m, uint32_t w)
{
	uint32_t l = m->l ^ w, r = m->r;

	r ^= cr_rol32(l, 17);
	l += r;
	r ^= ((l & 0xff00ff00u) >> 8) | ((l & 0x00ff00ffu) << 8);
	l += r;
	r ^= cr_rol32(l, 3);
	l += r;
	r ^= cr_ror32(l, 2);
	l += r;
	m->l = l;
	m->r = r;
}

/* data, 0x5a, zeros to a whole word, one zero word; then the MIC */
static void michael_finish(struct michael *m, const uint8_t *data, size_t len,
			   uint8_t mic[8])
{
	size_t full = len & ~(size_t)3;
	uint32_t last = 0x5a;

	for (size_t i = 0; i < full; i += 4)
		michael_block(m, cr_get_le32(data + i));
	for (size_t k = len - full; k; k--)
		last = last << 8 | data[full + k - 1];
	michael_block(m, last);
	michael_block(m, 0);
	cr_put_le32(mic, m->l);
	cr_put_le32(mic + 4, m->r);
	crypto_wipe(m, sizeof(*m));
}

/* Michael over the bytes alone (the algorithm's own test vectors). */
void cr_michael_raw(const uint8_t key[8], const uint8_t *data, size_t len,
		    uint8_t mic[8])
{
	struct michael m;

	m.l = cr_get_le32(key);
	m.r = cr_get_le32(key + 4);
	michael_finish(&m, data, len, mic);
}

void crypto_michael(const uint8_t key[8], const uint8_t da[6],
		    const uint8_t sa[6], unsigned int priority,
		    const uint8_t *data, size_t len, uint8_t mic[8])
{
	struct michael m;

	m.l = cr_get_le32(key);
	m.r = cr_get_le32(key + 4);
	/* DA | SA | priority | 0 0 0 */
	michael_block(&m, cr_get_le32(da));
	michael_block(&m, (uint32_t)da[4] | (uint32_t)da[5] << 8 |
				  (uint32_t)sa[0] << 16 | (uint32_t)sa[1] << 24);
	michael_block(&m, cr_get_le32(sa + 2));
	michael_block(&m, priority & 0xff);
	michael_finish(&m, data, len, mic);
}

void crypto_michael_frame(const uint8_t key[8], const uint8_t *hdr,
			  const uint8_t *data, size_t len, uint8_t mic[8])
{
	unsigned int fc1 = hdr[1];
	int tods = fc1 & 0x01, fromds = fc1 & 0x02;
	const uint8_t *a1 = hdr + 4, *a2 = hdr + 10, *a3 = hdr + 16,
		      *a4 = hdr + 24;
	const uint8_t *da = tods ? a3 : a1;
	const uint8_t *sa = fromds ? (tods ? a4 : a3) : a2;
	unsigned int prio = 0;

	/* QoS data: type 2, subtype bit 3 */
	if ((hdr[0] & 0x0c) == 0x08 && (hdr[0] & 0x80))
		prio = hdr[(tods && fromds) ? 30 : 24] & 0x0f;
	crypto_michael(key, da, sa, prio, data, len, mic);
}
