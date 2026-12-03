// LikeOS — Socket Buffer (sk_buff)
//
// A reference-counted, ownership-transferring packet buffer used end-to-end
// by the network stack.
//
// Layout
// ------
// An skb is a HEADER (struct sk_buff: pointers, metadata, control block)
// and a DATA area it points into:
//
//     head            data               tail            end
//      |<- headroom ->|<------ len ------>|<- tailroom ->|
//
// The data area is a "slot": one allocation holding an embedded sk_buff
// header, the skb_shared_info that counts how many headers use the data,
// and the buffer itself.  skb_alloc() returns the slot's embedded header.
// skb_clone() hands out a second header (from the clone-header pool) that
// points at the SAME data, so the data lives until its last header is gone
// (shinfo->dataref).  A cloned buffer is read-only: whoever wants to write
// into it takes skb_unshare() / skb_copy() / skb_cow() first.
//
// Non-linear skbs
// ---------------
// The bytes of a packet need not all be in the slot.  skb->len counts all
// of them; skb->data_len the part that is elsewhere, so the slot (the
// "linear part" or "head") holds skb_headlen() = len - data_len bytes,
// data..tail.  The rest, in order:
//   * up to MAX_SKB_FRAGS page fragments (shinfo->frags[0..nr_frags-1]):
//     a page block of the page-use registry (kernel/mm/page_use.h), an
//     offset into it and a size.  The skb holds one page use per
//     fragment; drivers hand received pages over this way
//     (skb_add_rx_frag) instead of copying them;
//   * then a chain of further skbs (shinfo->frag_list, linked through
//     ->next), each with its own data, whose lengths count in data_len.
// Fragments and the frag_list belong to the DATA (they are in the shared
// info): clones share them, and they are released -- the page uses
// dropped (a page pool page returns to its pool), the chain freed -- when
// the last header of the data is gone, in whatever context that is.
// Whoever reads beyond the linear part uses the helpers: pskb_may_pull()
// (make the first n bytes linear) before touching a header,
// skb_header_pointer() / skb_copy_bits() to read anywhere, skb_checksum()
// to sum, pskb_trim() / pskb_pull() to cut, skb_linearize() where a
// function needs the whole packet in one piece.  skb_append(), skb_trim()
// and skb_pull() work on the linear part only (BUG / WARN otherwise).
//
// Header/payload split (dataref)
// ------------------------------
// shinfo->dataref counts the headers using the data in its low 16 bits
// and, in its high 16 bits (SKB_DATAREF_SHIFT), those of them that use
// the PAYLOAD only (skb->nohdr: they never read or write the headroom or
// the headers in front of skb->data).  TCP marks every skb it queues for
// sending so (skb_header_release); a clone that goes out then owns the
// headroom alone and pushes the TCP, IP and link headers into it without
// a copy, although the payload is shared: skb_header_cloned() is false
// for it.  skb_cloned() still counts every header -- a second clone of the
// queued skb while the first is in flight copies (TCP does).
//
// Memory
// ------
// Slots come from two general size classes, small (a full Ethernet frame
// plus headroom) and jumbo (a full IPv4 datagram plus headroom), and a few
// fitted classes in between that only skb_alloc_fit() hands out (dynamic
// memory only, see below).  Each general class has
// a static pool -- the fast path, usable from any context including hard
// interrupts, because taking a slot is one swing of a free-list pointer
// under a short lock -- and a dynamic part built from slab memory when the
// static pool runs dry.  The slab allocator may never be called with
// interrupts disabled (a free can trigger a TLB-shootdown IPI that a CPU
// spinning with interrupts off cannot answer), so dynamic slots are:
//   * allocated in the caller's context only when interrupts are enabled
//     (every lock in the network stack is taken with interrupts off, so an
//     interrupts-enabled caller holds none of them);
//   * otherwise taken from a RESERVE of pre-allocated dynamic slots that
//     the network housekeeping softirq refills (process context,
//     interrupts on, no locks) whenever it runs low;
//   * never freed where they are released: a released dynamic slot goes
//     back onto the reserve, and the housekeeping softirq gives memory
//     beyond the reserve's high-water mark back to the slab allocator.
// A fitted class has no static pool and is never refilled ahead of use:
// its reserve holds only slots that were released, and the housekeeping
// softirq gives them back once the class has not been used for a while.
// All dynamic memory is accounted globally and capped (skb_dyn_limit: 3/16
// of the free memory at boot, at least 64 MB).
//
// Ownership rules
// ---------------
//   * skb_alloc() returns a new skb with one reference (the caller's).
//   * Passing an skb to a queueing or transmit function transfers that
//     reference; the caller must not touch the skb afterwards.
//   * skb_get() takes another reference on the SAME header.
//   * skb_put() drops a reference (the name this stack has always used for
//     the release; skb_free() is the same call).  The header goes away at
//     zero, the data when its last header is gone.
//   * skb_append() adds bytes at the tail (the "put" of other stacks),
//     skb_push() at the head, skb_pull() removes from the head,
//     skb_trim() shortens the tail (linear part; pskb_* for the rest).
//
// Lock order: skb_queue_t locks, the pool locks and the page registry's
// locks are leaves.  No lock is ever held across a call into another
// layer.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_SKB_H
#define LIKEOS_SKB_H

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h> // spinlock_t
#include <kernel/uapi/bug.h>
#include <kernel/net/rbtree.h>

