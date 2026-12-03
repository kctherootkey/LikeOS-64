/* LikeOS wireless compat layer -- socket buffers, NAPI and Ethernet
 * helpers with the conventional names (skbuff.h, netdevice.h subset,
 * etherdevice.h, if_ether.h).
 *
 * The skb is the LikeOS sk_buff (kernel/net/skb.h): a linear part, page
 * fragments and a frag_list, a 48-byte control block.  The non-linear
 * helpers (skb_shinfo, skb_frag_*, skb_add_rx_frag, pskb_may_pull,
 * pskb_trim, skb_linearize, skb_header_pointer, skb_copy_bits, ...) are
 * the core's; page fragments hold uses of the kernel's page-use registry,
 * which get_page/put_page count too.  Name clashes are resolved
 * by argument count:
 *   skb_put(skb, len)  appends len bytes (conventional);
 *   skb_put(skb)       drops a use (LikeOS);
 *   skb_clone/skb_copy/skb_unshare/skb_copy_expand take the conventional
 *   gfp argument or not.
 * skb_cow_head()/pskb_expand_head() return 0 or -ENOMEM and never replace
 * the skb: missing room is made in place (the header stays).
 * skb->protocol: the network core keeps it in host byte order; frames
 * net80211 hands to drivers carry it in network order (what drivers
 * compare with cpu_to_be16(ETH_P_*)), net80211 converts at the boundary.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_SKBUFF_H
#define WL_SKBUFF_H

#include <wl/types.h>
#include <wl/string.h>
#include <wl/slab.h>
#include <wl/bitops.h>
#include <wl/byteorder.h>
#include <wl/spinlock.h>
#include <wl/jiffies.h>

/* ---- Ethernet ---- */
#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif
#ifndef ETH_HLEN
#define ETH_HLEN 14
#endif
#define ETH_TLEN 2
#define ETH_ZLEN 60
#define ETH_DATA_LEN 1500
#define ETH_FRAME_LEN 1514
#define ETH_FCS_LEN 4
#define ETH_MIN_MTU 68
#define ETH_MAX_MTU 0xFFFFU
#ifndef ETH_P_IP
#define ETH_P_IP 0x0800
#endif
#ifndef ETH_P_ARP
#define ETH_P_ARP 0x0806
#endif
#ifndef ETH_P_IPV6
#define ETH_P_IPV6 0x86DD
#endif
#define ETH_P_LOOP 0x0060
#define ETH_P_PUP 0x0200
#define ETH_P_X25 0x0805
#define ETH_P_TEB 0x6558
#define ETH_P_RARP 0x8035
#define ETH_P_AARP 0x80F3
#define ETH_P_8021Q 0x8100
#define ETH_P_IPX 0x8137
#define ETH_P_PAUSE 0x8808
#define ETH_P_MPLS_UC 0x8847
#define ETH_P_PAE 0x888E
#define ETH_P_AOE 0x88A2
#define ETH_P_8021AD 0x88A8
#define ETH_P_802_EX1 0x88B5
#define ETH_P_WAI 0x88B4
#define ETH_P_PREAUTH 0x88C7
#define ETH_P_LINK_CTL 0x886c
#define ETH_P_TDLS 0x890D
#define ETH_P_80221 0x8917
#define ETH_P_802_3_MIN 0x0600
#define ETH_P_802_3 0x0001
#define ETH_P_AX25 0x0002
#define ETH_P_ALL 0x0003
#define ETH_P_802_2 0x0004
#define ETH_P_SNAP 0x0005
#define ETH_P_DSA 0x001B
#define ETH_P_IEEE802154 0x00F6
struct ethhdr {
	unsigned char h_dest[ETH_ALEN];
	unsigned char h_source[ETH_ALEN];
	__be16 h_proto;
} __packed;

/* An IPv6 address (drivers keep tables of them for neighbour-discovery
 * offload; the network stack here has no IPv6). */
struct in6_addr {
	union {
		u8 u6_addr8[16];
		__be16 u6_addr16[8];
		__be32 u6_addr32[4];
	} in6_u;
};
#define s6_addr in6_u.u6_addr8
#define s6_addr16 in6_u.u6_addr16
#define s6_addr32 in6_u.u6_addr32
struct inet6_dev;
/* The IPv4 header (drivers look at the protocol for checksum offload). */
struct iphdr {
	union {
		u8 ihl_version;
		struct {	/* little-endian bit order */
			u8 ihl:4,
			   version:4;
		};
	};
	u8 tos;
	__be16 tot_len;
	__be16 id;
	__be16 frag_off;
	u8 ttl;
	u8 protocol;
	__sum16 check;
	__be32 saddr;
	__be32 daddr;
} __packed;
#define ip_hdr(skb) ((struct iphdr *)skb_network_header(skb))
#define tcp_hdrlen(skb) ((unsigned int)(skb_transport_header(skb)[12] >> 4) * 4)

