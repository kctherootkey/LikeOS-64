/*
 * netmgrd: the interface table, wired interfaces, states, the primary
 * connection and DNS.
 *
 * Interfaces come from rtnetlink (a dump at start and after an event
 * overrun, then link and address events).  Ethernet-type interfaces other
 * than loopback are managed; a wireless one (see rtnl.c) gets a supplicant
 * (wifi.c).
 *
 * Wired interfaces and the kernel's own DHCP client: the kernel configures
 * the first wired interface at boot (routes with metric 100) and renews
 * that lease itself.  netmgrd never fights it: an interface that has an
 * IPv4 address netmgrd did not set ("external": the kernel's lease, or
 * one set by hand with ifconfig) is left alone, and the DNS server of the
 * kernel's lease is taken from the kernel's interface information (read
 * when the address first appears).  netmgrd runs its own DHCP client --
 * same metric 100 -- only when an interface has carrier and has had no
 * address for WIRED_GRACE_MS: a cable plugged in after boot (the drivers
 * drop the kernel's lease when the link goes down, and the kernel does not
 * ask again), a second network card, or a lease the kernel lost.  If an
 * address appears from elsewhere while it runs, it stops.
 *
 * The primary connection and DNS are recomputed after every change (see
 * policy.h); /etc/resolv.conf is rewritten only when its text changes, and
 * the kernel's resolver gets the first server of the primary connection.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <linux/if.h>
#include <linux/if_arp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "netmgrd.h"
#include "policy.h"

struct iface *g_ifaces;
static char g_primary[16];
static char g_resolv_last[2048];
static long g_resolv_last_len = -1;
char g_static_resolv[4096];
size_t g_static_resolv_len;

struct iface *iface_by_index(int ifindex)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->ifindex == ifindex)
			return i;
	return NULL;
}

struct iface *iface_by_name(const char *name)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		if (!strcmp(i->name, name))
			return i;
	return NULL;
}

struct iface *iface_first_wifi(void)
{
	struct iface *best = NULL;

	for (struct iface *i = g_ifaces; i; i = i->next)
		if (i->wifi && (!best || i->ifindex < best->ifindex))
			best = i;
	return best;
}

int iface_metric(const struct iface *i)
{
	return i->kind == NM_KIND_WIFI ? METRIC_WIFI : METRIC_WIRED;
}

static int link_up(const struct iface *i)
{
	/* operstate: unknown (0) counts as up for drivers that only report
	 * carrier; dormant (5) means "not authorized yet" */
	return (i->flags & IFF_UP) && i->carrier &&
	       (i->operstate == IF_OPER_UP || i->operstate == IF_OPER_UNKNOWN ||
		i->operstate < 0);
}

int iface_usable(const struct iface *i)
{
	if (!link_up(i) || !i->addr)
		return 0;
	if (i->wifi && !wifi_link_ready(i))
		return 0;
	return 1;
}

static void refresh_addr(struct iface *i)
{
	uint32_t a = 0, m = 0;

	if (netcfg_get_addr(i->name, &a, &m) < 0)
		a = m = 0;
	i->addr = a;
	i->mask = a ? m : 0;
}

/* ---- restart safety ------------------------------------------------------------------
 * What netmgrd configured on an interface is recorded in
 * /var/lib/netmgr/owned-<if> (address, mask, gateway and the boot it was
 * made in: the wall clock minus the monotonic clock, constant during one
 * boot).  A netmgrd that starts again in the same boot (a crash, a
 * restart by init) takes a wired address back over -- asking the server
 * for it again -- instead of mistaking it for the kernel's; a Wi-Fi
 * interface's stale address and routes are removed (its supplicant starts
 * from scratch).  A record from an earlier boot is ignored. */

static int64_t boot_stamp(void)
{
	return wall_s() - (int64_t)(now_ms() / 1000);
}

void iface_owned_save(const struct iface *i)
{
	char name[48], text[160];
	uint32_t gw = i->applied.nrouters ? i->applied.routers[0] : 0;
	int n;

	if (g_test_mode)
		return;
	snprintf(name, sizeof(name), "owned-%s", i->name);
	n = snprintf(text, sizeof(text), "%u %u %u %lld\n", i->applied.addr,
		     i->applied.mask, gw, (long long)boot_stamp());
	(void)file_write_atomic(NETMGR_LIB_DIR, name, text, (size_t)n, 0600);
}