struct net_device;
typedef struct net_device net_device_t;

#define SKB_HEADROOM 128 // reserved at front for header prepends
/* A small slot must hold a maximum Ethernet frame (1518) PLUS the headroom
 * every skb reserves, because skb_alloc() sizes its request as payload +
 * SKB_HEADROOM.  At 1536 it did not: a full-size received frame (1514 +
 * 128) fell through to the JUMBO pool, whose 128 slots were the whole
 * receive capacity of the machine for full-MTU segments.  16-aligned. */
#define SKB_SMALL_DATA (1536 + SKB_HEADROOM)
/* A jumbo slot holds a full 65535-byte IPv4 datagram plus the headroom. */
#define SKB_JUMBO_DATA (65536 + SKB_HEADROOM)
/* Largest payload skb_alloc() accepts. */
#define SKB_MAX_ALLOC (SKB_JUMBO_DATA - SKB_HEADROOM)

/* Size of the protocol control block (skb->cb): private scratch space of
 * the layer that currently owns the skb.  Every layer may overwrite it. */
#define SKB_CB_SIZE 48

// skb->ip_summed: what is known about the transport checksum.
#define CHECKSUM_NONE 0 // nothing known; software verifies
#define CHECKSUM_UNNECESSARY 1 // verified (hardware or an earlier layer)
#define CHECKSUM_COMPLETE 2 // skb->csum is the ones' complement sum of
	// the packet from the network header on
#define CHECKSUM_PARTIAL 3 // TX: checksum to be finished at csum_start +
	// csum_offset (offload; not used by drivers yet)

// skb->pkt_type: how the frame was addressed at layer 2.
#define PACKET_HOST 0
#define PACKET_BROADCAST 1
#define PACKET_MULTICAST 2
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING 4
#define PACKET_LOOPBACK 5

#define SKB_HDR_UNSET 0xFFFFu // network/transport/mac header not set

// Size classes (skb_shared_info.cls).
#define SKB_CLS_SMALL 0
#define SKB_CLS_JUMBO 1
/* Fitted classes between the two, of 1, 2, 3, 4, 6, 8 and 12 pages per
 * slot: dynamic memory only (no static pool), handed out by
 * skb_alloc_fit() alone -- for a buffer that holds what it carries for a
 * while (a merged received segment) and should be charged about that,
 * not a whole jumbo slot. */
#define SKB_CLS_FIT0 2
#define SKB_NR_FIT 7
#define SKB_NR_CLS (SKB_CLS_FIT0 + SKB_NR_FIT)

struct skb_slot;
struct page; // a page block of the page-use registry (kernel/mm/page_use.h)
struct sk_buff;

/* Page fragments per skb. */
#define MAX_SKB_FRAGS 17

/* One page fragment: `size' bytes at `offset' into page block `page'. */
typedef struct skb_frag {
	struct page *page;
	uint32_t offset;
	uint32_t size;
} skb_frag_t;

/* dataref: headers using the data (low 16 bits) and, of those, the ones
 * using the payload only (high 16 bits; skb->nohdr). */
#define SKB_DATAREF_SHIFT 16
#define SKB_DATAREF_MASK ((1u << SKB_DATAREF_SHIFT) - 1)

/* Shared state of one data area, used by every header that points at it. */
typedef struct skb_shared_info {
	volatile uint32_t dataref; // see SKB_DATAREF_SHIFT
	/* lives of the slot: its data in use (1), its embedded header in
	 * use after that header's data moved to another slot (1) */
	volatile uint32_t slotref;
	uint8_t cls; // SKB_CLS_*
	uint8_t dynamic; // slab-backed (1) or static pool (0)
	uint8_t nr_frags; // page fragments in frags[]
	uint8_t tx_flags; // time-stamping requests of drivers (unused: 0)
	uint16_t gso_segs; // segments merged into this one (GRO), 0/1 = one
	uint16_t gso_size; // payload size of each merged segment (GRO)
	uint32_t gso_type; // segmentation offload type (none here: 0)
	uint32_t size; // bytes of the data area
	struct skb_slot *slot; // the allocation this lives in
	struct sk_buff *frag_list; // skbs whose data follows the frags
	skb_frag_t frags[MAX_SKB_FRAGS];
} skb_shared_info_t;