static inline bool is_zero_ether_addr(const u8 *a)
{
	return (a[0] | a[1] | a[2] | a[3] | a[4] | a[5]) == 0;
}
static inline bool is_multicast_ether_addr(const u8 *a)
{
	return (a[0] & 0x01) != 0;
}
static inline bool is_multicast_ether_addr_64bits(const u8 *a)
{
	return is_multicast_ether_addr(a);
}
static inline bool is_local_ether_addr(const u8 *a)
{
	return (a[0] & 0x02) != 0;
}
static inline bool is_broadcast_ether_addr(const u8 *a)
{
	return (a[0] & a[1] & a[2] & a[3] & a[4] & a[5]) == 0xff;
}
static inline bool is_unicast_ether_addr(const u8 *a)
{
	return !is_multicast_ether_addr(a);
}
static inline bool is_valid_ether_addr(const u8 *a)
{
	return !is_multicast_ether_addr(a) && !is_zero_ether_addr(a);
}
static inline bool is_link_local_ether_addr(const u8 *a)
{
	static const u8 base[ETH_ALEN] = { 0x01, 0x80, 0xc2, 0, 0, 0 };

	return kmemcmp(a, base, 5) == 0 && (a[5] & 0xf0) == 0;
}
static inline bool ether_addr_equal(const u8 *a, const u8 *b)
{
	return kmemcmp(a, b, ETH_ALEN) == 0;
}
#define ether_addr_equal_unaligned(a, b) ether_addr_equal(a, b)
#define ether_addr_equal_64bits(a, b) ether_addr_equal(a, b)
static inline bool ether_addr_equal_masked(const u8 *a, const u8 *b,
					   const u8 *mask)
{
	for (int i = 0; i < ETH_ALEN; i++)
		if ((a[i] ^ b[i]) & mask[i])
			return 0;
	return 1;
}
static inline void ether_addr_copy(u8 *dst, const u8 *src)
{
	kmemcpy(dst, src, ETH_ALEN);
}
static inline void eth_zero_addr(u8 *addr)
{
	kmemset(addr, 0, ETH_ALEN);
}
/* (The LikeOS net core has an array of this name: only the call form is
 * redirected.) */
static inline void wl_eth_broadcast_addr(u8 *addr)
{
	kmemset(addr, 0xff, ETH_ALEN);
}
#define eth_broadcast_addr(addr) wl_eth_broadcast_addr(addr)
static inline void eth_random_addr(u8 *addr)
{
	random_get_bytes(addr, ETH_ALEN, 0);
	addr[0] &= 0xfe; /* unicast */
	addr[0] |= 0x02; /* locally administered */
}
#define random_ether_addr(a) eth_random_addr(a)
static inline u64 ether_addr_to_u64(const u8 *addr)
{
	u64 u = 0;

	for (int i = 0; i < ETH_ALEN; i++)
		u = u << 8 | addr[i];
	return u;
}
static inline void u64_to_ether_addr(u64 u, u8 *addr)
{
	for (int i = ETH_ALEN - 1; i >= 0; i--) {
		addr[i] = (u8)u;
		u >>= 8;
	}
}
static inline void eth_addr_dec(u8 *addr)
{
	u64_to_ether_addr(ether_addr_to_u64(addr) - 1, addr);
}
static inline void eth_addr_inc(u8 *addr)
{
	u64_to_ether_addr(ether_addr_to_u64(addr) + 1, addr);
}
static inline bool eth_proto_is_802_3(__be16 proto)
{
	return be16_to_cpu(proto) >= ETH_P_802_3_MIN;
}
extern const u8 eth_reserved_addr_base[ETH_ALEN];
#define mac_pton(s, mac) wl_mac_pton((s), (mac))
bool wl_mac_pton(const char *s, u8 *mac);

typedef u64 netdev_features_t;

/* ---- skb allocation and release ---- */
#define NET_SKB_PAD 32
#define NET_IP_ALIGN 0
#define SKB_DATA_ALIGN(x) (((x) + 63) & ~63UL)
#define SKB_TRUESIZE(x) ((x) + 256)
/* The part of a receive buffer of `x' bytes a frame may fill when the
 * conventional shared-info block (320 bytes) sits at its end: drivers
 * size their DMA lengths with it (frames are copied here, the limit is
 * kept so the device writes what it would elsewhere). */
#define WL_SKB_SHINFO_SIZE 320
#define SKB_WITH_OVERHEAD(x) ((x) - SKB_DATA_ALIGN(WL_SKB_SHINFO_SIZE))
#define CHECKSUM_HW CHECKSUM_PARTIAL
/* A buffer larger than a small slot comes from the fitted classes (a few
 * pages) when they have one, else from a jumbo slot: drivers keep many
 * 2..12 KB receive buffers posted (brcmfmac 255 x 2 KB + 8 KB control
 * buffers), which must not each take 64 KB from the stack's jumbo pool. */