void iface_owned_clear(const struct iface *i)
{
	char path[96];

	if (g_test_mode)
		return;
	snprintf(path, sizeof(path), NETMGR_LIB_DIR "/owned-%s", i->name);
	(void)unlink(path);
}

static int owned_load(const struct iface *i, uint32_t *addr, uint32_t *mask,
		      uint32_t *gw)
{
	char path[96], text[160];
	unsigned a, m, g;
	long long b;

	snprintf(path, sizeof(path), NETMGR_LIB_DIR "/owned-%s", i->name);
	if (read_file(path, text, sizeof(text)) <= 0 ||
	    sscanf(text, "%u %u %u %lld", &a, &m, &g, &b) != 4)
		return -1;
	if (b < boot_stamp() - 10 || b > boot_stamp() + 10)
		return -1; /* an earlier boot */
	*addr = a;
	*mask = m;
	*gw = g;
	return 0;
}

/* At an interface's first sight: an address of netmgrd's from before. */
static void adopt_owned(struct iface *i)
{
	uint32_t a, m, g;

	if (!i->addr || owned_load(i, &a, &m, &g) < 0 || a != i->addr)
		return;
	if (i->kind == NM_KIND_WIFI) {
		uint32_t net = a & m;

		if (g)
			(void)netcfg_route(0, i->name, 0, 0, g, METRIC_WIFI);
		(void)netcfg_route(0, i->name, net, m, 0, METRIC_WIFI);
		(void)netcfg_set_addr(i->name, 0, 0);
		iface_owned_clear(i);
		i->addr = i->mask = 0;
		log_info("%s: removed the address of an earlier run", i->name);
		return;
	}
	/* wired: ours again; the DHCP client confirms it (INIT-REBOOT) */
	memset(&i->applied, 0, sizeof(i->applied));
	i->applied.addr = a;
	i->applied.mask = m;
	if (g) {
		i->applied.routers[0] = g;
		i->applied.nrouters = 1;
	}
	i->applied_on = 1;
	log_info("%s: taking over %s from an earlier run", i->name, ipstr(a));
	{
		char name[64];

		snprintf(name, sizeof(name), "%s-wired.lease", i->name);
		(void)lease_save(NETMGR_LIB_DIR, name, a, wall_s() + 60);
		iface_dhcp_start(i, name);
	}
}

/* ---- DHCP on an interface ------------------------------------------------------- */

void iface_dhcp_start(struct iface *i, const char *lease_name)
{
	struct dhcp_lease rem, *remp = NULL;
	uint32_t addr = 0;
	int r;

	if (i->dhcp_on) {
		if (strcmp(i->lease_name, lease_name)) {
			/* another network: its configuration goes */
			iface_dhcp_stop(i, 0);
		} else {
			dhcp_stop(&i->dhcp, now_ms(), 0);
			i->dhcp_on = 0;
		}
	}
	snprintf(i->lease_name, sizeof(i->lease_name), "%s", lease_name);
	r = dhcpio_open(i);
	if (r < 0) {
		log_warn("%s: cannot open the DHCP socket: %s", i->name,
			 strerror(-r));
		/* tried again in 5 s (iface_tick) */
		i->dhcp_retry_at = now_ms() + 5000;
		return;
	}
	i->dhcp_retry_at = 0;
	dhcp_init(&i->dhcp, i->mac, &g_dhcp_ops, i);
	if (gethostname(i->dhcp.hostname, sizeof(i->dhcp.hostname)) < 0 ||
	    !strcmp(i->dhcp.hostname, "localhost"))
		i->dhcp.hostname[0] = '\0';
	i->dhcp.hostname[sizeof(i->dhcp.hostname) - 1] = '\0';
	memset(&rem, 0, sizeof(rem));
	if (lease_load(NETMGR_LIB_DIR, i->lease_name, wall_s(), &addr) == 0) {
		rem.addr = addr;
		remp = &rem;
	}
	i->dhcp_on = 1;
	i->dhcp_since = now_ms();
	i->slow_reported = 0;
	log_info("%s: DHCP started%s%s", i->name,
		 remp ? ", asking for " : "", remp ? ipstr(addr) : "");
	dhcp_start(&i->dhcp, now_ms(), remp);
}

