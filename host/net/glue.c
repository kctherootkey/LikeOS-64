/* One stack instance as the host sees it (ns_ops, host/net/api-host.h).
 *
 * Kernel side of the network harness (host/test-net.sh): compiled into
 * every instance next to the real kernel/net sources and kstubs.c.  The
 * instance gets one simulated NIC whose transmit goes to the simulator's
 * wire (hs_wire_tx) and whose receive is the kernel's own net_rx_packet.
 * Every entry point runs the softirqs it raised before it returns, so the
 * host always sees the instance quiescent between two calls.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/net.h>
#include <kernel/net/softirq.h>
#include <kernel/net/skb.h>
#include <kernel/net/netdevice.h>
#include <kernel/ke/syscall.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/page_use.h>
#include "kstubs.h"

static net_device_t sim_dev;
static net_socket_t *sock_base; /* &sockets[0] of socket.c */
static int g_nonlinear; /* the non-linear receive mode (below) */
static uint64_t g_nl_rng;

/* Which socket a poll queue belongs to (-1: none of ours). */
int glue_sock_index(struct wait_queue_head *h)
{
	uintptr_t base = (uintptr_t)sock_base;
	uintptr_t s = (uintptr_t)h - __builtin_offsetof(net_socket_t, poll_wq);

	if (!sock_base || s < base ||
	    s >= base + NET_MAX_SOCKETS * sizeof(net_socket_t) ||
	    (s - base) % sizeof(net_socket_t))
		return -1;
	return (int)((s - base) / sizeof(net_socket_t));
}

static uint64_t sim_tx_frames, sim_rx_frames;

static int sim_send(net_device_t *dev, const uint8_t *data, uint16_t len)
{
	dev->tx_packets++;
	dev->tx_bytes += len;
	sim_tx_frames++;
	hs_wire_tx(g_inst, data, len);
	return 0;
}

static int sim_link_status(net_device_t *dev)
{
	(void)dev;
	return 1;
}

static void g_pump(void)
{
	softirq_drain();
}

static int g_init(int inst, const struct ns_cfg *cfg)
{
	static char name[8];

	g_inst = inst;
	test_task_init();
	test_quiet = 1;
	net_init();
	test_quiet = 0;

	name[0] = 'e';
	name[1] = 't';
	name[2] = 'h';
	name[3] = '0';
	name[4] = 0;
	mm_memset(&sim_dev, 0, sizeof(sim_dev));
	sim_dev.name = name;
	for (int i = 0; i < ETH_ALEN; i++)
		sim_dev.mac_addr[i] = cfg->mac[i];
	sim_dev.mtu = (uint16_t)(cfg->mtu ? cfg->mtu : NET_MTU_DEFAULT);
	sim_dev.ip_addr = cfg->ip;
	sim_dev.netmask = cfg->netmask;
	sim_dev.gateway = cfg->gateway;
	sim_dev.send = sim_send;
	sim_dev.link_status = sim_link_status;
	/* every NIC driver polls through NAPI, which offers GRO */
	sim_dev.features = NETIF_F_GRO;
	if (cfg->gro_off)
		net_gro_enabled = 0;
	g_nonlinear = cfg->nonlinear;
	g_nl_rng = cfg->nl_seed ? cfg->nl_seed : 1;
	spinlock_init(&sim_dev.lock, "simnic");
	if (net_register(&sim_dev) < 0)
		return -1;
	/* what a DHCP lease sets up (dhcp.c): the on-link subnet and the
	 * default route through the gateway */
	route_add(cfg->ip & cfg->netmask, cfg->netmask, 0, &sim_dev, 0, RTF_UP);
	if (cfg->gateway)
		route_add(0, 0, cfg->gateway, &sim_dev, 0,
			  RTF_UP | RTF_GATEWAY);
	g_pump();
	return 0;
}