typedef struct sk_buff {
	union {
		struct {
			struct sk_buff *next; // queue linkage (owned by the queue)
			struct sk_buff *prev;
		};
		/* ... or the node of an ordered tree (TCP's out-of-order
		 * queue): an skb is on one queue or one tree at a time. */
		struct rb_node rbnode;
#ifdef KERNEL_KE_LIST_H
		/* ... or the same two links as a list_head (wireless
		 * drivers' private lists of frames).  Only where the list
		 * header is included (the wl/ compat layer includes it
		 * first); the union's size and layout do not change. */
		struct list_head list;
#endif
	};
	/* TCP's list of its segments in flight in the order they were (last)
	 * sent, beside the queue linkage (tcp_recovery.c: RACK walks it).
	 * Owned by TCP while the skb is on its retransmit queue; NULL on any
	 * other skb, never copied to a clone. */
	struct sk_buff *ts_next;
	struct sk_buff *ts_prev;
	volatile uint32_t refcount; // header references (skb_get/skb_put)
	uint32_t pool_sig; // header magic, catches stray pointers

	net_device_t *dev; // ingress / egress device
	uint8_t *head; // start of the data area
	uint8_t *data; // start of valid data
	uint8_t *tail; // end of valid data (data + len)
	uint8_t *end; // end of the data area

	uint32_t len; // bytes of the packet (linear part + data_len)
	uint32_t data_len; // of those, in page fragments and the frag_list
	uint32_t truesize; // memory charged for this skb (header + area
		// + the fragments' buffers)
	uint16_t protocol; // ETH_P_* of the payload (host order)
	uint16_t mac_header; // offsets from head, SKB_HDR_UNSET if unknown
	uint16_t network_header;
	uint16_t transport_header;

	uint8_t ip_summed; // CHECKSUM_*
	uint8_t pkt_type; // PACKET_*
	uint8_t cloned; // the data is (or was) shared with another header
	uint8_t hdr_dynamic; // header from slab, not the static pools
	uint16_t csum_start; // CHECKSUM_PARTIAL: offset from head
	uint16_t csum_offset; // ... and of the checksum field from there
	/* This header uses the payload only (counted in the high half of
	 * dataref): it never touches the headroom (skb_header_release). */
	uint8_t nohdr;
	/* truesize includes the slot the linear part is in (an skb that
	 * owns its slot) rather than the header alone (a clone). */
	uint8_t head_charged;
	uint8_t _pad8[2];
	uint32_t csum; // CHECKSUM_COMPLETE sum
	uint32_t hash; // flow hash (0: not computed)

	uint64_t tstamp_ns; // receive / send time (monotonic ns), 0 = unset

	// Legacy layer-3 metadata (receive side), filled as the skb travels.
	uint32_t src_ip; // host order
	uint32_t dst_ip; // host order
	uint8_t ip_proto;
	uint8_t rx_ttl;
	/* Transmit queue of a multi-queue device (the Wi-Fi drivers' AC
	 * queues); 0 for single-queue devices. */
	uint16_t queue_mapping;
	/* Packet priority (802.1d user priority 0..7 for Wi-Fi QoS, set
	 * by the wireless stack from the DSCP); 0 = best effort. */
	uint32_t priority;

	skb_shared_info_t *shinfo; // the data area's shared state
	/* The slot this header is embedded in, once its data moved to
	 * another slot (skb_expand_head_inplace): the header's memory keeps
	 * that slot (shinfo->slotref) until the header is released; the
	 * old data itself goes when its last user does.  NULL otherwise. */
	struct skb_slot *hdr_home;

	/* Called once when the header is released (before the data is), with
	 * the skb still intact: the hook for socket memory accounting.  May
	 * run in any context the skb is freed in (also hard IRQ). */
	void (*destructor)(struct sk_buff *skb);
	void *sk; // owner for the destructor

	/* Private scratch of the current owner (8-aligned). */
	uint8_t cb[SKB_CB_SIZE] __attribute__((aligned(8)));
} sk_buff_t;

/* One data allocation: the embedded header, the shared info and the area. */
typedef struct skb_slot {
	sk_buff_t skb;
	skb_shared_info_t sh;
	struct skb_slot *free_next; // free-list linkage
	uint64_t _align;
	uint8_t data[];
} skb_slot_t;

#define SKB_HDR_MAGIC 0x534B4248u // 'SKBH', live header
#define SKB_HDR_DEAD 0x534B4244u // 'SKBD', released header

// ---- lifecycle ----

void skb_pool_init(void);
uint64_t skb_get_alloc_failures(void);

// Allocate an skb whose data area holds at least `min_payload` bytes after
// SKB_HEADROOM bytes of headroom.  Returns NULL when no memory is left (the
// static pool, the reserve and -- with interrupts enabled -- the slab are
// exhausted, or the dynamic limit is reached) or the request exceeds
// SKB_MAX_ALLOC.  The skb has one reference, len 0, no dev.  Any context.
sk_buff_t *skb_alloc(uint32_t min_payload);

