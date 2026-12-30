/*
 * ether_ntoa / ether_aton -- Ethernet addresses as text.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <netinet/ether.h>
#include <stddef.h>
#include <stdio.h>

char *ether_ntoa_r(const struct ether_addr *addr, char *buf)
{
	const uint8_t *a = addr->ether_addr_octet;

	sprintf(buf, "%x:%x:%x:%x:%x:%x", a[0], a[1], a[2], a[3], a[4], a[5]);
	return buf;
}

char *ether_ntoa(const struct ether_addr *addr)
{
	static char buf[sizeof("00:00:00:00:00:00")];

	return ether_ntoa_r(addr, buf);
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

struct ether_addr *ether_aton_r(const char *text, struct ether_addr *addr)
{
	for (int i = 0; i < ETH_ALEN; i++) {
		int high, low;

		if (i > 0 && *text++ != ':')
			return NULL;
		high = hex_digit(*text);
		if (high < 0)
			return NULL;
		text++;
		low = hex_digit(*text);
		if (low >= 0) {
			high = high * 16 + low;
			text++;
		}
		addr->ether_addr_octet[i] = (uint8_t)high;
	}
	return *text == '\0' ? addr : NULL;
}

struct ether_addr *ether_aton(const char *text)
{
	static struct ether_addr addr;

	return ether_aton_r(text, &addr);
}