static inline struct sk_buff *wl_alloc_skb_room(unsigned int headroom,
						unsigned int size)
{
	struct sk_buff *skb = NULL;

	if ((u64)headroom + size > SKB_SMALL_DATA)
		skb = skb_alloc_fit(headroom, size);
	if (!skb)
		skb = skb_alloc_headroom(headroom, size);
	return skb;
}
static inline struct sk_buff *alloc_skb(unsigned int size, gfp_t gfp)
{
	(void)gfp;
	return wl_alloc_skb_room(0, size);
}
#define __alloc_skb(size, gfp, flags, node) alloc_skb((size), (gfp))
static inline struct sk_buff *__dev_alloc_skb(unsigned int len, gfp_t gfp)
{
	(void)gfp;
	return wl_alloc_skb_room(NET_SKB_PAD, len);
}
#define dev_alloc_skb(len) __dev_alloc_skb((len), GFP_ATOMIC)
#define __netdev_alloc_skb(dev, len, gfp) __dev_alloc_skb((len), (gfp))
#define netdev_alloc_skb(dev, len) __dev_alloc_skb((len), GFP_ATOMIC)
#define netdev_alloc_skb_ip_align(dev, len) __dev_alloc_skb((len), GFP_ATOMIC)
#define __netdev_alloc_skb_ip_align(dev, len, gfp) __dev_alloc_skb((len), (gfp))
#define napi_alloc_skb(napi, len) __dev_alloc_skb((len), GFP_ATOMIC)
#define __napi_alloc_skb(napi, len, gfp) __dev_alloc_skb((len), (gfp))
#define alloc_skb_with_frags(h, d, o, e, g) alloc_skb((h) + (d), (g))
#define kfree_skb(skb) skb_free(skb)
#define kfree_skb_reason(skb, reason) skb_free(skb)
#define consume_skb(skb) skb_free(skb)
#define dev_kfree_skb(skb) skb_free(skb)
#define dev_kfree_skb_any(skb) skb_free(skb)
#define dev_kfree_skb_irq(skb) skb_free(skb)
#define dev_consume_skb_any(skb) skb_free(skb)
#define dev_consume_skb_irq(skb) skb_free(skb)
#define napi_consume_skb(skb, budget) skb_free(skb)
static inline void kfree_skb_list(struct sk_buff *segs)
{
	while (segs) {
		struct sk_buff *next = segs->next;

		skb_free(segs);
		segs = next;
	}
}
#define skb_mark_not_on_list(skb) ((skb)->next = NULL)

/* Arity-dispatched names (see above). */
#define __wl_skb_sel2(_1, _2, NAME, ...) NAME
#define __wl_skb_sel4(_1, _2, _3, _4, NAME, ...) NAME
#define __wl_skb_put_ref(skb) (skb_put)(skb)
#define __wl_skb_put_len(skb, len) ((void *)skb_append((skb), (len)))
#define skb_put(...) __wl_skb_sel2(__VA_ARGS__, __wl_skb_put_len, __wl_skb_put_ref)(__VA_ARGS__)
#define __wl_skb_clone1(skb) (skb_clone)(skb)
#define __wl_skb_clone2(skb, gfp) (skb_clone)(skb)
#define skb_clone(...) __wl_skb_sel2(__VA_ARGS__, __wl_skb_clone2, __wl_skb_clone1)(__VA_ARGS__)
#define __wl_skb_copy1(skb) (skb_copy)(skb)
#define __wl_skb_copy2(skb, gfp) (skb_copy)(skb)
#define skb_copy(...) __wl_skb_sel2(__VA_ARGS__, __wl_skb_copy2, __wl_skb_copy1)(__VA_ARGS__)
#define __wl_skb_unshare1(skb) (skb_unshare)(skb)
#define __wl_skb_unshare2(skb, gfp) (skb_unshare)(skb)
#define skb_unshare(...) __wl_skb_sel2(__VA_ARGS__, __wl_skb_unshare2, __wl_skb_unshare1)(__VA_ARGS__)
#define __wl_skb_cexp3(skb, h, t) (skb_copy_expand)((skb), (h), (t))
#define __wl_skb_cexp4(skb, h, t, gfp) (skb_copy_expand)((skb), (h), (t))
#define skb_copy_expand(...) __wl_skb_sel4(__VA_ARGS__, __wl_skb_cexp4, __wl_skb_cexp3, _, _)(__VA_ARGS__)
#define pskb_copy(skb, gfp) (pskb_copy)(skb)

/* ---- data area ---- */
#define __skb_put(skb, len) ((void *)skb_append((skb), (len)))
static inline void *skb_put_data(struct sk_buff *skb, const void *data,
				 unsigned int len)
{
	void *p = skb_append(skb, len);

	kmemcpy(p, data, len);
	return p;
}
#define __skb_put_data(skb, data, len) skb_put_data((skb), (data), (len))
static inline void *skb_put_zero(struct sk_buff *skb, unsigned int len)
{
	void *p = skb_append(skb, len);

	kmemset(p, 0, len);
	return p;
}
#define __skb_put_zero(skb, len) skb_put_zero((skb), (len))
static inline void skb_put_u8(struct sk_buff *skb, u8 val)
{
	*(u8 *)skb_append(skb, 1) = val;
}
#define __skb_put_u8(skb, val) skb_put_u8((skb), (val))
/* The conventional skb_push returns void * (drivers assign it to header
 * structure pointers); the core's returns uint8_t *. */