// The same with the headroom chosen by the caller.
sk_buff_t *skb_alloc_headroom(uint32_t headroom, uint32_t min_payload);

// An skb in the smallest class that holds `headroom' + `min_payload'
// bytes: small, one of the fitted classes, or jumbo.  A fitted slot comes
// from its class's reserve or -- interrupts enabled only -- the slab; NULL
// when there is none (the caller keeps what it has: this never takes a
// larger class instead).  Any context.
sk_buff_t *skb_alloc_fit(uint32_t headroom, uint32_t min_payload);

// A private copy of `skb' (headroom, data, header fields) in a buffer of
// the class skb_alloc_fit() picks for it -- only when that buffer costs
// less memory than the skb's own; NULL otherwise (or without memory).
sk_buff_t *skb_copy_fit(const sk_buff_t *skb);

// Take an extra reference on this header.
static inline sk_buff_t *skb_get(sk_buff_t *skb)
{
	if (skb)
		__atomic_fetch_add(&skb->refcount, 1, __ATOMIC_ACQ_REL);
	return skb;
}

// Drop a reference.  At zero the destructor runs, the header is released
// and the data area goes back to its pool once no other header uses it.
// NULL is ignored.  Any context.
void skb_put(sk_buff_t *skb);

static inline void skb_free(sk_buff_t *skb)
{
	skb_put(skb);
}

// A new header sharing this skb's data -- linear part, page fragments and
// frag_list -- (refcount 1, cloned; never payload-only).  NULL when no
// header is available.  The data must be treated as read-only by both.
sk_buff_t *skb_clone(sk_buff_t *skb);

// A private copy with ALL the packet's bytes in its linear part (same
// headroom), header fields copied.  NULL on no memory, or when the packet
// does not fit one slot.
sk_buff_t *skb_copy(const sk_buff_t *skb);

// The same with at least `headroom` in front and `tailroom` behind.
sk_buff_t *skb_copy_expand(const sk_buff_t *skb, uint32_t headroom,
			   uint32_t tailroom);

// A new skb with a private copy of the header fields and the LINEAR part;
// the page fragments and the frag_list are shared with `skb' (a page use
// and an skb hold taken for each).  NULL on no memory.
sk_buff_t *pskb_copy(sk_buff_t *skb);

// Give this skb -- the same header, so every pointer to it stays valid --
// a private linear part with at least `headroom' bytes in front of the
// data and `tailroom' behind it.  The linear part moves into a new slot
// when the room is missing or the data is shared with a clone (the clones
// keep the old data); the page fragments and the frag_list are then
// shared by both (page uses / skb holds taken).  The header is no
// longer payload-only afterwards.  0, or -ENOMEM with the skb unchanged.
// Any context the allocation is allowed in (see skb_alloc()).
int skb_expand_head_inplace(sk_buff_t *skb, uint32_t headroom,
			    uint32_t tailroom);

// The same, with `nhead' / `ntail' bytes MORE than the skb has now; the
// data is private afterwards (a cloned skb is always moved).
int pskb_expand_head(sk_buff_t *skb, uint32_t nhead, uint32_t ntail);

// Make the skb private: returns it unchanged when its data is not shared,
// otherwise a copy (and the original skb is released).  NULL
// when the copy failed -- the original's reference is dropped then too.
sk_buff_t *skb_unshare(sk_buff_t *skb);

// A NEW skb with the same packet and at least `headroom' bytes of private
// headroom: the linear part copied, the fragments and frag_list shared.
// The original is not touched (the caller still holds it).  NULL on no
// memory.  (In place: skb_cow_head.)
sk_buff_t *skb_realloc_headroom(sk_buff_t *skb, uint32_t headroom);

static inline int skb_cloned(const sk_buff_t *skb)
{
	return skb->cloned &&
	       (__atomic_load_n(&skb->shinfo->dataref, __ATOMIC_ACQUIRE) &
		SKB_DATAREF_MASK) != 1;
}

/* 1 when another header may use this skb's headroom and headers: the
 * data is shared with a header that is not payload-only. */
static inline int skb_header_cloned(const sk_buff_t *skb)
{
	uint32_t d;

	if (!skb->cloned)
		return 0;
	d = __atomic_load_n(&skb->shinfo->dataref, __ATOMIC_ACQUIRE);
	d = (d & SKB_DATAREF_MASK) - (d >> SKB_DATAREF_SHIFT);
	return d != 1;
}

/* Mark this header payload-only: it will never touch the headroom again,
 * so a clone of it may push its headers there without a copy.  For an skb
 * that is not shared yet (TCP, when it queues a buffer for sending). */
static inline void __skb_header_release(sk_buff_t *skb)
{
	skb->nohdr = 1;
	__atomic_store_n(&skb->shinfo->dataref, 1u + (1u << SKB_DATAREF_SHIFT),
			 __ATOMIC_RELEASE);
}