void iface_dhcp_stop(struct iface *i, int release)
{
	if (!i->dhcp_on)
		return;
	dhcp_stop(&i->dhcp, now_ms(), release);
	netcfg_remove_lease(i);
	dhcpio_close(i);
	i->dhcp_on = 0;
	refresh_addr(i);
}

/* ---- the table ------------------------------------------------------------------------ */

/* Wireless?  *sure says whether nl80211 answered; without it (no
 * wireless core yet) the name decides, and later link events ask again. */
static int is_wireless(const struct link_info *li, int *sure)
{
	int r = nl80211_is_wireless(li->ifindex);

	*sure = r >= 0;
	if (r >= 0)
		return r;
	return !strncmp(li->name, "wlan", 4) || !strncmp(li->name, "wl", 2);
}

static void wired_eval(struct iface *i, uint64_t now);

/* Leave an interface alone, or take it over again (unmanaged.c). */
static void iface_mode_apply(struct iface *i)
{
	int listed = unmanaged_listed(i->name);

	switch (iface_mode_eval(&i->left_alone, listed, i->foreign)) {
	case MODE_LEAVE:
		log_info("%s: left alone (%s)", i->name,
			 listed ? "listed in " NETMGR_UNMANAGED :
				  "not a station: access point, monitor or mesh");
		/* the supplicant goes for good (a station supplicant would
		 * switch the interface back); no restart while left alone */
		if (i->wifi)
			wifi_destroy(i);
		if (i->dhcp_on)
			iface_dhcp_stop(i, 0);
		i->carrier_since = 0;
		i->dhcp_retry_at = 0;
		iface_set_state(i, NM_STATE_UNAVAILABLE);
		event_simple("ifaces", NULL);
		schedule_policy();
		break;
	case MODE_TAKE:
		log_info("%s: managed again", i->name);
		if (i->kind == NM_KIND_WIFI && !i->wifi)
			wifi_create(i);
		event_simple("ifaces", NULL);
		schedule_policy();
		break;
	default:
		break;
	}
}

void iface_unmanaged_reload(void)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		iface_mode_apply(i);
}

/* The name guessed the kind wrongly, nl80211 says now: what netmgrd ran
 * for the old kind goes, the new kind starts. */
static void iface_change_kind(struct iface *i, int kind)
{
	log_info("%s: a %s interface after all", i->name,
		 kind == NM_KIND_WIFI ? "Wi-Fi" : "wired");
	if (i->wifi)
		wifi_destroy(i);
	if (i->dhcp_on)
		iface_dhcp_stop(i, 0);
	i->carrier_since = 0;
	i->dhcp_retry_at = 0;
	i->external = 0;
	i->ext_dns = 0;
	i->foreign = 0;
	i->kind = kind;
	if (kind == NM_KIND_WIFI) {
		i->foreign = nl80211_iftype_foreign(
			nl80211_wifi_iftype(i->ifindex));
		iface_mode_apply(i);
		if (!i->left_alone && !i->wifi) {
			if (!g_rfkill_present && rfkill_open() == 0)
				rfkill_apply();
			wifi_create(i);
		}
	} else {
		iface_mode_apply(i);
	}
	event_simple("ifaces", NULL);
	schedule_policy();
}

