/*
 * libnetmgr internals: the record parsers (exposed for the host tests).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGR_INTERNAL_H
#define NETMGR_INTERNAL_H

#include "netmgr/netmgr.h"

#ifdef NM_HOST_TEST
#define NM_EXPORT
#else
#define NM_EXPORT __attribute__((visibility("default")))
#endif

/* Parse one record line (split into tokens; tok[0] is the record kind).
 * 0 on success, -1 when malformed. */
int nm_parse_iface(char *const *tok, int n, struct nm_iface *out);
int nm_parse_radio(char *const *tok, int n, struct nm_status *st);
int nm_parse_network(char *const *tok, int n, struct nm_network *out);
int nm_parse_known(char *const *tok, int n, struct nm_known *out);
/* An event payload ("0 EVENT <kind> ..." first line). */
int nm_parse_event(const char *payload, size_t len, struct nm_event *ev);
/* Parse the reply header line: 0 = OK, else -errno (msg copied to err). */
int nm_parse_reply_head(const char *line, uint32_t tag, char *err,
			size_t errcap);

int nm_parse_ipv4(const char *s, uint32_t *out);
int nm_parse_mac(const char *s, uint8_t mac[6]);
int nm_parse_ssid(const char *s, struct nm_ssid *out);

#endif