/* The same for an skb whose data may be shared already. */
static inline void skb_header_release(sk_buff_t *skb)
{
	BUG_ON(skb->nohdr);
	skb->nohdr = 1;
	__atomic_fetch_add(&skb->shinfo->dataref, 1u << SKB_DATAREF_SHIFT,
			   __ATOMIC_ACQ_REL);
}

static inline int skb_shared(const sk_buff_t *skb)
{
	return __atomic_load_n(&skb->refcount, __ATOMIC_ACQUIRE) > 1;
}

// Before writing headers into the headroom: ensure `headroom' bytes of it
// that no other header uses (it moves the linear part, in place, when the
// room is short or the headroom is shared: skb_header_cloned).  0, or
// -ENOMEM with the skb unchanged.
int skb_cow_head(sk_buff_t *skb, uint32_t headroom);

// The same before writing into the linear DATA as well: the linear part
// moves when the data is shared at all (skb_cloned).
int skb_cow(sk_buff_t *skb, uint32_t headroom);

// ---- pointer manipulation (bounds are checked; violations BUG) ----

static inline uint32_t skb_headroom(const sk_buff_t *skb)
{
	return (uint32_t)(skb->data - skb->head);
}

// Bytes in the linear part (the rest is in fragments / the frag_list).
static inline uint32_t skb_headlen(const sk_buff_t *skb)
{
	return skb->len - skb->data_len;
}

static inline int skb_is_nonlinear(const sk_buff_t *skb)
{
	return skb->data_len != 0;
}

static inline skb_shared_info_t *skb_shinfo(const sk_buff_t *skb)
{
	return skb->shinfo;
}

static inline int skb_has_frag_list(const sk_buff_t *skb)
{
	return skb->shinfo->frag_list != NULL;
}

// Walk the frag_list.
#define skb_walk_frags(skb, iter) \
	for ((iter) = skb_shinfo(skb)->frag_list; (iter); (iter) = (iter)->next)

// Room behind the data: none on a non-linear skb (its data continues in
// the fragments, not in the slot).
static inline uint32_t skb_tailroom(const sk_buff_t *skb)
{
	return skb_is_nonlinear(skb) ? 0 : (uint32_t)(skb->end - skb->tail);
}

// Room behind the linear part whatever follows it.
static inline uint32_t skb_availroom(const sk_buff_t *skb)
{
	return (uint32_t)(skb->end - skb->tail);
}

// Reserve headroom by advancing data and tail.  Only on an empty skb.
static inline void skb_reserve(sk_buff_t *skb, uint32_t n)
{
	BUG_ON(skb->len != 0 || n > skb_tailroom(skb));
	skb->data += n;
	skb->tail += n;
}

// Append n bytes at the tail of a linear skb; returns a pointer to the
// new region.
static inline uint8_t *skb_append(sk_buff_t *skb, uint32_t n)
{
	uint8_t *p = skb->tail;

	BUG_ON(skb_is_nonlinear(skb));
	BUG_ON(n > skb_tailroom(skb));
	skb->tail += n;
	skb->len += n;
	return p;
}

// Prepend n bytes (move data back into the headroom); returns the new data.
static inline uint8_t *skb_push(sk_buff_t *skb, uint32_t n)
{
	BUG_ON(n > skb_headroom(skb));
	skb->data -= n;
	skb->len += n;
	return skb->data;
}

// Older name of skb_push().
static inline uint8_t *skb_prepend(sk_buff_t *skb, uint32_t n)
{
	return skb_push(skb, n);
}

// Remove n bytes from the front of the linear part; returns the new data
// pointer, or NULL (and changes nothing) when the skb is shorter than n.
// Pulling beyond the linear part is a bug: pskb_pull() does that.
static inline uint8_t *skb_pull(sk_buff_t *skb, uint32_t n)
{
	if (n > skb->len)
		return NULL;
	BUG_ON(n > skb_headlen(skb));
	skb->data += n;
	skb->len -= n;
	return skb->data;
}

// Cut a linear skb to `len` bytes (no-op when it is not longer).  A
// non-linear skb is cut with pskb_trim() (WARN and no-op here).
static inline void skb_trim(sk_buff_t *skb, uint32_t len)
{
	if (skb->len > len) {
		if (WARN_ON_ONCE(skb_is_nonlinear(skb)))
			return;
		skb->len = len;
		skb->tail = skb->data + len;
	}
}

// ---- page fragments ----

static inline struct page *skb_frag_page(const skb_frag_t *frag)
{
	return frag->page;
}

static inline uint32_t skb_frag_off(const skb_frag_t *frag)
{
	return frag->offset;
}

static inline uint32_t skb_frag_size(const skb_frag_t *frag)
{
	return frag->size;
}

static inline void skb_frag_size_set(skb_frag_t *frag, uint32_t size)
{
	frag->size = size;
}

