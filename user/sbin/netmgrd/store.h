/*
 * netmgrd: saved Wi-Fi networks, the radio state and remembered leases on
 * disk.
 *
 *   /etc/likeos/wifi/                0700 root
 *   /etc/likeos/wifi/networks/       0700 root, one <ssid-hex>.conf (0600)
 *                                    per saved network
 *   /etc/likeos/wifi/state           0600: wifi=0|1, airplane=0|1
 *   /var/lib/netmgr/<if>-<key>.lease 0600: the last lease per network
 *
 * A network file is "key=value" lines: version, ssid (hex), security,
 * psk (the 64-hex PMK derived from the passphrase), sae (the passphrase in
 * hex, only for WPA3/transition networks: SAE needs the passphrase
 * itself), autoconnect, priority, hidden, last (wall-clock seconds).  Every
 * write goes to a temporary file in the same directory, is fsync'ed and
 * renamed over the old one.  Secrets are wiped from memory when a record
 * is freed.
 *
 * The parse/format functions are pure (host-tested); the file functions
 * take the directory so the tests run in a scratch directory.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_STORE_H
#define NETMGRD_STORE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "dhcp.h"

#define STORE_SAE_MAX 128

struct known_net {
	struct known_net *next;
	uint8_t ssid[32];
	int ssid_len;
	char security[16]; /* NMP_SEC_* */
	char psk[65]; /* PMK as 64 hex digits, "" = none */
	uint8_t sae[STORE_SAE_MAX]; /* SAE passphrase */
	int sae_len;
	int autoconnect;
	int priority; /* -1000..1000 */
	int hidden;
	int64_t last_connected;
};

/* Pure: text <-> record.  store_parse returns 0 or -1 (malformed or
 * incomplete: missing ssid/security, a secret the security needs). */
int store_parse(const char *text, size_t len, struct known_net *k);
/* The file text; returns its length or -1 (does not fit). */
long store_format(const struct known_net *k, char *buf, size_t cap);
/* The file name of a network: "<ssid hex>.conf" (cap >= 70). */
void store_name(const uint8_t *ssid, int len, char *out, size_t cap);
/* Is the record complete for its security class? */
int store_valid(const struct known_net *k);

/* Files. */
int store_load_all(const char *dir, struct known_net **list);
int store_save(const char *dir, const struct known_net *k);
int store_remove(const char *dir, const uint8_t *ssid, int len);
void store_free(struct known_net *k); /* wipes */
void store_free_all(struct known_net *list);

struct radio_state {
	int wifi_enabled;
	int airplane;
};
int state_load(const char *path, struct radio_state *st); /* defaults on error */
int state_save(const char *dir, const char *name, const struct radio_state *st);

/* A remembered lease: the address and its wall-clock expiry. */
int lease_save(const char *dir, const char *name, uint32_t addr,
	       int64_t expires_wall);
/* 0 and *addr when there is one that has not expired at `now_wall'. */
int lease_load(const char *dir, const char *name, int64_t now_wall,
	       uint32_t *addr);

/* Write `data' to dir/name atomically (temporary file, fsync, rename,
 * fsync of the directory), mode `mode'.  0 or -errno. */
int file_write_atomic(const char *dir, const char *name, const void *data,
		      size_t len, mode_t mode);
/* mkdir -p with the last component's mode set to `mode' and owned by root
 * (an existing directory with the wrong mode is fixed).  0 or -errno. */
int ensure_dir(const char *path, mode_t mode);

#endif
