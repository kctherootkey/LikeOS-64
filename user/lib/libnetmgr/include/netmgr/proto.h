/*
 * netmgr protocol: the wire format between netmgrd and its clients
 * (libnetmgr, and through it the wifi command and the desktop).
 *
 * Transport: a UNIX stream socket, NMP_SOCKET_PATH.  Every message is a
 * frame: a 4-byte length (little-endian, unsigned) followed by that many
 * bytes of payload.  A request is at most NMP_REQ_MAX bytes, a reply or an
 * event at most NMP_MSG_MAX; a peer that sends more is disconnected.
 *
 * Payload: one or more text lines, each ending in '\n'.  A line is tokens
 * separated by exactly one space; tokens after the first one or two are
 * `key=value'.  A value has every byte outside 0x21..0x7e, and '%' and '=',
 * written as %XX (two uppercase hex digits), so an SSID (any 0..32 bytes)
 * or a password travels unchanged and a line can never be split or forged.
 *
 *   request  "<tag> <VERB> [key=value ...]"           (one line)
 *   reply    "<tag> OK" followed by record lines, or
 *            "<tag> ERR <ERRNAME> <encoded message>"
 *   event    "0 EVENT <kind> [key=value ...]" (+ record lines)
 *
 * <tag> is a decimal number 1..4294967295 the client chooses; the reply
 * carries the same tag.  Events carry tag 0 and are only sent to
 * connections that asked for them (SUBSCRIBE).
 *
 * Nothing in this file allocates, opens or blocks: it only computes, so it
 * is shared by the daemon and the library and tested on the build machine.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGR_PROTO_H
#define NETMGR_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define NMP_SOCKET_PATH "/var/run/netmgr/socket"
#define NMP_VERSION 1
#define NMP_REQ_MAX 4096 /* bytes of payload, client -> daemon */
#define NMP_MSG_MAX (128 * 1024) /* bytes of payload, daemon -> client */
#define NMP_MAX_TOKENS 40
#define NMP_SSID_MAX 32

/* Encode `n' bytes of `src' into `dst' (NUL-terminated).  Returns the length
 * the encoded text needs (without the NUL); when that is >= cap the output is
 * cut at a whole escape and the caller treats it as too long. */
size_t nmp_encode(char *dst, size_t cap, const void *src, size_t n);

/* Decode a value into `dst' (cap bytes; NUL-terminated after the data, which
 * may itself contain NUL bytes).  Returns the decoded length, or -1 when the
 * text is malformed (a bad escape, a byte that should have been escaped) or
 * does not fit in cap - 1 bytes. */
long nmp_decode(void *dst, size_t cap, const char *src);

/* Split one line (no '\n') into tokens in place.  Returns the count, or -1
 * when the line has an empty token (two blanks, a leading or trailing blank),
 * a NUL or control byte, or more than `max' tokens. */
int nmp_split(char *line, char **tok, int max);

/* For `key=value' tokens: the value of `key' among tok[first..n-1], or NULL.
 * A key that appears twice sets *dup (when dup is not NULL). */
const char *nmp_find(char *const *tok, int n, int first, const char *key,
		     int *dup);

/* Strict unsigned decimal: digits only, no sign or blanks, <= max. */
int nmp_parse_u64(const char *s, uint64_t max, uint64_t *out);
/* Strict signed decimal (optional leading '-'), within [min, max]. */
int nmp_parse_i64(const char *s, int64_t min, int64_t max, int64_t *out);
/* "0" or "1" (also "on"/"off", "yes"/"no"): 0 or 1, -1 otherwise. */
int nmp_parse_bool(const char *s);

/* The conventional name of an errno value ("EPERM"); "EIO" when unknown.
 * nmp_errnum is the inverse (EIO for an unknown name). */
const char *nmp_errname(int err);
int nmp_errnum(const char *name);

/* A message under construction in a caller-provided buffer.  The add
 * functions do nothing once it overflowed; nmp_msg_overflow() says so. */
struct nmp_msg {
	char *buf;
	size_t cap;
	size_t len;
	size_t line_start;
	int overflow;
};