static inline void skb_frag_size_add(skb_frag_t *frag, int delta)
{
	frag->size += (uint32_t)delta;
}

static inline void skb_frag_size_sub(skb_frag_t *frag, int delta)
{
	frag->size -= (uint32_t)delta;
}

static inline void skb_frag_off_set(skb_frag_t *frag, uint32_t offset)
{
	frag->offset = offset;
}

static inline void skb_frag_off_add(skb_frag_t *frag, int delta)
{
	frag->offset += (uint32_t)delta;
}

// The fragment's first byte (a page block is named by its direct-map
// address).
static inline void *skb_frag_address(const skb_frag_t *frag)
{
	return (uint8_t *)frag->page + frag->offset;
}

static inline void skb_frag_fill_page_desc(skb_frag_t *frag,
					   struct page *page, uint32_t off,
					   uint32_t size)
{
	frag->page = page;
	frag->offset = off;
	frag->size = size;
}

// Take / drop the page use a fragment holds (kernel/mm/page_use.h).
void __skb_frag_ref(skb_frag_t *frag);
void __skb_frag_unref(skb_frag_t *frag);

static inline void skb_frag_ref(sk_buff_t *skb, int f)
{
	__skb_frag_ref(&skb->shinfo->frags[f]);
}

static inline void skb_frag_unref(sk_buff_t *skb, int f)
{
	__skb_frag_unref(&skb->shinfo->frags[f]);
}

// Set fragment i (the caller's page use goes to the skb; nr_frags and the
// lengths are the caller's business).
static inline void __skb_fill_page_desc(sk_buff_t *skb, int i,
					struct page *page, uint32_t off,
					uint32_t size)
{
	skb_frag_fill_page_desc(&skb->shinfo->frags[i], page, off, size);
}

// The same, and fragment i is the last one.
static inline void skb_fill_page_desc(sk_buff_t *skb, int i,
				      struct page *page, uint32_t off,
				      uint32_t size)
{
	__skb_fill_page_desc(skb, i, page, off, size);
	skb->shinfo->nr_frags = (uint8_t)(i + 1);
}

// The linear part and the page fragments (not the frag_list).
static inline uint32_t skb_pagelen(const sk_buff_t *skb)
{
	const skb_shared_info_t *sh = skb->shinfo;
	uint32_t len = 0;

	for (int i = (int)sh->nr_frags - 1; i >= 0; i--)
		len += sh->frags[i].size;
	return len + skb_headlen(skb);
}

// A received page fragment as fragment i: `size' bytes at `off' of
// `page', whose use (taken by the caller) the skb now holds; `truesize'
// is the memory charged for it.  Any context.
void skb_add_rx_frag(sk_buff_t *skb, int i, struct page *page, int off,
		     int size, uint32_t truesize);

// Fragment i grew by `size' bytes (the driver received more into the same
// buffer).
static inline void skb_coalesce_rx_frag(sk_buff_t *skb, int i, int size,
					uint32_t truesize)
{
	skb_frag_size_add(&skb->shinfo->frags[i], size);
	skb->len += (uint32_t)size;
	skb->data_len += (uint32_t)size;
	skb->truesize += truesize;
}

// ---- pulling, trimming, linearizing ----

// Make `delta' more bytes of the non-linear data linear (they move to the
// tail of the linear part, which is reallocated when it lacks the room or
// is shared).  The new tail, or NULL on no memory (or when the skb holds
// fewer bytes) with the skb unchanged.
uint8_t *__pskb_pull_tail(sk_buff_t *skb, uint32_t delta);

// 1 when the first `len' bytes are (now) in the linear part, 0 when the
// skb is shorter or there was no memory.  Before reading any header.
static inline int pskb_may_pull(sk_buff_t *skb, uint32_t len)
{
	if (len <= skb_headlen(skb))
		return 1;
	if (len > skb->len)
		return 0;
	return __pskb_pull_tail(skb, len - skb_headlen(skb)) != NULL;
}

// skb_pull() that may reach into the non-linear part (it is made linear
// first).  The new data pointer, NULL when too short or no memory.
static inline uint8_t *pskb_pull(sk_buff_t *skb, uint32_t len)
{
	if (len > skb->len)
		return NULL;
	if (len > skb_headlen(skb) &&
	    !__pskb_pull_tail(skb, len - skb_headlen(skb)))
		return NULL;
	skb->len -= len;
	skb->data += len;
	return skb->data;
}

// Cut a non-linear skb to `len' bytes: fragments beyond it dropped, the
// frag_list trimmed (a shared member replaced by a clone of it); an skb
// whose data is shared gets a private linear part first.  0 or -ENOMEM.
int ___pskb_trim(sk_buff_t *skb, uint32_t len);

static inline int __pskb_trim(sk_buff_t *skb, uint32_t len)
{
	if (skb->data_len)
		return ___pskb_trim(skb, len);
	skb->len = len;
	skb->tail = skb->data + len;
	return 0;
}