/* ---- the non-linear receive mode (ns_cfg.nonlinear) ----
 * A frame is cut at random places into a linear head (possibly empty),
 * up to four page fragments (two may share a page) and, every third
 * frame or so, a frag_list of one or two skbs (themselves with a head and
 * a fragment); the stack gets it as a driver's skb_add_rx_frag frames
 * would come.  The pages are page-use registered blocks whose release
 * frees them (g_nl_pages counts the live ones).  The memory is charged
 * as a driver that receives a frame into a page charges it: the head's
 * slot and one 4 KB page per 4 KB of the rest (on the frame's first
 * fragment).  The split of the rest into several pages and frag_list
 * members is the mode's own (it exercises the code paths), so it costs
 * nothing more: a real frame arrives in one receive buffer. */
uint64_t g_nl_pages; /* live fragment pages */
uint64_t g_nl_frames; /* frames handed over non-linear */

struct nl_page {
	struct page_use u;
	void *mem; /* the allocation the aligned page is in */
};

static uint32_t nl_rand(uint32_t n)
{
	g_nl_rng ^= g_nl_rng << 13;
	g_nl_rng ^= g_nl_rng >> 7;
	g_nl_rng ^= g_nl_rng << 17;
	return n ? (uint32_t)(g_nl_rng % n) : 0;
}

static void nl_page_release(struct page *page, struct page_use *u)
{
	struct nl_page *p = (struct nl_page *)u;

	(void)page;
	kfree(p->mem);
	kfree(p);
	g_nl_pages--;
}

/* A registered 4 KB page holding `n' bytes of `src' at a random offset;
 * NULL without memory.  *off gets the offset. */
static struct page *nl_page(const uint8_t *src, uint32_t n, uint32_t *off)
{
	struct nl_page *p = kalloc(sizeof(*p));
	uint8_t *mem, *pg;

	if (!p)
		return NULL;
	mem = kalloc(2 * 4096);
	if (!mem) {
		kfree(p);
		return NULL;
	}
	pg = (uint8_t *)(((uintptr_t)mem + 4095) & ~(uintptr_t)4095);
	*off = n < 4096 ? nl_rand(4096 - n + 1) : 0;
	mm_memcpy(pg + *off, src, n);
	p->mem = mem;
	if (page_use_add(&p->u, (struct page *)pg, 0, 0, nl_page_release,
			 NULL)) {
		kfree(mem);
		kfree(p);
		return NULL;
	}
	g_nl_pages++;
	return (struct page *)pg;
}

/* `skb' gets `n' bytes of `src' as up to `maxfrags' page fragments.  0,
 * or -1 without memory.  The first piece is charged *charge (which is
 * then used up). */
static int nl_add_frags(sk_buff_t *skb, const uint8_t *src, uint32_t n,
			int maxfrags, uint32_t *charge)
{
	int nf = maxfrags > 1 ? 1 + (int)nl_rand((uint32_t)maxfrags) : 1;
	int i = skb_shinfo(skb)->nr_frags;

	while (n) {
		uint32_t k = nf > 1 ? 1 + nl_rand(n) : n, off;
		struct page *pg;

		if (k > 4096)
			k = 4096;
		if (i == MAX_SKB_FRAGS - 1)
			k = n <= 4096 ? n : 4096;
		if (i >= MAX_SKB_FRAGS)
			return -1;
		/* sometimes the next piece shares the previous one's page */
		if (i > 0 && nl_rand(4) == 0) {
			skb_frag_t *prev = &skb_shinfo(skb)->frags[i - 1];
			uint32_t end = skb_frag_off(prev) + skb_frag_size(prev);

			if (end + k <= 4096) {
				pg = skb_frag_page(prev);
				page_use_get(pg);
				mm_memcpy((uint8_t *)pg + end, src, k);
				skb_add_rx_frag(skb, i++, pg, (int)end, (int)k,
						*charge);
				*charge = 0;
				src += k;
				n -= k;
				nf--;
				continue;
			}
		}
		pg = nl_page(src, k, &off);
		if (!pg)
			return -1;
		skb_add_rx_frag(skb, i++, pg, (int)off, (int)k, *charge);
		*charge = 0;
		src += k;
		n -= k;
		nf--;
	}
	return 0;
}