void nmp_msg_init(struct nmp_msg *m, char *buf, size_t cap);
/* Start a line with a bare word (a tag, a verb, a record kind). */
void nmp_msg_line(struct nmp_msg *m, const char *word);
void nmp_msg_word(struct nmp_msg *m, const char *word);
void nmp_msg_u64(struct nmp_msg *m, uint64_t v); /* bare decimal word */
void nmp_msg_kv(struct nmp_msg *m, const char *key, const char *value);
void nmp_msg_kv_bytes(struct nmp_msg *m, const char *key, const void *data,
		      size_t len);
void nmp_msg_kv_u64(struct nmp_msg *m, const char *key, uint64_t v);
void nmp_msg_kv_i64(struct nmp_msg *m, const char *key, int64_t v);
/* An encoded bare token (the message text of an ERR reply). */
void nmp_msg_enc(struct nmp_msg *m, const char *text);
/* End the current line with '\n'. */
void nmp_msg_end(struct nmp_msg *m);
int nmp_msg_overflow(const struct nmp_msg *m);

/* Frame header helpers: 4 bytes, little-endian. */
void nmp_put_len(uint8_t hdr[4], uint32_t len);
uint32_t nmp_get_len(const uint8_t hdr[4]);

/* The next line of a payload: *pos is advanced past it, the line is copied
 * into `line' (cap bytes) without its '\n'.  Returns the line's length, -1
 * at the end of the payload, -2 for a line that is too long or does not end
 * in '\n'. */
long nmp_next_line(const char *payload, size_t len, size_t *pos, char *line,
		   size_t cap);

/* Signal strength in dBm -> 0..4 bars (the desktop and `wifi list'). */
int nmp_signal_bars(int dbm);
/* Signal strength in dBm -> 0..100 % (a linear scale -90..-30 dBm). */
int nmp_signal_percent(int dbm);

/* Interface state and failure reason names on the wire, by number (the
 * NM_STATE_* and NM_FAIL_* values of <netmgr/netmgr.h>).  The lookups
 * return -1 for an unknown name. */
const char *nmp_state_name(int state);
int nmp_state_num(const char *name);
const char *nmp_fail_name(int reason);
int nmp_fail_num(const char *name);

/*
 * Requests (all may carry nothing else than listed; unknown keys are
 * refused).  R = read-only, open to everybody; M = a change, root or the
 * console user only.
 *
 *   R HELLO version=1           -> "hello version=1 may=0|1"
 *   R SUBSCRIBE                 this connection receives events from now on
 *   R STATUS                    -> "radio ..." and one "iface ..." per interface
 *   R NETWORKS [iface=]         -> one "net ..." per network, strongest first
 *   R KNOWN                     -> one "known ..." per saved network
 *   M SCAN [iface=]
 *   M CONNECT ssid= [password=] [security=] [hidden=0|1] [autoconnect=0|1]
 *             [iface=]
 *   M DISCONNECT [iface=]
 *   M FORGET ssid=
 *   M AUTOCONNECT ssid= on=0|1
 *   M PRIORITY ssid= value=-1000..1000
 *   M RADIO on=0|1
 *   M AIRPLANE on=0|1
 *
 * Records:
 *   radio wifi=on|off|hard airplane=0|1 rfkill=0|1 primary=<ifname or empty>
 *   iface name= kind=wired|wifi state= carrier=0|1 primary=0|1 mac=
 *         addr= mask= gw= dns=a,b metric= source=dhcp|kernel| expires=
 *         [ssid= bssid= freq= signal= security=]        (dotted quads)
 *   net iface= ssid= security= signal= freq= bssid= count= known=0|1
 *       current=0|1 autoconnect=0|1
 *   known ssid= security= autoconnect=0|1 priority= hidden=0|1 last=
 *
 * Events ("0 EVENT <kind> ..."):
 *   state iface= state=           scan iface=
 *   failed iface= ssid= reason=   radio wifi= airplane=
 *   known                         primary iface=
 *   ifaces                        connected iface= ssid=
 */

/* The security classes netmgrd reports and accepts. */
#define NMP_SEC_OPEN "open"
#define NMP_SEC_OWE "owe"
#define NMP_SEC_WEP "wep"
#define NMP_SEC_WPA2 "wpa2" /* WPA/WPA2 Personal (PSK) */
#define NMP_SEC_WPA3 "wpa3" /* WPA3 Personal (SAE) */
#define NMP_SEC_WPA2_WPA3 "wpa2-wpa3" /* transition mode: PSK and SAE */
#define NMP_SEC_ENTERPRISE "enterprise" /* 802.1X */

#endif
