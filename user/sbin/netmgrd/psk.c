/*
 * netmgrd: the WPA passphrase -> PMK derivation (IEEE 802.11 Annex J:
 * PBKDF2-HMAC-SHA1, 4096 iterations, the SSID as salt, 32 bytes), with its
 * own SHA-1 (FIPS 180-4) and HMAC (RFC 2104).  Every intermediate buffer is
 * wiped.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "psk.h"

struct sha1 {
	uint32_t h[5];
	uint64_t len;
	uint8_t buf[64];
	size_t n;
};

static uint32_t rol(uint32_t x, int n)
{
	return x << n | x >> (32 - n);
}

static void sha1_block(struct sha1 *s, const uint8_t *p)
{
	uint32_t w[80], a, b, c, d, e, t;

	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 80; i++)
		w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	a = s->h[0];
	b = s->h[1];
	c = s->h[2];
	d = s->h[3];
	e = s->h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;

		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5a827999u;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1u;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdcu;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6u;
		}
		t = rol(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = t;
	}
	s->h[0] += a;
	s->h[1] += b;
	s->h[2] += c;
	s->h[3] += d;
	s->h[4] += e;
	psk_wipe(w, sizeof(w));
}

static void sha1_init(struct sha1 *s)
{
	s->h[0] = 0x67452301u;
	s->h[1] = 0xefcdab89u;
	s->h[2] = 0x98badcfeu;
	s->h[3] = 0x10325476u;
	s->h[4] = 0xc3d2e1f0u;
	s->len = 0;
	s->n = 0;
}

static void sha1_update(struct sha1 *s, const void *data, size_t len)
{
	const uint8_t *p = data;

	s->len += len;
	while (len) {
		size_t k = 64 - s->n;

		if (k > len)
			k = len;
		memcpy(s->buf + s->n, p, k);
		s->n += k;
		p += k;
		len -= k;
		if (s->n == 64) {
			sha1_block(s, s->buf);
			s->n = 0;
		}
	}
}

static void sha1_final(struct sha1 *s, uint8_t out[20])
{
	uint64_t bits = s->len * 8;
	uint8_t pad = 0x80, z = 0, l[8];

	sha1_update(s, &pad, 1);
	while (s->n != 56)
		sha1_update(s, &z, 1);
	for (int i = 0; i < 8; i++)
		l[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha1_update(s, l, 8);
	for (int i = 0; i < 5; i++) {
		out[4 * i] = (uint8_t)(s->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)s->h[i];
	}
	psk_wipe(s, sizeof(*s));
}

void psk_wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;

	while (n--)
		*v++ = 0;
}

void psk_sha1(const void *data, size_t len, uint8_t out[20])
{
	struct sha1 s;

	sha1_init(&s);
	sha1_update(&s, data, len);
	sha1_final(&s, out);
}

/* HMAC with precomputed inner/outer states (PBKDF2 runs 8192 of them). */
struct hmac {
	struct sha1 in, out;
};

static void hmac_init(struct hmac *h, const uint8_t *key, size_t klen)
{
	uint8_t k[64], pad[64], kh[20];

	memset(k, 0, sizeof(k));
	if (klen > 64) {
		psk_sha1(key, klen, kh);
		memcpy(k, kh, 20);
	} else {
		memcpy(k, key, klen);
	}
	for (int i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x36;
	sha1_init(&h->in);
	sha1_update(&h->in, pad, 64);
	for (int i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x5c;
	sha1_init(&h->out);
	sha1_update(&h->out, pad, 64);
	psk_wipe(k, sizeof(k));
	psk_wipe(pad, sizeof(pad));
	psk_wipe(kh, sizeof(kh));
}

static void hmac_run(const struct hmac *h, const uint8_t *msg, size_t len,
		     uint8_t out[20])
{
	struct sha1 s = h->in;
	uint8_t ih[20];

	sha1_update(&s, msg, len);
	sha1_final(&s, ih);
	s = h->out;
	sha1_update(&s, ih, 20);
	sha1_final(&s, out);
	psk_wipe(ih, sizeof(ih));
}

void psk_hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *msg,
		   size_t len, uint8_t out[20])
{
	struct hmac h;

	hmac_init(&h, key, klen);
	hmac_run(&h, msg, len, out);
	psk_wipe(&h, sizeof(h));
}

int psk_pbkdf2_sha1(const uint8_t *pass, size_t plen, const uint8_t *salt,
		    size_t slen, unsigned iter, uint8_t *out, size_t olen)
{
	struct hmac h;
	uint8_t msg[64 + 4], u[20], t[20];
	uint32_t block = 1;

	if (slen > 64 || iter == 0)
		return -1;
	hmac_init(&h, pass, plen);
	while (olen) {
		size_t k = olen < 20 ? olen : 20;

		memcpy(msg, salt, slen);
		msg[slen] = (uint8_t)(block >> 24);
		msg[slen + 1] = (uint8_t)(block >> 16);
		msg[slen + 2] = (uint8_t)(block >> 8);
		msg[slen + 3] = (uint8_t)block;
		hmac_run(&h, msg, slen + 4, u);
		memcpy(t, u, 20);
		for (unsigned i = 1; i < iter; i++) {
			hmac_run(&h, u, 20, u);
			for (int j = 0; j < 20; j++)
				t[j] ^= u[j];
		}
		memcpy(out, t, k);
		out += k;
		olen -= k;
		block++;
	}
	psk_wipe(&h, sizeof(h));
	psk_wipe(u, sizeof(u));
	psk_wipe(t, sizeof(t));
	psk_wipe(msg, sizeof(msg));
	return 0;
}

int psk_passphrase_ok(const char *pass, size_t len)
{
	if (len < 8 || len > 63)
		return 0;
	for (size_t i = 0; i < len; i++)
		if ((unsigned char)pass[i] < 32 || (unsigned char)pass[i] > 126)
			return 0;
	return 1;
}

int psk_derive_pmk(const char *pass, size_t plen, const uint8_t *ssid,
		   size_t slen, uint8_t pmk[32])
{
	if (!psk_passphrase_ok(pass, plen) || slen < 1 || slen > 32)
		return -1;
	return psk_pbkdf2_sha1((const uint8_t *)pass, plen, ssid, slen, 4096,
			       pmk, 32);
}
