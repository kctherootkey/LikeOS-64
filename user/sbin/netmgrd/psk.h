/*
 * netmgrd: WPA passphrase -> PMK (PBKDF2-HMAC-SHA1), see psk.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_PSK_H
#define NETMGRD_PSK_H

#include <stddef.h>
#include <stdint.h>

/* Clear memory in a way the compiler keeps. */
void psk_wipe(void *p, size_t n);
void psk_sha1(const void *data, size_t len, uint8_t out[20]);
void psk_hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *msg,
		   size_t len, uint8_t out[20]);
/* PBKDF2 (RFC 8018) with HMAC-SHA1; salt <= 64 bytes.  0 or -1. */
int psk_pbkdf2_sha1(const uint8_t *pass, size_t plen, const uint8_t *salt,
		    size_t slen, unsigned iter, uint8_t *out, size_t olen);
/* A WPA passphrase: 8..63 printable ASCII characters. */
int psk_passphrase_ok(const char *pass, size_t len);
/* The PMK of a WPA-PSK network: 0, or -1 for a bad passphrase/SSID. */
int psk_derive_pmk(const char *pass, size_t plen, const uint8_t *ssid,
		   size_t slen, uint8_t pmk[32]);

#endif
