/*
 * netmgrd: parsers for what the Wi-Fi supplicant's control interface says
 * (replies and unsolicited events).  Pure functions over untrusted text:
 * every field is bounds-checked, nothing is trusted to be terminated, and
 * malformed input is skipped (a line) or refused (a reply), never crashes.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_WPAPARSE_H
#define NETMGRD_WPAPARSE_H

#include <stddef.h>
#include <stdint.h>

#define WPA_SSID_MAX 32

struct wpa_bss {
	int id; /* the supplicant's BSS id, -1 from SCAN_RESULTS */
	uint8_t bssid[6];
	int freq; /* MHz */
	int level; /* dBm */
	const char *security; /* NMP_SEC_* (static string) */
	uint8_t ssid[WPA_SSID_MAX];
	int ssid_len;
	int hidden; /* no SSID broadcast (empty or all NUL) */
	int mesh_or_ibss; /* not an access point */
};

/* Decode the supplicant's SSID text (printf_encode format: \\ \" \e \n \r
 * \t \xNN, other bytes 0x20..0x7e as they are).  Returns the length or -1
 * (bad escape, more than `cap' bytes). */
int wpa_ssid_decode(const char *txt, size_t txtlen, uint8_t *out, size_t cap);
/* Encode bytes as hex (2*len chars + NUL) for SET_NETWORK ssid. */
void wpa_hex(const uint8_t *in, size_t len, char *out);

/* The security class (NMP_SEC_*) of a BSS from its flags text
 * ("[WPA2-PSK-CCMP][ESS]"). */
const char *wpa_flags_security(const char *flags, size_t len);

/* SCAN_RESULTS: a header line, then "bssid\tfreq\tlevel\tflags\tssid"
 * lines.  Returns the number of entries stored (malformed lines skipped),
 * -1 when the header is missing. */
int wpa_parse_scan_results(const char *text, size_t len, struct wpa_bss *out,
			   int max);

/* "BSS RANGE=<n>- MASK=0x21887" replies: "key=value" lines, each entry
 * ending in "====" (and the last of the table followed by "####").
 * Stores up to `max' entries; *last_id is the highest id seen (unchanged
 * when none), *end is set when the table's end marker was seen. */
int wpa_parse_bss_chunk(const char *text, size_t len, struct wpa_bss *out,
			int max, int *last_id, int *end);
#define WPA_BSS_MASK "0x21887" /* id bssid freq level flags ssid delim */

enum wpa_ev_type {
	WPA_EV_NONE = 0,
	WPA_EV_CONNECTED,
	WPA_EV_DISCONNECTED,
	WPA_EV_SCAN_RESULTS,
	WPA_EV_SCAN_FAILED,
	WPA_EV_TEMP_DISABLED,
	WPA_EV_REENABLED,
	WPA_EV_AUTH_REJECT,
	WPA_EV_ASSOC_REJECT,
	WPA_EV_NOT_FOUND,
	WPA_EV_TERMINATING,
	WPA_EV_EAP_FAILURE,
	WPA_EV_HANDSHAKE_FAILED,
};

/* Temporary-disable reasons. */
#define WPA_TD_OTHER 0
#define WPA_TD_WRONG_KEY 1
#define WPA_TD_AUTH_FAILED 2
#define WPA_TD_CONN_FAILED 3

struct wpa_event {
	enum wpa_ev_type type;
	uint8_t bssid[6];
	int net_id; /* -1 when not given */
	int reason; /* DISCONNECTED: 802.11 reason; TEMP_DISABLED: WPA_TD_* */
	int status; /* AUTH/ASSOC-REJECT status code */
	int locally; /* DISCONNECTED: locally generated */
};

/* One unsolicited message ("<3>CTRL-EVENT-..."): 0 and *ev (type NONE for
 * a message the daemon does not act on), -1 when it is not an event. */
int wpa_parse_event(const char *msg, size_t len, struct wpa_event *ev);

struct wpa_status {
	char state[24]; /* wpa_state=COMPLETED */
	uint8_t bssid[6];
	int have_bssid;
	int freq;
	uint8_t ssid[WPA_SSID_MAX];
	int ssid_len; /* -1 when none */
	int id; /* -1 when none */
	char key_mgmt[32];
};

/* STATUS reply (key=value lines). 0 or -1. */
int wpa_parse_status(const char *text, size_t len, struct wpa_status *st);

/* An ADD_NETWORK reply: the network id (0..65535) or -1. */
int wpa_parse_id(const char *text, size_t len);
/* "OK\n" -> 1, else 0. */
int wpa_reply_ok(const char *text, size_t len);

/* "aa:bb:cc:dd:ee:ff" (exactly 17 chars at s) -> 0. */
int wpa_parse_mac(const char *s, size_t len, uint8_t mac[6]);

#endif
