/*
 * netmgrd: the DHCP client's sockets.
 *
 * Receiving: one AF_PACKET SOCK_DGRAM socket per interface, protocol
 * ETH_P_IP, bound to the interface, with a classic BPF filter that keeps
 * only unfragmented UDP datagrams to port 68 -- the kernel's UDP layer is
 * bypassed (it may not deliver to an interface without an address, and it
 * keeps port 68 of wired interfaces for its own boot-time client).
 *
 * Sending: broadcasts (DISCOVER, REQUEST while selecting, rebooting or
 * rebinding) as whole IPv4/UDP datagrams through the same packet socket
 * to the Ethernet broadcast address.  The unicast REQUEST of RENEWING goes
 * through an ordinary UDP socket (bound to the leased address, port 68,
 * and the interface) so that the kernel resolves the server's link
 * address; if that fails, the request is broadcast instead (the server
 * still answers it).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <arpa/inet.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "netmgrd.h"

/* IPv4, UDP, not a fragment, destination port 68. */
static struct sock_filter g_filter[] = {
	BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 9), /* protocol */
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17, 0, 6),
	BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 6), /* flags + fragment offset */
	BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x3fff, 4, 0),
	BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0), /* X = header length */
	BPF_STMT(BPF_LD | BPF_H | BPF_IND, 2), /* UDP destination port */
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 68, 0, 1),
	BPF_STMT(BPF_RET | BPF_K, 0xffff),
	BPF_STMT(BPF_RET | BPF_K, 0),
};

static void pkt_readable(struct watch *w, uint32_t ev)
{
	struct iface *i = w->ctx;
	uint8_t buf[2048];

	(void)ev;
	for (int k = 0; k < 32 && i->dhcp_on && w->fd >= 0; k++) {
		struct sockaddr_ll from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(w->fd, buf, sizeof(buf), MSG_DONTWAIT,
				     (struct sockaddr *)&from, &fl);
		const uint8_t *p;
		size_t plen = 0;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENETDOWN || errno == ENXIO) {
				/* the interface went down: reopen later */
				log_debug("%s: packet socket: %s", i->name,
					  strerror(errno));
			}
			return;
		}
		if (fl >= sizeof(from) && from.sll_pkttype == PACKET_OUTGOING)
			continue;
		p = dhcp_udp_payload(buf, (size_t)n, &plen);
		if (!p)
			continue;
		dhcp_input(&i->dhcp, now_ms(), p, plen);
	}
}

int dhcpio_open(struct iface *i)
{
	struct sock_fprog prog = { .len = sizeof(g_filter) /
					  sizeof(g_filter[0]),
				   .filter = g_filter };
	struct sockaddr_ll sll;
	int fd;

	if (i->pkt.fd >= 0)
		return 0;
	fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
		    htons(ETH_P_IP));
	if (fd < 0)
		return -errno;
	if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog,
		       sizeof(prog)) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	sll.sll_ifindex = i->ifindex;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	i->pkt.fd = fd;
	i->pkt.fn = pkt_readable;
	i->pkt.ctx = i;
	if (ev_add(&i->pkt, 0x001 /* EPOLLIN */) < 0) {
		close(fd);
		i->pkt.fd = -1;
		return -EIO;
	}
	return 0;
}

void dhcpio_close(struct iface *i)
{
	if (i->pkt.fd >= 0) {
		ev_del(&i->pkt);
		close(i->pkt.fd);
		i->pkt.fd = -1;
	}
}

static int send_broadcast(struct iface *i, const uint8_t *pkt, size_t len,
			  uint32_t dst, uint32_t src)
{
	uint8_t buf[DHCP_PKT_MAX + 28];
	struct sockaddr_ll sll;
	size_t n;

	if (i->pkt.fd < 0 && dhcpio_open(i) < 0)
		return -ENETDOWN;
	n = dhcp_udp_build(buf, sizeof(buf), src, dst, pkt, len, i->ip_id++);
	if (!n)
		return -EMSGSIZE;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	sll.sll_ifindex = i->ifindex;
	sll.sll_halen = 6;
	memset(sll.sll_addr, 0xff, 6);
	if (sendto(i->pkt.fd, buf, n, MSG_DONTWAIT, (struct sockaddr *)&sll,
		   sizeof(sll)) < 0)
		return -errno;
	return 0;
}

static int send_unicast(struct iface *i, const uint8_t *pkt, size_t len,
			uint32_t dst, uint32_t src)
{
	struct sockaddr_in sa;
	int fd, one = 1, r = 0;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, i->name,
			 (socklen_t)strlen(i->name) + 1);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(68);
	sa.sin_addr.s_addr = htonl(src);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		r = -errno;
		goto out;
	}
	sa.sin_port = htons(67);
	sa.sin_addr.s_addr = htonl(dst);
	if (sendto(fd, pkt, len, MSG_DONTWAIT, (struct sockaddr *)&sa,
		   sizeof(sa)) < 0)
		r = -errno;
out:
	/* replies come in through the packet socket: nothing is read here */
	close(fd);
	return r;
}

static int ops_send(void *ctx, const uint8_t *pkt, size_t len, uint32_t dst,
		    uint32_t src)
{
	struct iface *i = ctx;

	if (dst != 0xffffffffu && src) {
		int r = send_unicast(i, pkt, len, dst, src);

		if (r == 0)
			return 0;
		log_debug("%s: unicast DHCP to %s failed (%s); broadcasting",
			  i->name, ipstr(dst), strerror(-r));
	}
	return send_broadcast(i, pkt, len, dst, src);
}

static void ops_bound(void *ctx, const struct dhcp_lease *l, int renewed);
static void ops_unbound(void *ctx, int why);

static uint32_t ops_rand(void *ctx)
{
	(void)ctx;
	return rand32();
}

const struct dhcp_ops g_dhcp_ops = {
	.send = ops_send,
	.bound = ops_bound,
	.unbound = ops_unbound,
	.rand32 = ops_rand,
};

static void ops_bound(void *ctx, const struct dhcp_lease *l, int renewed)
{
	struct iface *i = ctx;

	if (!renewed || !i->applied_on)
		netcfg_apply_lease(i, l);
	else
		i->applied = *l; /* the same configuration, new times */
	if (renewed && i->applied_on)
		iface_owned_save(i);
	if (i->lease_name[0]) {
		int64_t exp = l->lease_s == 0xffffffffu ?
				      wall_s() + 365LL * 86400 :
				      wall_s() + (int64_t)l->lease_s;

		if (lease_save(NETMGR_LIB_DIR, i->lease_name, l->addr, exp) <
		    0)
			log_debug("%s: cannot remember the lease", i->name);
	}
	i->slow_reported = 0;
	if (!renewed && i->wifi)
		event_connected(i);
	schedule_policy();
}

static void ops_unbound(void *ctx, int why)
{
	struct iface *i = ctx;

	log_info("%s: lease of %s %s", i->name, ipstr(i->applied.addr),
		 why == DHCP_END_EXPIRED ? "expired" : "refused by the server");
	netcfg_remove_lease(i);
	schedule_policy();
}