void iface_link_update(const struct link_info *li)
{
	struct iface *i = iface_by_index(li->ifindex);
	int created = 0;

	if (!i) {
		int n = 0;

		if (li->flags & IFF_LOOPBACK)
			return;
		if (li->type != ARPHRD_ETHER || !li->name[0])
			return;
		for (struct iface *x = g_ifaces; x; x = x->next)
			n++;
		if (n >= MAX_IFACES)
			return;
		i = calloc(1, sizeof(*i));
		if (!i)
			return;
		i->ifindex = li->ifindex;
		i->pkt.fd = -1;
		i->operstate = -1;
		i->state = -1;
		snprintf(i->name, sizeof(i->name), "%s", li->name);
		i->kind = is_wireless(li, &i->kind_sure) ? NM_KIND_WIFI :
							   NM_KIND_WIRED;
		i->next = g_ifaces;
		g_ifaces = i;
		created = 1;
		log_info("%s: %s interface (index %d)", i->name,
			 i->kind == NM_KIND_WIFI ? "Wi-Fi" : "wired",
			 i->ifindex);
	}
	i->seen = 1;
	if (li->name[0] && strcmp(i->name, li->name)) {
		log_info("%s: renamed to %s", i->name, li->name);
		snprintf(i->name, sizeof(i->name), "%s", li->name);
	}
	if (li->have_mac)
		memcpy(i->mac, li->mac, 6);
	i->flags = li->flags;
	if (li->carrier >= 0)
		i->carrier = li->carrier;
	else
		i->carrier = (li->flags & IFF_LOWER_UP) ? 1 : 0;
	if (li->operstate >= 0)
		i->operstate = li->operstate;
	if (li->mtu)
		i->mtu = li->mtu;
	refresh_addr(i);
	if (!created && !i->kind_sure) {
		int r = nl80211_is_wireless(i->ifindex);

		if (r >= 0) {
			int kind = r ? NM_KIND_WIFI : NM_KIND_WIRED;

			i->kind_sure = 1;
			if (kind != i->kind)
				iface_change_kind(i, kind);
		}
	}
	/* the interface type of a Wi-Fi interface (hostapd may have made it
	 * an access point): every link event */
	if (i->kind == NM_KIND_WIFI)
		i->foreign = nl80211_iftype_foreign(nl80211_wifi_iftype(i->ifindex));
	if (created) {
		iface_mode_apply(i);
		if (!i->left_alone)
			adopt_owned(i);
		if (i->left_alone) {
			/* not netmgrd's (unmanaged.c) */
		} else if (i->kind == NM_KIND_WIFI) {
			/* the radio switches may have come with the driver */
			if (!g_rfkill_present && rfkill_open() == 0)
				rfkill_apply();
			wifi_create(i);
		} else if (!(i->flags & IFF_UP) && !i->brought_up) {
			/* a wired interface nobody brought up: once */
			i->brought_up = 1;
			if (netcfg_up(i->name) < 0)
				log_debug("%s: cannot bring it up", i->name);
		}
		event_simple("ifaces", NULL);
	} else {
		iface_mode_apply(i);
	}
	if (i->kind == NM_KIND_WIRED)
		wired_eval(i, now_ms());
	else if (i->dhcp_on && !link_up(i) && !wifi_link_ready(i))
		iface_dhcp_stop(i, 0);
	schedule_policy();
}

static void iface_free(struct iface *i)
{
	if (i->wifi)
		wifi_destroy(i);
	if (i->dhcp_on) {
		/* the interface is gone: nothing left to unconfigure */
		dhcp_stop(&i->dhcp, now_ms(), 0);
		i->applied_on = 0;
		dhcpio_close(i);
		i->dhcp_on = 0;
	}
	dhcpio_close(i);
	defer_free(i);
}

void iface_link_removed(int ifindex)
{
	for (struct iface **p = &g_ifaces; *p; p = &(*p)->next) {
		struct iface *i = *p;

		if (i->ifindex != ifindex)
			continue;
		log_info("%s: interface removed", i->name);
		*p = i->next;
		iface_free(i);
		event_simple("ifaces", NULL);
		schedule_policy();
		return;
	}
}

void iface_dump_begin(void)
{
	for (struct iface *i = g_ifaces; i; i = i->next)
		i->seen = 0;
}

void iface_dump_end(void)
{
	struct iface **p = &g_ifaces;

	while (*p) {
		struct iface *i = *p;

		if (!i->seen) {
			log_info("%s: interface gone", i->name);
			*p = i->next;
			iface_free(i);
			event_simple("ifaces", NULL);
			continue;
		}
		p = &i->next;
	}
	schedule_policy();
}

void iface_addr_changed(int ifindex)
{
	struct iface *i = iface_by_index(ifindex);

	if (!i)
		return;
	refresh_addr(i);
	if (i->kind == NM_KIND_WIRED)
		wired_eval(i, now_ms());
	schedule_policy();
}

/* An address on the interface that netmgrd did not set. */
static void take_external(struct iface *i)
{
	if (i->external)
		return;
	i->external = 1;
	i->ext_dns = netcfg_kernel_dns(i->name);
	log_info("%s: configured outside netmgrd (%s/%d%s%s); left alone",
		 i->name, ipstr(i->addr), dhcp_mask_len(i->mask),
		 i->ext_dns ? ", DNS " : "", i->ext_dns ? ipstr(i->ext_dns) : "");
}