/* The frame as a non-linear skb; NULL without memory. */
static sk_buff_t *nl_build(const uint8_t *frame, uint32_t len)
{
	uint32_t head = nl_rand(len + 1), rest, list = 0, charge, none = 0;
	sk_buff_t *skb;

	if (head > 128 && nl_rand(2))
		head = nl_rand(129); // mostly short heads: headers split too
	rest = len - head;
	charge = (rest + 4095) & ~4095u; // the receive buffer's pages
	if (rest > 1 && nl_rand(3) == 0)
		list = 1 + nl_rand(rest); // the tail goes to a frag_list
	/* (skb_alloc_headroom, not the skb_alloc the harness poisons past
	 * the request: header pulls grow the linear part into its room, as
	 * in a driver's receive buffer) */
	skb = skb_alloc_headroom(SKB_HEADROOM, head ? head : 1);
	if (!skb)
		return NULL;
	if (head)
		mm_memcpy(skb_append(skb, head), frame, head);
	if (rest - list &&
	    nl_add_frags(skb, frame + head, rest - list, 4, &charge)) {
		skb_put(skb);
		return NULL;
	}
	if (list) {
		const uint8_t *p = frame + len - list;
		sk_buff_t **tail = &skb_shinfo(skb)->frag_list;
		int members = list > 1 && nl_rand(2) ? 2 : 1;

		for (int m = 0; m < members; m++) {
			uint32_t mlen = m == members - 1 ? list :
							   1 + nl_rand(list - 1);
			uint32_t mh = nl_rand(mlen + 1);
			sk_buff_t *ms = skb_alloc_headroom(SKB_HEADROOM,
							   mh ? mh : 1);

			if (!ms) {
				skb_put(skb);
				return NULL;
			}
			if (mh)
				mm_memcpy(skb_append(ms, mh), p, mh);
			if (mlen - mh &&
			    nl_add_frags(ms, p + mh, mlen - mh, 2, &none)) {
				skb_put(ms);
				skb_put(skb);
				return NULL;
			}
			*tail = ms;
			tail = &ms->next;
			skb->len += mlen;
			skb->data_len += mlen;
			p += mlen;
			list -= mlen;
		}
	}
	skb->truesize += charge; // (no fragment took it)
	g_nl_frames++;
	return skb;
}

void glue_nl_set(int on);
void glue_nl_set(int on)
{
	g_nonlinear = on;
}

static void g_rx_frame(const void *frame, unsigned len)
{
	sk_buff_t *skb;

	sim_rx_frames++;
	if (!g_nonlinear) {
		net_rx_packet(&sim_dev, frame, (uint16_t)len);
		return;
	}
	/* what net_rx_packet does, with the frame in pieces */
	sim_dev.rx_packets++;
	sim_dev.rx_bytes += len;
	if (!len)
		return;
	skb = nl_build(frame, len);
	if (!skb) {
		sim_dev.rx_errors++;
		return;
	}
	skb->dev = &sim_dev;
	if (netif_rx(skb) != NET_RX_SUCCESS)
		sim_dev.rx_dropped++;
}

static void g_rx(const void *frame, unsigned len)
{
	g_rx_frame(frame, len);
	g_pump();
}

static void g_rx_nopump(const void *frame, unsigned len)
{
	g_rx_frame(frame, len);
}

static void g_tick(void)
{
	net_timer_tick();
	g_pump();
}

static int g_socket(int type)
{
	int r = sock_create(AF_INET, type, type == SOCK_RAW ? IPPROTO_ICMP : 0);
	if (r >= 0 && !sock_base)
		sock_base = sock_get(r) - r;
	g_pump();
	return r;
}

static int g_set_nonblock(int s, int on)
{
	int fl = sock_fcntl_net(s, F_GETFL, 0);

	if (fl < 0)
		return fl;
	fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
	return sock_fcntl_net(s, F_SETFL, (unsigned long)fl);
}

