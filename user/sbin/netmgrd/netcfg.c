/*
 * netmgrd: the kernel's interface configuration -- addresses, routes, MTU,
 * the resolver -- through the socket ioctls (SIOCSIFADDR/SIOCSIFNETMASK,
 * SIOCADDRT/SIOCDELRT with rt_metric = metric + 1 and rt_dev) and the
 * LikeOS resolver call.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <net/if.h>
#include <net/route.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "netmgrd.h"

static int g_ioc = -1;

int netcfg_init(void)
{
	g_ioc = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	return g_ioc < 0 ? -errno : 0;
}

static void fill_name(struct ifreq *r, const char *ifname)
{
	memset(r, 0, sizeof(*r));
	strncpy(r->ifr_name, ifname, IFNAMSIZ - 1);
}

static void put_sin(void *sa, uint32_t host)
{
	struct sockaddr_in *s = sa;

	memset(s, 0, sizeof(*s));
	s->sin_family = AF_INET;
	s->sin_addr.s_addr = htonl(host);
}

static uint32_t get_sin(const void *sa)
{
	const struct sockaddr_in *s = sa;

	return ntohl(s->sin_addr.s_addr);
}

int netcfg_get_addr(const char *ifname, uint32_t *addr, uint32_t *mask)
{
	struct ifreq r;

	*addr = *mask = 0;
	fill_name(&r, ifname);
	if (ioctl(g_ioc, SIOCGIFADDR, &r) < 0)
		return -errno;
	*addr = get_sin(&r.ifr_addr);
	fill_name(&r, ifname);
	if (ioctl(g_ioc, SIOCGIFNETMASK, &r) < 0)
		return -errno;
	*mask = get_sin(&r.ifr_netmask);
	return 0;
}

int netcfg_set_addr(const char *ifname, uint32_t addr, uint32_t mask)
{
	struct ifreq r;

	fill_name(&r, ifname);
	put_sin(&r.ifr_addr, addr);
	if (ioctl(g_ioc, SIOCSIFADDR, &r) < 0)
		return -errno;
	fill_name(&r, ifname);
	put_sin(&r.ifr_netmask, mask);
	if (ioctl(g_ioc, SIOCSIFNETMASK, &r) < 0)
		return -errno;
	return 0;
}

int netcfg_get_mtu(const char *ifname)
{
	struct ifreq r;

	fill_name(&r, ifname);
	if (ioctl(g_ioc, SIOCGIFMTU, &r) < 0)
		return -errno;
	return r.ifr_mtu;
}

int netcfg_set_mtu(const char *ifname, int mtu)
{
	struct ifreq r;

	fill_name(&r, ifname);
	r.ifr_mtu = mtu;
	return ioctl(g_ioc, SIOCSIFMTU, &r) < 0 ? -errno : 0;
}

int netcfg_up(const char *ifname)
{
	struct ifreq r;

	fill_name(&r, ifname);
	if (ioctl(g_ioc, SIOCGIFFLAGS, &r) < 0)
		return -errno;
	if (r.ifr_flags & IFF_UP)
		return 0;
	r.ifr_flags = (short)(r.ifr_flags | IFF_UP);
	return ioctl(g_ioc, SIOCSIFFLAGS, &r) < 0 ? -errno : 0;
}

int netcfg_route(int add, const char *ifname, uint32_t dst, uint32_t mask,
		 uint32_t gw, int metric)
{
	struct rtentry rt;
	char dev[IFNAMSIZ];

	memset(&rt, 0, sizeof(rt));
	memset(dev, 0, sizeof(dev));
	strncpy(dev, ifname, IFNAMSIZ - 1);
	put_sin(&rt.rt_dst, dst & mask);
	put_sin(&rt.rt_genmask, mask);
	put_sin(&rt.rt_gateway, gw);
	rt.rt_flags = RTF_UP;
	if (gw)
		rt.rt_flags |= RTF_GATEWAY;
	if (mask == 0xffffffffu)
		rt.rt_flags |= RTF_HOST;
	rt.rt_metric = metric + 1; /* the metric plus one, as route(8) */
	rt.rt_dev = dev;
	if (ioctl(g_ioc, add ? SIOCADDRT : SIOCDELRT, &rt) < 0) {
		int e = errno;

		if (add || (e != ESRCH && e != ENOENT))
			log_debug("%s route %s/%d via %s on %s: %s",
				  add ? "add" : "delete", ipstr(dst & mask),
				  dhcp_mask_len(mask), ipstr(gw), ifname,
				  strerror(e));
		return -e;
	}
	return 0;
}