// Cut the skb to `len' bytes when it is longer.  0 or -ENOMEM.
static inline int pskb_trim(sk_buff_t *skb, uint32_t len)
{
	return len < skb->len ? __pskb_trim(skb, len) : 0;
}

// Make the whole packet linear.  0 or -ENOMEM (skb unchanged).
int __skb_linearize(sk_buff_t *skb);

static inline int skb_linearize(sk_buff_t *skb)
{
	return skb_is_nonlinear(skb) ? __skb_linearize(skb) : 0;
}

// Linear and private (writable).  0 or -ENOMEM.
static inline int skb_linearize_cow(sk_buff_t *skb)
{
	return skb_is_nonlinear(skb) || skb_cloned(skb) ?
		       __skb_linearize(skb) :
		       0;
}

// Header offsets (relative to head, so they survive push/pull).
static inline void skb_reset_mac_header(sk_buff_t *skb)
{
	skb->mac_header = (uint16_t)(skb->data - skb->head);
}

static inline void skb_reset_network_header(sk_buff_t *skb)
{
	skb->network_header = (uint16_t)(skb->data - skb->head);
}

static inline void skb_reset_transport_header(sk_buff_t *skb)
{
	skb->transport_header = (uint16_t)(skb->data - skb->head);
}

static inline void skb_set_network_header(sk_buff_t *skb, int off)
{
	skb->network_header = (uint16_t)(skb->data - skb->head + off);
}

static inline void skb_set_transport_header(sk_buff_t *skb, int off)
{
	skb->transport_header = (uint16_t)(skb->data - skb->head + off);
}

static inline uint8_t *skb_mac_header(const sk_buff_t *skb)
{
	return skb->head + skb->mac_header;
}

static inline uint8_t *skb_network_header(const sk_buff_t *skb)
{
	return skb->head + skb->network_header;
}

static inline uint8_t *skb_transport_header(const sk_buff_t *skb)
{
	return skb->head + skb->transport_header;
}

static inline int skb_network_offset(const sk_buff_t *skb)
{
	return (int)(skb_network_header(skb) - skb->data);
}

// ---- reading and writing anywhere in the packet ----

// Copy `len` bytes from offset `off` of the packet (linear part,
// fragments, frag_list) into `to`.  0, or -EFAULT when the range is
// outside the packet.
int skb_copy_bits(const sk_buff_t *skb, uint32_t off, void *to, uint32_t len);

// Copy `len` bytes from `from` into the packet at offset `off` (the
// caller makes the data private first).  0 or -EFAULT.
int skb_store_bits(sk_buff_t *skb, uint32_t off, const void *from,
		   uint32_t len);

// `len' bytes at `off': a pointer into the linear part when they are
// there, else a copy in `buffer' (which must hold len bytes) and `buffer'.
// NULL when the range is outside the packet.
static inline void *skb_header_pointer(const sk_buff_t *skb, int off, int len,
				       void *buffer)
{
	if (off < 0 || len < 0)
		return NULL;
	if ((uint32_t)off + (uint32_t)len <= skb_headlen(skb))
		return skb->data + off;
	if (skb_copy_bits(skb, (uint32_t)off, buffer, (uint32_t)len) < 0)
		return NULL;
	return buffer;
}

// ---- checksums (ones' complement, RFC 1071) ----

// Running 32-bit sum of `len` bytes added to `sum` (not folded).
uint32_t csum_partial(const void *buf, uint32_t len, uint32_t sum);

static inline uint16_t csum_fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xFFFF) + (sum >> 16);
	return (uint16_t)~sum;
}

// The IPv4 pseudo header (addresses and protocol in host order, len in
// host order) added to `sum`, not folded.  Byte order of the result is the
// one of the summed packet bytes (network order on little-endian loads).
uint32_t csum_tcpudp_nofold(uint32_t saddr, uint32_t daddr, uint16_t len,
			    uint8_t proto, uint32_t sum);

// Add `sum2', the sum of a block starting `off' bytes into the summed
// range, to `sum' (an odd offset swaps the block's bytes).
static inline uint32_t csum_block_add(uint32_t sum, uint32_t sum2,
				      uint32_t off)
{
	uint64_t acc;

	if (off & 1)
		sum2 = (sum2 >> 8) | (sum2 << 24);
	acc = (uint64_t)sum + sum2;
	return (uint32_t)((acc & 0xFFFFFFFFu) + (acc >> 32));
}

// Checksum over the packet from `off` for `len` bytes (linear part,
// fragments, frag_list; any offset), added to `sum`.  A range outside the
// packet sums nothing (WARN).
uint32_t skb_checksum(const sk_buff_t *skb, uint32_t off, uint32_t len,
		      uint32_t sum);

