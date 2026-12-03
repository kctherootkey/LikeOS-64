/*
 * netmgrd: interfaces netmgrd leaves alone.
 *
 * Two reasons:
 *   - the administrator lists the interface in /etc/likeos/wifi/unmanaged
 *     (one interface name per line, '#' starts a comment; read at start and
 *     on SIGHUP), e.g. the radio hostapd runs an access point on;
 *   - a Wi-Fi interface is in a mode a station supplicant must not touch:
 *     access point, P2P group owner, AP VLAN, WDS, monitor, mesh, OCB (its
 *     nl80211 interface type, asked when it appears and again on every
 *     link event).
 * Such an interface gets no supplicant, no DHCP, no routes and no DNS from
 * netmgrd, and is not reported to clients.  When the reason goes away (the
 * name leaves the list, the interface is a station again) netmgrd takes it
 * over again.  A supplicant netmgrd stopped for this is not restarted (it
 * is gone with its interface state, iface.c).
 *
 * The parser, the list lookup and the transition decision are pure (host
 * tests: user/sbin/netmgrd/tests).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "netmgrd.h"

/* nl80211 interface types (the nl80211 interface is stable) */
#define NL80211_IFTYPE_AP 3
#define NL80211_IFTYPE_AP_VLAN 4
#define NL80211_IFTYPE_WDS 5
#define NL80211_IFTYPE_MONITOR 6
#define NL80211_IFTYPE_MESH_POINT 7
#define NL80211_IFTYPE_P2P_GO 9
#define NL80211_IFTYPE_OCB 11

static char g_unmanaged[UNMANAGED_MAX][16];
static int g_nunmanaged;

static int name_char_ok(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
	       c == ':' || c == '@';
}

int unmanaged_parse(const char *text, size_t len, char (*names)[16], int max)
{
	size_t pos = 0;
	int n = 0;

	while (pos < len) {
		size_t start = pos, end, k;
		int ok = 1, dup = 0;

		while (pos < len && text[pos] != '\n')
			pos++;
		end = pos;
		pos++; /* the newline */
		/* a comment ends the line's content */
		for (k = start; k < end; k++)
			if (text[k] == '#') {
				end = k;
				break;
			}
		while (start < end && (text[start] == ' ' || text[start] == '\t' ||
				       text[start] == '\r'))
			start++;
		while (end > start && (text[end - 1] == ' ' ||
				       text[end - 1] == '\t' ||
				       text[end - 1] == '\r'))
			end--;
		if (end == start)
			continue;
		if (end - start > 15)
			ok = 0;
		for (k = start; ok && k < end; k++)
			if (!name_char_ok(text[k]))
				ok = 0;
		if (!ok) {
			log_warn("unmanaged list: ignoring a line that is not an interface name");
			continue;
		}
		for (int j = 0; j < n; j++)
			if (strlen(names[j]) == end - start &&
			    !memcmp(names[j], text + start, end - start))
				dup = 1;
		if (dup)
			continue;
		if (n == max) {
			log_warn("unmanaged list: more than %d names, the rest ignored",
				 max);
			break;
		}
		memcpy(names[n], text + start, end - start);
		names[n][end - start] = '\0';
		n++;
	}
	return n;
}

int unmanaged_load(const char *path)
{
	char buf[4096];
	long n = read_file(path, buf, sizeof(buf));

	if (n < 0) {
		/* no file: every interface is netmgrd's */
		g_nunmanaged = 0;
		return 0;
	}
	g_nunmanaged = unmanaged_parse(buf, (size_t)n, g_unmanaged,
				       UNMANAGED_MAX);
	for (int i = 0; i < g_nunmanaged; i++)
		log_info("%s: listed as unmanaged", g_unmanaged[i]);
	return g_nunmanaged;
}

int unmanaged_listed(const char *name)
{
	for (int i = 0; i < g_nunmanaged; i++)
		if (!strcmp(g_unmanaged[i], name))
			return 1;
	return 0;
}

int nl80211_iftype_foreign(int iftype)
{
	switch (iftype) {
	case NL80211_IFTYPE_AP:
	case NL80211_IFTYPE_AP_VLAN:
	case NL80211_IFTYPE_WDS:
	case NL80211_IFTYPE_MONITOR:
	case NL80211_IFTYPE_MESH_POINT:
	case NL80211_IFTYPE_P2P_GO:
	case NL80211_IFTYPE_OCB:
		return 1;
	default:
		return 0;
	}
}

int iface_mode_eval(int *left_alone, int listed, int foreign)
{
	int alone = listed || foreign;

	if (alone == *left_alone)
		return MODE_KEEP;
	*left_alone = alone;
	return alone ? MODE_LEAVE : MODE_TAKE;
}