static void wired_eval(struct iface *i, uint64_t now)
{
	if (i->left_alone)
		return; /* unmanaged.c */
	if (!link_up(i)) {
		i->carrier_since = 0;
		if (i->dhcp_on)
			iface_dhcp_stop(i, 0);
		if (!i->addr) {
			i->external = 0;
			i->ext_dns = 0;
		}
		return;
	}
	if (!i->carrier_since)
		i->carrier_since = now ? now : 1;
	if (i->addr && (!i->applied_on || i->addr != i->applied.addr)) {
		/* somebody else configured it */
		if (i->dhcp_on) {
			if (i->applied_on) {
				/* our routes go; the address is theirs now */
				i->applied_on = 0;
			}
			dhcp_stop(&i->dhcp, now, 0);
			dhcpio_close(i);
			i->dhcp_on = 0;
		}
		take_external(i);
		return;
	}
	if (!i->addr) {
		i->external = 0;
		i->ext_dns = 0;
		if (!i->dhcp_on && now >= i->carrier_since + WIRED_GRACE_MS &&
		    now >= i->dhcp_retry_at) {
			char name[64];

			snprintf(name, sizeof(name), "%s-wired.lease", i->name);
			iface_dhcp_start(i, name);
		}
	}
}

/* ---- states, primary, DNS --------------------------------------------------------------- */

static int compute_state(const struct iface *i)
{
	if (i->left_alone)
		return NM_STATE_UNAVAILABLE;
	if (i->wifi) {
		const struct wifi *w = i->wifi;

		if (!wifi_radio_on() || !w->ready)
			return NM_STATE_UNAVAILABLE;
		if (wifi_link_ready(i))
			return i->addr ? NM_STATE_CONNECTED :
					 NM_STATE_CONFIGURING;
		if (w->attempt)
			return NM_STATE_CONNECTING;
		if (!w->user_off &&
		    (!strcmp(w->st.state, "AUTHENTICATING") ||
		     !strcmp(w->st.state, "ASSOCIATING") ||
		     !strcmp(w->st.state, "ASSOCIATED") ||
		     !strcmp(w->st.state, "4WAY_HANDSHAKE") ||
		     !strcmp(w->st.state, "GROUP_HANDSHAKE")))
			return NM_STATE_CONNECTING;
		return NM_STATE_DISCONNECTED;
	}
	if (!(i->flags & IFF_UP))
		return NM_STATE_UNAVAILABLE;
	if (!link_up(i))
		return NM_STATE_DISCONNECTED;
	return i->addr ? NM_STATE_CONNECTED : NM_STATE_CONFIGURING;
}

void iface_set_state(struct iface *i, int state)
{
	if (i->state == state)
		return;
	log_debug("%s: %s -> %s", i->name, nmp_state_name(i->state),
		  nmp_state_name(state));
	i->state = state;
	event_state(i);
}

static void conn_dns(const struct iface *i, struct pol_conn *c)
{
	c->ndns = 0;
	c->search = "";
	if (i->applied_on) {
		for (int k = 0; k < i->applied.ndns && k < POL_DNS_MAX; k++)
			c->dns[c->ndns++] = i->applied.dns[k];
		c->search = i->applied.search[0] ? i->applied.search :
						    i->applied.domain;
	} else if (i->external && i->ext_dns) {
		c->dns[c->ndns++] = i->ext_dns;
	}
}

static void write_resolv(const struct pol_conn *src)
{
	char text[2048];
	long n = policy_resolv_conf(src, g_static_resolv, g_static_resolv_len,
				    text, sizeof(text));
	int r;

	if (n < 0)
		return;
	if (n == g_resolv_last_len && !memcmp(text, g_resolv_last, (size_t)n))
		return;
	if (g_test_mode)
		r = 0;
	else
		r = file_write_atomic("/etc", "resolv.conf", text, (size_t)n,
				      0644);
	if (r < 0) {
		log_warn("cannot write " NETMGR_RESOLV ": %s", strerror(-r));
		return;
	}
	memcpy(g_resolv_last, text, (size_t)n);
	g_resolv_last_len = n;
	log_info("DNS from %s", src ? src->name : "the static configuration");
}