#define skb_push(skb, len) ((void *)(skb_push)((skb), (len)))
#define __skb_push(skb, len) skb_push((skb), (len))
static inline void *__skb_pull(struct sk_buff *skb, unsigned int len)
{
	return skb_pull(skb, len);
}
#define skb_pull_inline(skb, len) skb_pull((skb), (len))
static inline void *skb_pull_data(struct sk_buff *skb, size_t len)
{
	void *data = skb->data;

	if (skb->len < len)
		return NULL;
	skb_pull(skb, (u32)len);
	return data;
}
#define __skb_trim(skb, len) skb_trim((skb), (len))
static inline u8 *skb_tail_pointer(const struct sk_buff *skb)
{
	return skb->tail;
}
static inline u8 *skb_end_pointer(const struct sk_buff *skb)
{
	return skb->end;
}
static inline unsigned int skb_end_offset(const struct sk_buff *skb)
{
	return (unsigned int)(skb->end - skb->head);
}
static inline void skb_set_tail_pointer(struct sk_buff *skb, int offset)
{
	skb->tail = skb->data + offset;
}
static inline void skb_reset_tail_pointer(struct sk_buff *skb)
{
	skb->tail = skb->data;
}
#define skb_data_len(skb) ((skb)->data_len)
#define skb_is_gso(skb) ((void)(skb), 0)
#define skb_frag_dma_map(dev, frag, offset, size, dir)                   \
	dma_map_page((dev), skb_frag_page(frag),                         \
		     skb_frag_off(frag) + (offset), (size), (dir))
#define skb_frag_address_safe(frag) skb_frag_address(frag)
/* The data private and writable (linear part).  0 or -ENOMEM. */
static inline int skb_ensure_writable(struct sk_buff *skb, unsigned int len)
{
	if (!pskb_may_pull(skb, len))
		return -ENOMEM;
	if (!skb_cloned(skb))
		return 0;
	return skb_expand_head_inplace(skb, skb_headroom(skb),
				       skb_availroom(skb));
}
/* nhead/ntail: bytes MORE than the skb has now (the conventional
 * contract); the data is private afterwards. */
#define pskb_expand_head(skb, h, t, gfp) (pskb_expand_head)((skb), (h), (t))
/* Make the data private and writable with `tailbits' bytes of tailroom,
 * for in-place encryption: the skb is made linear, so the trailer is the
 * skb itself and the result is one buffer (1) or -ENOMEM. */
static inline int skb_cow_data(struct sk_buff *skb, int tailbits,
			       struct sk_buff **trailer)
{
	u32 tail = tailbits > 0 ? (u32)tailbits : 0;

	if (skb_linearize_cow(skb))
		return -ENOMEM;
	if (skb_tailroom(skb) < tail &&
	    skb_expand_head_inplace(skb, skb_headroom(skb), tail))
		return -ENOMEM;
	*trailer = skb;
	return 1;
}
/* Append len bytes at the end of `tail', the last buffer of `skb' (the
 * skb itself, or a member of its frag_list). */
static inline void *pskb_put(struct sk_buff *skb, struct sk_buff *tail,
			     int len)
{
	if (tail != skb) {
		skb->data_len += (u32)len;
		skb->len += (u32)len;
	}
	return skb_append(tail, (u32)len);
}
/* Fragment buffers of build_skb(): plain allocations here. */
static inline void *wl_alloc_frag(unsigned int size)
{
	return kmalloc(size, GFP_ATOMIC);
}
#define napi_alloc_frag(size) wl_alloc_frag(size)
#define netdev_alloc_frag(size) wl_alloc_frag(size)
#define napi_alloc_frag_align(size, align) wl_alloc_frag(size)
#define netdev_alloc_frag_align(size, align) wl_alloc_frag(size)
#define skb_free_frag(p) wl_free_frag(p)
#define page_frag_free(p) wl_free_frag(p)
/* An skb around a buffer the driver filled: the skb gets its own area
 * with the buffer's bytes at the same offsets (the driver then reserves
 * its headroom and puts the length), the buffer is freed (a page pool
 * buffer goes back to its pool: wl_free_frag). */
#define WL_BUILD_SKB_HEADROOM 128
static inline struct sk_buff *wl_build_skb(void *data, unsigned int frag_size)
{
	unsigned int size = frag_size ? frag_size : (unsigned int)ksize(data);
	struct sk_buff *skb;

	/* The conventional skb keeps its shared info at the end of the
	 * buffer: a frame fills at most SKB_WITH_OVERHEAD(size) bytes, the
	 * rest need not be copied. */
	if (size > SKB_DATA_ALIGN(WL_SKB_SHINFO_SIZE))
		size = SKB_WITH_OVERHEAD(size);

	if (!data || !size)
		return NULL;
	/* Headroom in front of the copy: drivers push radiotap headers
	 * into the room the receive descriptor they pulled leaves, which a
	 * hostile descriptor makes too small. */
	skb = skb_alloc_fit(WL_BUILD_SKB_HEADROOM, size);
	if (!skb)
		return NULL;
	if (skb_tailroom(skb) < size) {
		skb_free(skb);
		return NULL;
	}
	kmemcpy(skb->data, data, size);
	wl_free_frag(data);
	return skb;
}
#define build_skb(data, frag_size) wl_build_skb((data), (frag_size))
#define napi_build_skb(data, frag_size) wl_build_skb((data), (frag_size))
#define slab_build_skb(data) wl_build_skb((data), 0)
/* Zero `pad' bytes after the data (the length is not changed).  The
 * bytes go into a private linear part: an skb whose data is shared
 * (skb_cloned: a TCP segment's payload in flight) or too short, or that
 * is non-linear, gets one first.  On failure the skb is freed when
 * asked. */
