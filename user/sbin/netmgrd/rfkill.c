/*
 * netmgrd: the radio switches (/dev/rfkill).
 *
 * The device delivers one 8-byte event per switch when opened (op ADD) and
 * on every change; writing an event with op CHANGE_ALL soft-blocks or
 * unblocks every switch of a type.  netmgrd keeps the switches matching
 * the saved state: Wi-Fi on/off (type WLAN) and airplane mode (all
 * types; Wi-Fi may be switched on again in airplane mode).  A change made
 * elsewhere -- a hotkey the kernel handles, rfkill
 * run by hand -- is taken over and saved.  A hardware switch (hard block)
 * is reported and never fought.
 *
 * Without /dev/rfkill (no wireless core yet) the Wi-Fi switch still works:
 * netmgrd stops the supplicant instead (wifi.c), and reports that the
 * kernel switch is missing.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "netmgrd.h"

#define RFKILL_TYPE_ALL 0
#define RFKILL_TYPE_WLAN 1
#define RFKILL_OP_ADD 0
#define RFKILL_OP_DEL 1
#define RFKILL_OP_CHANGE 2
#define RFKILL_OP_CHANGE_ALL 3

struct rfkill_ev {
	uint32_t idx;
	uint8_t type;
	uint8_t op;
	uint8_t soft;
	uint8_t hard;
};

struct sw {
	uint32_t idx;
	uint8_t type, soft, hard, used;
};

#define MAX_SW 32
static struct sw g_sw[MAX_SW];
static struct watch g_rf = { .fd = -1 };
static int g_want_wlan_soft = -1; /* what netmgrd last wrote */

static void recount(void)
{
	int hard = 0;

	for (int k = 0; k < MAX_SW; k++)
		if (g_sw[k].used && g_sw[k].type == RFKILL_TYPE_WLAN &&
		    g_sw[k].hard)
			hard = 1;
	if (hard != g_wifi_hard_blocked) {
		g_wifi_hard_blocked = hard;
		log_info("Wi-Fi hardware switch: %s", hard ? "off" : "on");
		event_radio();
		wifi_radio_changed();
	}
}

/* Are all Wi-Fi switches soft-blocked (-1: there is none)? */
static int wlan_soft(void)
{
	int any = 0, all = 1;

	for (int k = 0; k < MAX_SW; k++)
		if (g_sw[k].used && g_sw[k].type == RFKILL_TYPE_WLAN) {
			any = 1;
			if (!g_sw[k].soft)
				all = 0;
		}
	return any ? all : -1;
}

static void handle(const struct rfkill_ev *e, int initial)
{
	int slot = -1;

	for (int k = 0; k < MAX_SW; k++)
		if (g_sw[k].used && g_sw[k].idx == e->idx)
			slot = k;
	if (e->op == RFKILL_OP_DEL) {
		if (slot >= 0)
			g_sw[slot].used = 0;
		recount();
		return;
	}
	if (e->op != RFKILL_OP_ADD && e->op != RFKILL_OP_CHANGE)
		return;
	if (slot < 0) {
		for (int k = 0; k < MAX_SW && slot < 0; k++)
			if (!g_sw[k].used)
				slot = k;
		if (slot < 0)
			return;
	}
	g_sw[slot].used = 1;
	g_sw[slot].idx = e->idx;
	g_sw[slot].type = e->type;
	g_sw[slot].soft = e->soft ? 1 : 0;
	g_sw[slot].hard = e->hard ? 1 : 0;
	recount();
	if (initial || e->type != RFKILL_TYPE_WLAN || e->op != RFKILL_OP_CHANGE)
		return;
	/* a change netmgrd did not make: take it over */
	{
		int s = wlan_soft();

		if (s < 0 || s == g_want_wlan_soft)
			return;
		g_want_wlan_soft = s;
		if (s && g_radio.wifi_enabled)
			g_radio.wifi_enabled = 0;
		else if (!s && !g_radio.wifi_enabled)
			g_radio.wifi_enabled = 1;
		else
			return;
		log_info("Wi-Fi switched %s outside netmgrd",
			 s ? "off" : "on");
		(void)state_save(NETMGR_WIFI_DIR, NETMGR_STATE_NAME, &g_radio);
		event_radio();
		wifi_radio_changed();
	}
}

static void rf_readable(struct watch *w, uint32_t ev)
{
	(void)ev;
	for (int k = 0; k < 64; k++) {
		uint8_t buf[64];
		struct rfkill_ev e;
		ssize_t n = read(w->fd, buf, sizeof(buf));

		if (n < 0 && errno == EINTR)
			continue;
		if (n < (ssize_t)sizeof(e))
			return;
		memcpy(&e, buf, sizeof(e));
		handle(&e, 0);
	}
}

int rfkill_open(void)
{
	int fd;

	if (g_rf.fd >= 0)
		return 0;
	fd = open("/dev/rfkill", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	/* the ADD events of the switches that exist now */
	for (int k = 0; k < MAX_SW * 2; k++) {
		uint8_t buf[64];
		struct rfkill_ev e;
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n < (ssize_t)sizeof(e))
			break;
		memcpy(&e, buf, sizeof(e));
		handle(&e, 1);
	}
	g_rf.fd = fd;
	g_rf.fn = rf_readable;
	if (ev_add(&g_rf, 0x001) < 0) {
		close(fd);
		g_rf.fd = -1;
		return -EIO;
	}
	g_rfkill_present = 1;
	log_info("radio switches: /dev/rfkill");
	return 0;
}

int rfkill_set(int type, int block)
{
	struct rfkill_ev e;

	if (g_rf.fd < 0)
		return -ENODEV;
	memset(&e, 0, sizeof(e));
	e.type = (uint8_t)type;
	e.op = RFKILL_OP_CHANGE_ALL;
	e.soft = block ? 1 : 0;
	if (write(g_rf.fd, &e, sizeof(e)) != (ssize_t)sizeof(e))
		return -errno;
	return 0;
}

void rfkill_apply(void)
{
	static int last_airplane = -1;
	int wlan_block = !g_radio.wifi_enabled;

	if (g_rf.fd < 0)
		return;
	/* every radio only when airplane mode changes (at start only to
	 * block: other radios someone switched off stay off) */
	if (g_radio.airplane != last_airplane) {
		if (last_airplane >= 0 || g_radio.airplane)
			(void)rfkill_set(RFKILL_TYPE_ALL, g_radio.airplane);
		last_airplane = g_radio.airplane;
	}
	g_want_wlan_soft = wlan_block;
	(void)rfkill_set(RFKILL_TYPE_WLAN, wlan_block);
}