void iface_recompute(void)
{
	struct pol_conn c[MAX_IFACES];
	struct iface *map[MAX_IFACES];
	int n = 0, prim, src;
	const char *pname;

	memset(c, 0, sizeof(c));
	for (struct iface *i = g_ifaces; i && n < MAX_IFACES; i = i->next) {
		/* a Wi-Fi interface that lost its link: no stale lease */
		if (i->wifi && i->dhcp_on && !wifi_link_ready(i))
			iface_dhcp_stop(i, 0);
		iface_set_state(i, compute_state(i));
		memset(&c[n], 0, sizeof(c[n]));
		c[n].name = i->name;
		c[n].ifindex = i->ifindex;
		c[n].usable = !i->left_alone && iface_usable(i);
		c[n].metric = iface_metric(i);
		conn_dns(i, &c[n]);
		map[n++] = i;
	}
	prim = policy_primary(c, n);
	for (int k = 0; k < n; k++) {
		if (map[k]->primary != (k == prim)) {
			map[k]->primary = k == prim;
			event_state(map[k]);
		}
	}
	pname = prim >= 0 ? map[prim]->name : "";
	if (strcmp(pname, g_primary)) {
		log_info("primary connection: %s", *pname ? pname : "none");
		snprintf(g_primary, sizeof(g_primary), "%s", pname);
		event_primary(g_primary);
	}
	src = policy_dns_source(c, n, prim);
	write_resolv(src >= 0 ? &c[src] : NULL);
	if (!g_test_mode) {
		if (src >= 0) {
			netcfg_kernel_resolver(c[src].dns[0]);
		} else {
			uint32_t st[4];
			int ns = policy_static_dns(g_static_resolv,
						   g_static_resolv_len, st, 4);

			if (ns > 0)
				netcfg_kernel_resolver(st[0]);
		}
	}
}

const char *iface_primary_name(void)
{
	return g_primary;
}

/* ---- time ------------------------------------------------------------------------------- */

void iface_tick(uint64_t now)
{
	for (struct iface *i = g_ifaces; i; i = i->next) {
		if (i->dhcp_on) {
			uint64_t d = dhcp_deadline(&i->dhcp);

			if (d && now >= d)
				dhcp_timer(&i->dhcp, now);
			if (!i->applied_on && !i->slow_reported &&
			    now >= i->dhcp_since + DHCP_SLOW_MS) {
				i->slow_reported = 1;
				log_info("%s: no DHCP answer yet", i->name);
				if (i->wifi)
					event_failed(i, i->wifi->st.ssid,
						     i->wifi->st.ssid_len > 0 ?
							     i->wifi->st.ssid_len :
							     0,
						     NM_FAIL_NO_ADDRESS);
			}
		}
		if (i->kind == NM_KIND_WIRED)
			wired_eval(i, now);
		else if (!i->dhcp_on && i->dhcp_retry_at &&
			 now >= i->dhcp_retry_at && wifi_link_ready(i) &&
			 i->lease_name[0])
			iface_dhcp_start(i, i->lease_name);
		if (i->wifi)
			wifi_tick(i, now);
	}
}

uint64_t iface_deadline(void)
{
	uint64_t d = UINT64_MAX;

	for (struct iface *i = g_ifaces; i; i = i->next) {
		if (i->dhcp_on) {
			uint64_t x = dhcp_deadline(&i->dhcp);

			if (x && x < d)
				d = x;
			if (!i->applied_on && !i->slow_reported &&
			    i->dhcp_since + DHCP_SLOW_MS < d)
				d = i->dhcp_since + DHCP_SLOW_MS;
		}
		if (i->kind == NM_KIND_WIRED && link_up(i) && !i->addr &&
		    !i->dhcp_on && i->carrier_since) {
			uint64_t x = i->carrier_since + WIRED_GRACE_MS;

			if (i->dhcp_retry_at > x)
				x = i->dhcp_retry_at;
			if (x < d)
				d = x;
		}
		if (i->wifi && !i->dhcp_on && i->dhcp_retry_at &&
		    wifi_link_ready(i) && i->dhcp_retry_at < d)
			d = i->dhcp_retry_at;
		if (i->wifi) {
			uint64_t x = wifi_deadline(i);

			if (x < d)
				d = x;
		}
	}
	return d;
}

void iface_shutdown(void)
{
	for (struct iface *i = g_ifaces; i; i = i->next) {
		if (!i->dhcp_on)
			continue;
		if (i->wifi) {
			/* the supplicant stops: the link goes */
			iface_dhcp_stop(i, 0);
			continue;
		}
		/* a wired address stays: the network keeps working while
		 * netmgrd restarts, and the next start takes it over */
		dhcp_stop(&i->dhcp, now_ms(), 0);
		dhcpio_close(i);
		i->dhcp_on = 0;
	}
	wifi_shutdown();
}