static inline int __skb_pad(struct sk_buff *skb, int pad, bool free_on_error)
{
	int ntail;

	if (pad <= 0)
		return 0;
	if (!skb_cloned(skb) && skb_tailroom(skb) >= (u32)pad) {
		kmemset(skb->data + skb->len, 0, (size_t)pad);
		return 0;
	}
	ntail = (int)skb->data_len + pad - (int)(skb->end - skb->tail);
	if ((skb_cloned(skb) || ntail > 0) &&
	    (pskb_expand_head)(skb, 0, ntail > 0 ? (u32)ntail : 0))
		goto fail;
	if (skb_linearize(skb))
		goto fail;
	kmemset(skb->data + skb->len, 0, (size_t)pad);
	return 0;
fail:
	if (free_on_error)
		skb_free(skb);
	return -ENOMEM;
}
/* Zero-pad the data to `len' bytes.  On failure the skb is freed when
 * asked (skb_put_padto: always, the conventional contract). */
static inline int __skb_put_padto(struct sk_buff *skb, unsigned int len,
				  bool free_on_error)
{
	unsigned int size = skb->len;

	if (size >= len)
		return 0;
	if (__skb_pad(skb, (int)(len - size), free_on_error))
		return -ENOMEM;
	skb_append(skb, len - size);
	return 0;
}
#define skb_put_padto(skb, len) __skb_put_padto((skb), (len), 1)
#define skb_pad(skb, pad) __skb_pad((skb), (pad), 1)
/* Chains of received frames kept behind a first frame (the subframes of
 * an A-MSDU the device split): the first frame's frag_list, used as the
 * drivers conventionally do -- a chain through ->next whose lengths are
 * NOT counted in the first frame's (it is detached before the first frame
 * is handed on; freeing the first frame frees the chain).
 * wl_skb_frag_list_slot() gives the place to store the chain's first
 * link, wl_skb_frag_list() reads it, wl_skb_frag_list_take() detaches it.
 * Only for frames the driver still owns. */
static inline struct sk_buff **wl_skb_frag_list_slot(struct sk_buff *skb)
{
	return &skb_shinfo(skb)->frag_list;
}
static inline struct sk_buff *wl_skb_frag_list(const struct sk_buff *skb)
{
	return skb_shinfo(skb)->frag_list;
}
static inline struct sk_buff *wl_skb_frag_list_take(struct sk_buff *skb)
{
	struct sk_buff *chain = skb_shinfo(skb)->frag_list;

	skb_shinfo(skb)->frag_list = NULL;
	return chain;
}
/* An skb on a driver's private list (skb->list: the list_head view of
 * next/prev, present where kernel/ke/list.h came before kernel/net/skb.h,
 * as in every file that starts with the wl/ headers). */
#define skb_list_del_init(skb)              \
	do {                                \
		list_del(&(skb)->list);     \
		(skb)->next = NULL;         \
		(skb)->prev = NULL;         \
	} while (0)
/* Zero-pad to `len' bytes without changing the length (freed on
 * failure). */
static inline int skb_padto(struct sk_buff *skb, unsigned int len)
{
	unsigned int size = skb->len;

	if (size >= len)
		return 0;
	return skb_pad(skb, (int)(len - size));
}
#define eth_skb_pad(skb) skb_put_padto((skb), ETH_ZLEN)
static inline void skb_copy_from_linear_data(const struct sk_buff *skb,
					     void *to, unsigned int len)
{
	kmemcpy(to, skb->data, len);
}
static inline void skb_copy_from_linear_data_offset(const struct sk_buff *skb,
						    int offset, void *to,
						    unsigned int len)
{
	kmemcpy(to, skb->data + offset, len);
}
static inline void skb_copy_to_linear_data(struct sk_buff *skb,
					   const void *from, unsigned int len)
{
	kmemcpy(skb->data, from, len);
}
static inline void skb_copy_to_linear_data_offset(struct sk_buff *skb,
						  int offset, const void *from,
						  unsigned int len)
{
	kmemcpy(skb->data + offset, from, len);
}
static inline void skb_set_mac_header(struct sk_buff *skb, int offset)
{
	skb->mac_header = (u16)(skb->data - skb->head + offset);
}
static inline bool skb_mac_header_was_set(const struct sk_buff *skb)
{
	return skb->mac_header != SKB_HDR_UNSET;
}
static inline int skb_transport_offset(const struct sk_buff *skb)
{
	return (int)(skb_transport_header(skb) - skb->data);
}
static inline int skb_mac_offset(const struct sk_buff *skb)
{
	return (int)(skb_mac_header(skb) - skb->data);
}
static inline struct ethhdr *eth_hdr(const struct sk_buff *skb)
{
	return (struct ethhdr *)skb_mac_header(skb);
}
#define skb_checksum_none_assert(skb) ((void)((skb)->ip_summed = CHECKSUM_NONE))
#define skb_tx_timestamp(skb) do { (void)(skb); } while (0)
#define skb_record_rx_queue(skb, q) do { (void)(skb); } while (0)
#define skb_mark_for_recycle(skb) do { (void)(skb); } while (0)
#define skb_orphan(skb) do { (void)(skb); } while (0)
#define skb_dst_drop(skb) do { (void)(skb); } while (0)
#define skb_scrub_packet(skb, x) do { (void)(skb); } while (0)
#define skb_reset_network_header_compat skb_reset_network_header
#define skb_get_hash(skb) ((skb)->hash)
#define skb_set_hash(skb, h, t) ((void)((skb)->hash = (h)))