/* The routes a lease implies: the connected subnet, then the classless
 * routes (RFC 3442: they replace option 3) or the default route; a
 * gateway outside the subnet gets a host route of its own first. */
static void lease_routes(struct iface *i, const struct dhcp_lease *l, int add)
{
	int m = iface_metric(i);
	uint32_t net = l->addr & l->mask;

	if (add)
		netcfg_route(1, i->name, net, l->mask, 0, m);
	if (l->nroutes > 0) {
		for (int k = 0; k < l->nroutes; k++) {
			const struct dhcp_route *r = &l->routes[k];

			if (r->gw && (r->gw & l->mask) != net)
				netcfg_route(add, i->name, r->gw, 0xffffffffu,
					     0, m);
			netcfg_route(add, i->name, r->dst, r->mask, r->gw, m);
		}
	} else if (l->nrouters > 0) {
		uint32_t gw = l->routers[0];

		if ((gw & l->mask) != net)
			netcfg_route(add, i->name, gw, 0xffffffffu, 0, m);
		netcfg_route(add, i->name, 0, 0, gw, m);
	}
	if (!add)
		netcfg_route(0, i->name, net, l->mask, 0, m);
}

void netcfg_apply_lease(struct iface *i, const struct dhcp_lease *l)
{
	int e;

	if (i->applied_on)
		netcfg_remove_lease(i);
	e = netcfg_set_addr(i->name, l->addr, l->mask);
	if (e < 0) {
		log_warn("%s: cannot set %s/%d: %s", i->name, ipstr(l->addr),
			 dhcp_mask_len(l->mask), strerror(-e));
		return;
	}
	i->addr = l->addr;
	i->mask = l->mask;
	i->applied = *l;
	i->applied_on = 1;
	i->external = 0;
	if (l->mtu >= 576 && l->mtu <= 9000) {
		int cur = netcfg_get_mtu(i->name);

		if (cur > 0 && cur != l->mtu) {
			i->orig_mtu = cur;
			if (netcfg_set_mtu(i->name, l->mtu) < 0)
				i->orig_mtu = 0;
		}
	}
	lease_routes(i, l, 1);
	iface_owned_save(i);
	log_info("%s: %s/%d%s%s (lease %us)", i->name, ipstr(l->addr),
		 dhcp_mask_len(l->mask), l->nrouters ? " gateway " : "",
		 l->nrouters ? ipstr(l->routers[0]) : "", l->lease_s);
}

void netcfg_remove_lease(struct iface *i)
{
	uint32_t a = 0, m = 0;

	if (!i->applied_on)
		return;
	lease_routes(i, &i->applied, 0);
	/* the address only when it still is ours (the kernel may have
	 * dropped it already, or somebody set another) */
	if (netcfg_get_addr(i->name, &a, &m) == 0 && a == i->applied.addr)
		(void)netcfg_set_addr(i->name, 0, 0);
	if (i->orig_mtu > 0) {
		(void)netcfg_set_mtu(i->name, i->orig_mtu);
		i->orig_mtu = 0;
	}
	i->applied_on = 0;
	i->addr = i->mask = 0;
	memset(&i->applied, 0, sizeof(i->applied));
	iface_owned_clear(i);
}

void netcfg_kernel_info(const char *ifname, uint32_t *dns, uint32_t *gw)
{
	static net_iface_info_t info[MAX_IFACES + 1];
	int n = net_getinfo(NET_GET_IFACE_INFO, info, MAX_IFACES + 1);

	*dns = *gw = 0;
	for (int k = 0; k < n && k <= MAX_IFACES; k++)
		if (!strncmp(info[k].name, ifname, sizeof(info[k].name))) {
			*dns = info[k].dns_server; /* host order */
			*gw = info[k].gateway;
			return;
		}
}

uint32_t netcfg_kernel_dns(const char *ifname)
{
	uint32_t d, g;

	netcfg_kernel_info(ifname, &d, &g);
	return d;
}

void netcfg_kernel_resolver(uint32_t host)
{
	/* every time: other programs (res_init as root) and the kernel's own
	 * DHCP change it too.  The call takes network byte order. */
	if (set_dns_server(NULL, htonl(host)) < 0)
		log_debug("set_dns_server %s: %s", ipstr(host),
			  strerror(errno));
}
