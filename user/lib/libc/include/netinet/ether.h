/*
 * <netinet/ether.h> -- Ethernet addresses as text.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NETINET_ETHER_H
#define _NETINET_ETHER_H

#include <netinet/if_ether.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "1:2:a:b:c:d", the hexadecimal digits without leading zeros.  The first one
 * returns a buffer the next call overwrites. */
char *ether_ntoa(const struct ether_addr *addr);
char *ether_ntoa_r(const struct ether_addr *addr, char *buf);

/* The other way; NULL for text that is not an address. */
struct ether_addr *ether_aton(const char *text);
struct ether_addr *ether_aton_r(const char *text, struct ether_addr *addr);

#ifdef __cplusplus
}
#endif

#endif /* _NETINET_ETHER_H */