static void mk_addr(struct sockaddr_in *a, unsigned ip, unsigned port)
{
	mm_memset(a, 0, sizeof(*a));
	a->sin_family = AF_INET;
	a->sin_port = net_htons((uint16_t)port);
	a->sin_addr.s_addr = net_htonl(ip);
}

static int g_bind(int s, unsigned ip, unsigned port)
{
	struct sockaddr_in a;

	mk_addr(&a, ip, port);
	int r = sock_bind(s, &a);
	g_pump();
	return r;
}

static int g_listen(int s, int backlog)
{
	int r = sock_listen(s, backlog);
	g_pump();
	return r;
}

static int g_accept(int s, unsigned *ip, unsigned *port)
{
	struct sockaddr_in a;
	socklen_t len = sizeof(a);

	mm_memset(&a, 0, sizeof(a));
	int r = sock_accept(s, &a, &len);
	g_pump();
	if (r >= 0) {
		if (ip)
			*ip = net_ntohl(a.sin_addr.s_addr);
		if (port)
			*port = net_ntohs(a.sin_port);
	}
	return r;
}

static int g_connect(int s, unsigned ip, unsigned port)
{
	struct sockaddr_in a;

	mk_addr(&a, ip, port);
	int r = sock_connect(s, &a);
	g_pump();
	return r;
}

static int g_send(int s, const void *buf, unsigned long len, int flags)
{
	int r = sock_send(s, buf, len, flags);
	g_pump();
	return r;
}

static int g_recv(int s, void *buf, unsigned long len, int flags)
{
	int r = sock_recv(s, buf, len, flags);
	g_pump();
	return r;
}

static int g_sendto(int s, const void *buf, unsigned long len, int flags,
		    unsigned ip, unsigned port)
{
	struct sockaddr_in a;

	mk_addr(&a, ip, port);
	int r = sock_sendto(s, buf, len, flags, &a, sizeof(a));
	g_pump();
	return r;
}

static int g_recvfrom(int s, void *buf, unsigned long len, int flags,
		      unsigned *ip, unsigned *port)
{
	struct sockaddr_in a;
	socklen_t alen = sizeof(a);

	mm_memset(&a, 0, sizeof(a));
	int r = sock_recvfrom(s, buf, len, flags, &a, &alen);
	g_pump();
	if (r >= 0) {
		if (ip)
			*ip = net_ntohl(a.sin_addr.s_addr);
		if (port)
			*port = net_ntohs(a.sin_port);
	}
	return r;
}

static int g_close(int s)
{
	int r = sock_close(s);
	g_pump();
	return r;
}

static int g_shutdown(int s, int how)
{
	int r = sock_shutdown(s, how);
	g_pump();
	return r;
}

static int g_setsockopt(int s, int level, int name, const void *val,
			unsigned len)
{
	int r = sock_setsockopt(s, level, name, val, len);
	g_pump();
	return r;
}

static int g_getsockopt(int s, int level, int name, void *val, unsigned *len)
{
	socklen_t l = *len;
	int r = sock_getsockopt(s, level, name, val, &l);
	*len = l;
	return r;
}

static int g_poll(int s, int events)
{
	return sock_poll(s, (short)events);
}

static int g_ioctl(int s, unsigned long req, void *arg)
{
	int r = sock_ioctl_net(s, req, arg);
	g_pump();
	return r;
}

static int g_sockname(int s, int peer, unsigned *ip, unsigned *port)
{
	struct sockaddr_in a;
	socklen_t len = sizeof(a);
	int r;

	mm_memset(&a, 0, sizeof(a));
	r = peer ? sock_getpeername(s, &a, &len) :
		   sock_getsockname(s, &a, &len);
	if (r >= 0) {
		if (ip)
			*ip = net_ntohl(a.sin_addr.s_addr);
		if (port)
			*port = net_ntohs(a.sin_port);
	}
	return r;
}