/* ---- queue mapping (multi-queue devices) ---- */
static inline u16 skb_get_queue_mapping(const struct sk_buff *skb)
{
	return skb->queue_mapping;
}
static inline void skb_set_queue_mapping(struct sk_buff *skb, u16 queue)
{
	skb->queue_mapping = queue;
}
static inline void skb_copy_queue_mapping(struct sk_buff *to,
					  const struct sk_buff *from)
{
	to->queue_mapping = from->queue_mapping;
}

/* ---- queues: struct sk_buff_head is the LikeOS skb_queue ---- */
#define sk_buff_head skb_queue
#define __skb_queue_head_init(q) skb_queue_init((q), "skb_queue")
#define skb_queue_head_init_class(q, k) skb_queue_head_init(q)
/* The caller locks (as the conventional API): the core's skb_queue_purge
 * takes the queue lock and would self-deadlock a caller holding it. */
static inline void __wl_skb_queue_purge(struct sk_buff_head *q)
{
	struct sk_buff *skb;

	while ((skb = __skb_dequeue(q)) != NULL)
		kfree_skb(skb);
}
#define __skb_queue_purge(q) __wl_skb_queue_purge(q)
#define skb_queue_purge_reason(q, r) skb_queue_purge(q)
#define skb_queue_walk(queue, skb)                                       \
	for (skb = (queue)->head; skb; skb = skb->next)
#define skb_queue_walk_safe(queue, skb, tmp)                             \
	for (skb = (queue)->head, tmp = skb ? skb->next : NULL; skb;     \
	     skb = tmp, tmp = skb ? skb->next : NULL)
#define skb_queue_walk_from(queue, skb) for (; skb; skb = skb->next)
#define skb_queue_walk_from_safe(queue, skb, tmp)                        \
	for (tmp = skb ? skb->next : NULL; skb;                          \
	     skb = tmp, tmp = skb ? skb->next : NULL)
#define skb_queue_reverse_walk(queue, skb)                               \
	for (skb = (queue)->tail; skb; skb = skb->prev)
#define skb_queue_reverse_walk_safe(queue, skb, tmp)                     \
	for (skb = (queue)->tail, tmp = skb ? skb->prev : NULL; skb;     \
	     skb = tmp, tmp = skb ? skb->prev : NULL)
static inline bool skb_queue_is_last(const struct sk_buff_head *q,
				     const struct sk_buff *skb)
{
	(void)q;
	return skb->next == NULL;
}
static inline bool skb_queue_is_first(const struct sk_buff_head *q,
				      const struct sk_buff *skb)
{
	(void)q;
	return skb->prev == NULL;
}
static inline struct sk_buff *skb_queue_next(const struct sk_buff_head *q,
					     const struct sk_buff *skb)
{
	(void)q;
	return skb->next;
}
static inline struct sk_buff *skb_queue_prev(const struct sk_buff_head *q,
					     const struct sk_buff *skb)
{
	(void)q;
	return skb->prev;
}
static inline struct sk_buff *skb_peek_next(struct sk_buff *skb,
					    const struct sk_buff_head *q)
{
	(void)q;
	return skb->next;
}
static inline u32 skb_queue_len_lockless(const struct sk_buff_head *q)
{
	return skb_queue_len(q);
}
static inline bool skb_queue_empty_lockless(const struct sk_buff_head *q)
{
	return skb_queue_empty(q);
}
/* Move every skb of `list' in front of / behind those of `head' (caller
 * holds both locks or owns the queues); `list' is left empty. */
static inline void __skb_queue_splice_init_compat(struct sk_buff_head *list,
						  struct sk_buff_head *head,
						  bool tail)
{
	struct sk_buff *first = list->head, *last = list->tail;
	u32 n = list->len;

	if (!first)
		return;
	if (tail) {
		first->prev = head->tail;
		if (head->tail)
			head->tail->next = first;
		else
			head->head = first;
		head->tail = last;
	} else {
		last->next = head->head;
		if (head->head)
			head->head->prev = last;
		else
			head->tail = last;
		head->head = first;
	}
	__atomic_store_n(&head->len, head->len + n, __ATOMIC_RELEASE);
	list->head = list->tail = NULL;
	__atomic_store_n(&list->len, 0, __ATOMIC_RELEASE);
}
#define skb_queue_splice_init(list, head) __skb_queue_splice_init_compat((list), (head), 0)
#define skb_queue_splice(list, head) __skb_queue_splice_init_compat((list), (head), 0)
#define skb_queue_splice_tail(list, head) __skb_queue_splice_init_compat((list), (head), 1)
#define __skb_queue_splice_tail_init(list, head) __skb_queue_splice_init_compat((list), (head), 1)
/* The caller locks (as the conventional API; the core's own function
 * takes both queue locks and self-deadlocks a caller holding them). */
