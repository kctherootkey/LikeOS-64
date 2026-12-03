/* LikeOS wireless compat layer -- the build configuration of the wireless
 * stack as the API headers and drivers test it (IS_ENABLED(CONFIG_...)),
 * and the network-namespace names of those headers: there is one network
 * namespace, so possible_net_t is empty and read_pnet() gives NULL.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_WIRELESS_CONFIG_H
#define WL_WIRELESS_CONFIG_H

#include <wl/compat.h>

/* ---- what is built in ---- */
#define CONFIG_CFG80211 1 /* kernel/net/wireless */
#define CONFIG_RFKILL 1 /* kernel/net/wireless/rfkill.c */
#define CONFIG_NL80211_TESTMODE 1 /* pass-through to the driver */
#define CONFIG_CFG80211_CRDA_SUPPORT 0 /* compiled-in regulatory database */

/* ---- network namespaces: there is one ---- */
struct net;
typedef struct {
	char _unused[0];
} possible_net_t;
static inline struct net *read_pnet(const possible_net_t *pnet)
{
	(void)pnet;
	return NULL;
}
static inline void write_pnet(possible_net_t *pnet, struct net *net)
{
	(void)pnet;
	(void)net;
}
#define init_net (*(struct net *)NULL)
static inline struct net *dev_net(const struct net_device *dev)
{
	(void)dev;
	return NULL;
}
#define net_eq(a, b) ((a) == (b))

/* ---- odds the API headers use ---- */
#ifndef NETDEV_ALIGN
#define NETDEV_ALIGN 32
#endif
#ifndef __attribute_const__
#define __attribute_const__ __attribute__((__const__))
#endif

#endif /* WL_WIRELESS_CONFIG_H */