static int g_tcpinfo(int s, struct ns_tcpinfo *out)
{
	struct tcp_info ti;
	socklen_t len = sizeof(ti);
	int r;

	mm_memset(&ti, 0, sizeof(ti));
	r = sock_getsockopt(s, IPPROTO_TCP, TCP_INFO, &ti, &len);
	if (r < 0)
		return r;
	{
		/* tcpi_state is in the ABI's numbering; the harness speaks
		 * TCP_STATE_* */
		static const int k[12] = { -1,
					   TCP_STATE_ESTABLISHED,
					   TCP_STATE_SYN_SENT,
					   TCP_STATE_SYN_RECEIVED,
					   TCP_STATE_FIN_WAIT_1,
					   TCP_STATE_FIN_WAIT_2,
					   TCP_STATE_TIME_WAIT,
					   TCP_STATE_CLOSED,
					   TCP_STATE_CLOSE_WAIT,
					   TCP_STATE_LAST_ACK,
					   TCP_STATE_LISTEN,
					   TCP_STATE_CLOSING };

		out->state = ti.tcpi_state < 12 ? k[ti.tcpi_state] : -1;
	}
	out->rto_us = ti.tcpi_rto;
	out->rtt_us = ti.tcpi_rtt;
	out->rttvar_us = ti.tcpi_rttvar;
	out->snd_cwnd = ti.tcpi_snd_cwnd;
	out->snd_ssthresh = ti.tcpi_snd_ssthresh;
	out->snd_mss = ti.tcpi_snd_mss;
	out->rcv_mss = ti.tcpi_rcv_mss;
	out->unacked = ti.tcpi_unacked;
	out->total_retrans = ti.tcpi_total_retrans;
	return 0;
}

static int g_tcp_state(int s)
{
	net_socket_t *so = sock_get(s);

	if (!so || !so->tcp)
		return -1;
	return so->tcp->state;
}

static int g_send_oob(int s, unsigned char byte)
{
	net_socket_t *so = sock_get(s);

	if (!so || !so->tcp)
		return -ENOTCONN;
	int r = tcp_send_oob(so->tcp, byte);
	g_pump();
	return r;
}

static int g_ping(unsigned dst, unsigned id, unsigned seq, const void *data,
		  unsigned len)
{
	int r = icmp_send_echo(&sim_dev, dst, (uint16_t)id, (uint16_t)seq,
			       data, (uint16_t)len, 64);
	g_pump();
	return r;
}

/* Wait (the simulation runs meanwhile) up to timeout_ms for the reply:
 * 1 got it, 0 not. */
static int g_ping_reply(unsigned id, unsigned seq)
{
	uint32_t src = 0;
	uint8_t type = 0, code = 0, ttl = 0;
	uint16_t rseq = 0;
	uint64_t rtt = 0;

	int r = icmp_recv_reply(&src, (uint16_t)id, &type, &code, &rseq,
				timer_ms_to_ticks(1000), &rtt, (uint16_t)seq,
				&ttl);
	return r >= 0 && type == ICMP_ECHO_REPLY;
}

static void g_arp_add(unsigned ip, const unsigned char mac[6])
{
	arp_add_entry(ip, mac);
	g_pump();
}

static int g_route_add(unsigned dst, unsigned mask, unsigned gw)
{
	return route_add(dst, mask, gw, &sim_dev, 0,
			 gw ? (RTF_UP | RTF_GATEWAY) : RTF_UP);
}