#define skb_queue_splice_tail_init(list, head) __skb_queue_splice_init_compat((list), (head), 1)
/* Insert `newsk' after `prev' (NULL: at the head).  Caller locks. */
static inline void __skb_queue_after(struct sk_buff_head *q,
				     struct sk_buff *prev,
				     struct sk_buff *newsk)
{
	if (!prev) {
		__skb_queue_head(q, newsk);
		return;
	}
	newsk->prev = prev;
	newsk->next = prev->next;
	if (prev->next)
		prev->next->prev = newsk;
	else
		q->tail = newsk;
	prev->next = newsk;
	__atomic_store_n(&q->len, q->len + 1, __ATOMIC_RELEASE);
}
static inline void __skb_queue_before(struct sk_buff_head *q,
				      struct sk_buff *next,
				      struct sk_buff *newsk)
{
	if (!next) {
		__skb_queue_tail(q, newsk);
		return;
	}
	__skb_queue_after(q, next->prev, newsk);
}

/* ---- NAPI ---- */
/* A device that only carries NAPI contexts (never registered); free it
 * with free_netdev(). */
static inline struct net_device *alloc_netdev_dummy(int sizeof_priv)
{
	return alloc_netdev_mqs(sizeof_priv > 0 ? (size_t)sizeof_priv : 0,
				"napi%d", NET_NAME_ENUM, NULL, 1, 1);
}
/* The same for a net_device the driver embeds in its own structure. */
static inline void init_dummy_netdev(struct net_device *dev)
{
	kmemset(dev, 0, sizeof(*dev));
	kmemcpy(dev->ifname, "dummy", 6);
	dev->name = dev->ifname;
	dev->reg_slot = -1;
	dev->mtu = 1500;
}
/* Offload feature bits the network stack here never asks for (it hands
 * out no IPv6-offloaded or segmented packets): drivers list them in
 * their capabilities only. */
#ifndef NETIF_F_TSO6
#define NETIF_F_TSO6 (1ULL << 40)
#endif
#ifndef NETIF_F_IPV6_CSUM
#define NETIF_F_IPV6_CSUM (1ULL << 41)
#endif
#ifndef NETIF_F_HW_TC
#define NETIF_F_HW_TC (1ULL << 43)
#endif
#ifndef NETIF_F_HW_CSUM
#define NETIF_F_HW_CSUM (1ULL << 44)
#endif
#ifndef NETIF_F_HIGHDMA
#define NETIF_F_HIGHDMA (1ULL << 42)
#endif
/* Receive checksums: the IPv4/TCP/UDP code here verifies in software
 * unless a frame is CHECKSUM_UNNECESSARY; a CHECKSUM_COMPLETE sum a
 * driver reports is kept up to date over pushes and pulls all the same. */
static inline __wsum csum_unfold(__sum16 n)
{
	return (__wsum)n;
}
static inline void skb_postpush_rcsum(struct sk_buff *skb, const void *start,
				      unsigned int len)
{
	if (skb->ip_summed == CHECKSUM_COMPLETE)
		skb->csum = csum_partial(start, len, skb->csum);
}
static inline void skb_postpull_rcsum(struct sk_buff *skb, const void *start,
				      unsigned int len)
{
	if (skb->ip_summed == CHECKSUM_COMPLETE)
		skb->csum = ~csum_partial(start, len, ~skb->csum);
}
/* Hardware time stamps (fine timing measurement): packets carry none
 * here; what a driver stores goes to a scratch slot nobody reads. */
struct skb_shared_hwtstamps {
	ktime_t hwtstamp;
};
extern struct skb_shared_hwtstamps wl_skb_hwtstamps_sink;
static inline struct skb_shared_hwtstamps *skb_hwtstamps(struct sk_buff *skb)
{
	(void)skb;
	return &wl_skb_hwtstamps_sink;
}
#define __wl_napi_add3(dev, n, poll) (netif_napi_add)((dev), (n), (poll), NAPI_POLL_WEIGHT)
#define __wl_napi_add4(dev, n, poll, w) (netif_napi_add)((dev), (n), (poll), (w))
#define netif_napi_add(...) __wl_skb_sel4(__VA_ARGS__, __wl_napi_add4, __wl_napi_add3, _, _)(__VA_ARGS__)
#define netif_napi_add_weight(dev, n, poll, w) (netif_napi_add)((dev), (n), (poll), (w))
#define netif_napi_add_tx(dev, n, poll) (netif_napi_add)((dev), (n), (poll), NAPI_POLL_WEIGHT)
#define netif_napi_add_tx_weight(dev, n, poll, w) (netif_napi_add)((dev), (n), (poll), (w))
#define netif_napi_add_config(dev, n, poll, idx) (netif_napi_add)((dev), (n), (poll), NAPI_POLL_WEIGHT)
/* netif_napi_del() is the core's: it takes the context off its device's
 * list, which free_netdev() walks (iwlwifi frees its receive queues,
 * napi contexts included, before it frees the dummy device). */