// Finish a CHECKSUM_PARTIAL checksum in software: the sum from csum_start
// to the end, folded, stored at csum_start + csum_offset (the data made
// private first); ip_summed becomes CHECKSUM_NONE.  0, -EINVAL (offsets
// outside the packet) or -ENOMEM.
int skb_checksum_help(sk_buff_t *skb);

// Copy `len' bytes from `off' into `to' and return their checksum.
uint32_t skb_copy_and_csum_bits(const sk_buff_t *skb, uint32_t off,
				void *to, uint32_t len);

// ---- statistics and memory accounting ----

typedef struct skb_mem_stats {
	uint64_t alloc[SKB_NR_CLS]; // successful allocations per class
	uint64_t alloc_dynamic; // ... of which from dynamic memory
	uint64_t promote; // small requests served from the jumbo class
	uint64_t fail; // allocation failures
	uint64_t clone; // clones made
	uint64_t clone_fail; // no header for a clone
	uint64_t copy; // skb_copy / unshare copies
	uint64_t expand; // linear parts moved (expand_head, cow, unclone)
	uint64_t pull_tail; // __pskb_pull_tail runs (header pulls)
	uint64_t linearize; // whole packets made linear
	uint32_t static_free[SKB_NR_CLS]; // free static slots
	uint32_t static_total[SKB_NR_CLS];
	uint32_t reserve[SKB_NR_CLS]; // dynamic slots on the reserve
	uint32_t dyn_slots[SKB_NR_CLS]; // dynamic slots in existence
	uint64_t dyn_bytes; // dynamic memory in existence (slots)
	uint64_t dyn_limit; // cap of dyn_bytes
	uint64_t inuse_bytes; // truesize of every live skb
	uint64_t refill_runs; // housekeeping refills that allocated
	uint64_t trim_frees; // dynamic slots given back to the slab
} skb_mem_stats_t;

void skb_get_mem_stats(skb_mem_stats_t *out);

// Refill the dynamic reserve and trim excess dynamic memory.  Process
// context with interrupts enabled and no spinlock held (the network
// housekeeping softirq).  Returns 1 when it would like to run again soon.
int skb_reserve_maintain(void);

// 1 when the reserve is below its low-water mark (a refill is due).
int skb_reserve_low(void);

// ---- queues ----

/* A doubly linked FIFO of skbs with its own lock.  The locked calls take
 * the lock with interrupts disabled and are usable from any context; the
 * __ variants expect the caller to hold q->lock (or to own the queue
 * exclusively).  A queued skb belongs to the queue: its next/prev are the
 * queue's. */
typedef struct skb_queue {
	sk_buff_t *head;
	sk_buff_t *tail;
	uint32_t len; // skbs on the queue
	uint32_t _pad;
	spinlock_t lock;
} skb_queue_t;

void skb_queue_init(skb_queue_t *q, const char *name);
// Same, under the name other stacks use.
static inline void skb_queue_head_init(skb_queue_t *q)
{
	skb_queue_init(q, "skb_queue");
}

static inline uint32_t skb_queue_len(const skb_queue_t *q)
{
	return __atomic_load_n(&q->len, __ATOMIC_ACQUIRE);
}

static inline int skb_queue_empty(const skb_queue_t *q)
{
	return skb_queue_len(q) == 0;
}

void __skb_queue_tail(skb_queue_t *q, sk_buff_t *skb);
void __skb_queue_head(skb_queue_t *q, sk_buff_t *skb);
sk_buff_t *__skb_dequeue(skb_queue_t *q);
sk_buff_t *__skb_dequeue_tail(skb_queue_t *q);
void __skb_unlink(sk_buff_t *skb, skb_queue_t *q);

static inline sk_buff_t *skb_peek(const skb_queue_t *q)
{
	return q->head;
}

static inline sk_buff_t *skb_peek_tail(const skb_queue_t *q)
{
	return q->tail;
}

void skb_queue_tail(skb_queue_t *q, sk_buff_t *skb); // enqueue at the tail
void skb_queue_head(skb_queue_t *q, sk_buff_t *skb); // enqueue at the head
sk_buff_t *skb_dequeue(skb_queue_t *q); // pop the head, NULL if empty
sk_buff_t *skb_dequeue_tail(skb_queue_t *q); // pop the tail
void skb_unlink(sk_buff_t *skb, skb_queue_t *q);
// Move every skb of `from` to the tail of `to` (from becomes empty).  Both
// locks are taken, `from` first: callers must use one consistent order.
void skb_queue_splice_tail_init(skb_queue_t *from, skb_queue_t *to);
// Move the whole queue onto a private list head (returned, NULL-terminated
// through ->next), leaving it empty.  For draining outside the lock.
sk_buff_t *skb_queue_take_all(skb_queue_t *q, uint32_t *count);
// Free every skb on the queue (outside the lock).
void skb_queue_purge(skb_queue_t *q);

#endif // LIKEOS_SKB_H