static unsigned long long g_counter(int which)
{
	net_stats_info_t st;

	mm_memset(&st, 0, sizeof(st));
	net_get_stats(&st);
	switch (which) {
	case NSC_IP_IN_RECEIVES:
		return st.ip_in_receives;
	case NSC_IP_IN_HDR_ERRORS:
		return st.ip_in_hdr_errors;
	case NSC_IP_IN_DELIVERS:
		return st.ip_in_delivers;
	case NSC_IP_OUT_REQUESTS:
		return st.ip_out_requests;
	case NSC_TCP_ACTIVE_OPENS:
		return st.tcp_active_opens;
	case NSC_TCP_PASSIVE_OPENS:
		return st.tcp_passive_opens;
	case NSC_TCP_ATTEMPT_FAILS:
		return st.tcp_attempt_fails;
	case NSC_TCP_ESTAB_RESETS:
		return st.tcp_estab_resets;
	case NSC_TCP_IN_SEGS:
		return st.tcp_in_segs;
	case NSC_TCP_OUT_SEGS:
		return st.tcp_out_segs;
	case NSC_TCP_RETRANS_SEGS:
		return st.tcp_retrans_segs;
	case NSC_TCP_IN_ERRS:
		return st.tcp_in_errs;
	case NSC_TCP_OUT_RSTS:
		return st.tcp_out_rsts;
	case NSC_TCP_OOO_QUEUE_FULL:
		return st.tcp_ooo_queue_full;
	case NSC_TCP_ACCEPTQ_FULL:
		return st.tcp_acceptq_full;
	case NSC_TCP_SYNCOOKIE_SENT:
		return st.tcp_syncookie_sent;
	case NSC_UDP_IN_DATAGRAMS:
		return st.udp_in_datagrams;
	case NSC_UDP_OUT_DATAGRAMS:
		return st.udp_out_datagrams;
	case NSC_UDP_NO_PORTS:
		return st.udp_no_ports;
	case NSC_UDP_RCVBUF_ERRORS:
		return st.udp_rcvbuf_errors;
	case NSC_SKB_ALLOC_FAIL:
		return st.skb_alloc_fail;
	case NSC_KALLOC_LIVE:
		return test_kalloc_live;
	case NSC_KALLOC_BYTES:
		return test_kalloc_bytes;
	case NSC_KALLOC_PEAK:
		return test_kalloc_peak;
	case NSC_WARNINGS:
		return test_warnings;
	case NSC_TX_FRAMES:
		return sim_tx_frames;
	case NSC_RX_FRAMES:
		return sim_rx_frames;
	case NSC_SLAB_IRQOFF:
		return test_slab_irqoff;
	case NSC_TCP_CONNS: {
		static net_tcp_info_t *buf;

		if (!buf)
			buf = hs_malloc(sizeof(*buf) * 65536);
		return buf ? (unsigned long long)net_get_tcp_connections(buf,
									 65536) :
			     0;
	}
	}
	return 0;
}

static void g_alloc_fail(unsigned long long nth, unsigned long long every)
{
	test_alloc_fail(nth, every);
}

static void g_skb_fail(unsigned long long nth, unsigned long long every)
{
	test_skb_fail(nth, every);
}

static void g_quiet(int on)
{
	test_quiet = on;
}

static void g_isn_fix(int on, unsigned value)
{
	test_sip12_fixed = on;
	test_sip12_value = value;
}

static void g_slab_strict(int on)
{
	test_slab_strict = on;
}

const struct ns_ops ns_ops = {
	.init = g_init,
	.rx = g_rx,
	.rx_nopump = g_rx_nopump,
	.tick = g_tick,
	.pump = g_pump,
	.socket = g_socket,
	.set_nonblock = g_set_nonblock,
	.bind = g_bind,
	.listen = g_listen,
	.accept = g_accept,
	.connect = g_connect,
	.send = g_send,
	.recv = g_recv,
	.sendto = g_sendto,
	.recvfrom = g_recvfrom,
	.close = g_close,
	.shutdown = g_shutdown,
	.setsockopt = g_setsockopt,
	.getsockopt = g_getsockopt,
	.poll = g_poll,
	.ioctl = g_ioctl,
	.sockname = g_sockname,
	.tcpinfo = g_tcpinfo,
	.tcp_state = g_tcp_state,
	.send_oob = g_send_oob,
	.ping = g_ping,
	.ping_reply = g_ping_reply,
	.arp_add = g_arp_add,
	.route_add = g_route_add,
	.counter = g_counter,
	.alloc_fail = g_alloc_fail,
	.skb_fail = g_skb_fail,
	.quiet = g_quiet,
	.isn_fix = g_isn_fix,
	.slab_strict = g_slab_strict,
};