#define __netif_napi_del(n) netif_napi_del(n)
/* No threaded NAPI here: polls run in the receive softirq. */
#define netif_threaded_enable(dev) ({ (void)(dev); 0; })
#define dev_set_threaded(dev, t) ({ (void)(dev); (void)(t); 0; })
#define napi_complete(n) napi_complete_done((n), 0)
/* napi_schedule_prep() and __napi_schedule() are the core's: the first
 * claims the context (false when it is disabled, or scheduled already --
 * then the running poll goes round once more), the second queues a
 * claimed one. */
#define __napi_schedule_irqoff(n) __napi_schedule(n)
#define napi_schedule_irqoff(n) ((void)napi_schedule(n))
#define napi_enable_locked(n) napi_enable(n)
#define napi_disable_locked(n) napi_disable(n)
static inline bool napi_is_scheduled(struct napi_struct *n)
{
	return (__atomic_load_n(&n->state, __ATOMIC_ACQUIRE) &
		NAPI_STATE_SCHED) != 0;
}
static inline void napi_synchronize(struct napi_struct *n)
{
	while (napi_is_scheduled(n))
		msleep(1);
}
/* Receive hand-off of full-MAC drivers (they build the Ethernet frame
 * themselves).  eth_type_trans() has the conventional effect: the
 * Ethernet header is pulled (skb->data at the payload, the mac header
 * recorded), pkt_type is set, the protocol is returned in network order.
 * The network core's netif_rx() wants skb->data AT the Ethernet header
 * and the protocol in host order, so netif_rx() in this code (wl_netif_rx)
 * pushes a pulled header back first; a frame that starts at its header
 * (net80211's path) passes unchanged. */
static inline __be16 eth_type_trans(struct sk_buff *skb,
				    struct net_device *dev)
{
	const u8 *h = skb->data;
	u16 proto;

	skb->dev = dev;
	skb_reset_mac_header(skb);
	if (skb->len < ETH_HLEN) {
		skb->pkt_type = PACKET_OTHERHOST;
		return cpu_to_be16(ETH_P_802_2);
	}
	if (is_multicast_ether_addr(h))
		skb->pkt_type = is_broadcast_ether_addr(h) ? PACKET_BROADCAST :
							     PACKET_MULTICAST;
	else if (!ether_addr_equal(h, dev->dev_addr))
		skb->pkt_type = PACKET_OTHERHOST;
	else
		skb->pkt_type = PACKET_HOST;
	proto = ((u16)h[12] << 8) | h[13];
	skb_pull(skb, ETH_HLEN);
	if (proto >= ETH_P_802_3_MIN)
		return cpu_to_be16(proto);
	/* 802.3 length field: raw IPX (0xFFFF) or an LLC frame */
	if (skb->len >= 2 && h[ETH_HLEN] == 0xFF && h[ETH_HLEN + 1] == 0xFF)
		return cpu_to_be16(ETH_P_802_3);
	return cpu_to_be16(ETH_P_802_2);
}
static inline int wl_netif_rx(struct sk_buff *skb)
{
	if (skb->mac_header != SKB_HDR_UNSET &&
	    skb_mac_header(skb) < skb->data &&
	    (unsigned long)(skb->data - skb_mac_header(skb)) <= ETH_HLEN) {
		unsigned int pulled = skb->data - skb_mac_header(skb);

		skb_push(skb, pulled);
		skb->protocol = ((u16)skb->data[12] << 8) | skb->data[13];
	}
	return netif_rx(skb);
}
#define netif_rx(skb) wl_netif_rx(skb)
#define netif_rx_ni(skb) netif_rx(skb)
/* A batch of received frames (skb->list) to the network core.  A macro:
 * skb->list exists only where the list header came first. */
#define netif_receive_skb_list(head)                                       \
	do {                                                               \
		struct sk_buff *nrsl_skb_, *nrsl_tmp_;                     \
                                                                           \
		list_for_each_entry_safe(nrsl_skb_, nrsl_tmp_, (head), list) { \
			skb_list_del_init(nrsl_skb_);                      \
			netif_receive_skb(nrsl_skb_);                      \
		}                                                          \
	} while (0)
#define napi_gro_flush_compat(n) napi_gro_flush(n)
#define NAPI_GRO_CB(skb) ((void *)(skb)->cb)
#define GRO_NORMAL 0
#define GRO_DROP 1


/* ---- hardware address lists (multicast filters handed to SoftMAC
 * drivers by net80211's prepare_multicast) ---- */
/* The entries are the core's own (kernel/net/netdevice.h: addr[6]);
 * the list is a snapshot array of them. */
struct netdev_hw_addr_list {
	int count;
	struct netdev_hw_addr *a;
};
#define netdev_hw_addr_list_count(l) ((l)->count)
#define netdev_hw_addr_list_empty(l) (netdev_hw_addr_list_count(l) == 0)
#define netdev_hw_addr_list_for_each(ha, l) \
	for ((ha) = (l)->a; (ha) < (l)->a + (l)->count; (ha)++)

/* traffic-control offload kinds (ndo_setup_tc; not offered here) */
enum tc_setup_type {
	TC_QUERY_CAPS,
	TC_SETUP_QDISC_MQPRIO,
	TC_SETUP_QDISC_TAPRIO = 9,
};
struct net_device_path;
struct net_device_path_ctx;

#endif /* WL_SKBUFF_H */
