// LikeOS — sk_buff allocation, sharing, queues and checksums
//
// See kernel/net/skb.h for the layout, the memory model and the ownership
// rules.
//
// Pools
// -----
// Per general size class (small, jumbo):
//   static free list   slots carved out of a static array at boot; the
//                      fast path, usable in any context;
//   reserve            dynamic (slab) slots that are allocated and free,
//                      ready to be handed out in any context;
//   dynamic in use     dynamic slots handed out.
// A released dynamic slot goes back onto the reserve, never to the slab
// allocator directly; skb_reserve_maintain() (housekeeping softirq) tops
// the reserve up while the static pool is under pressure and gives memory
// back once the pressure is gone.  Clone headers have the same two-level
// scheme (a static header pool plus slab headers parked on a free list).
// The fitted classes (skb_alloc_fit) are dynamic only: a slot comes from
// the reserve of released ones or from the slab, and the reserve is given
// back once the class has gone unused for SKB_RELAX_MS.
//
// Locks: one per class (static free list and reserve), one for the clone
// headers.  All are leaves, taken with interrupts disabled, held for a few
// pointer swings.
//
// Non-linear data: a slot's shared info carries the page fragments and the
// frag_list of its data.  They are released with the data (data_release:
// when the last header using the data is gone), never with a header:
// clones share them.  Moving the linear part (expand_head) gives the new
// slot its own page uses and frag_list holds, and the old data drops
// its own when its last user goes.
//
// A slot lives while its data is in use or its embedded header is (a
// header whose data moved to another slot still lives in this one):
// shinfo->slotref counts those two, the data's last user and the moved
// header's last put each drop one, and the slot goes back to its pool at
// zero.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/skb.h>
#include <kernel/io/console.h>
#include <kernel/ke/sched.h>
#include <kernel/mm/slab.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/page_use.h>
#include <kernel/ke/timer.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h> // ENOMEM

/* Static pool sizing: every packet in flight through the stack -- NIC RX
 * waiting in the backlog, a transmit queue, an ARP-pending queue -- holds
 * one slot.  A single sock_send() can emit min(cwnd, TCP_MAX_INFLIGHT)
 * segments in one burst, so a handful of concurrent connections need well
 * over 512 small slots.  2048 small (~3.6 MB) + 128 jumbo (~8.4 MB) is the
 * static part; the dynamic part grows beyond it on demand. */
#define SKB_SMALL_COUNT 2048
#define SKB_JUMBO_COUNT 128
#define SKB_CLONE_HDRS 1024

/* Dynamic memory: at most this much slab memory for packet buffers --
 * 3/16 of the free memory at boot (twice TCP's hard limit, tcp.h), at
 * least SKB_DYN_LIMIT_MIN.  Set once by skb_pool_init(). */
#define SKB_DYN_LIMIT_MIN (64ULL << 20)
static uint64_t skb_dyn_limit = SKB_DYN_LIMIT_MIN;

/* Reserve policy per class: a refill is due when the static free list has
 * fewer than `low' slots; it tops the reserve up to `target'; slots beyond
 * `high' on the reserve are given back at once, and the whole reserve once
 * the static pool has been above `relax' for SKB_RELAX_TICKS_MS.  The
 * fitted classes are never topped up (low and target 0); `high' keeps at
 * most about half a megabyte of released slots per class. */
static const uint32_t res_low[SKB_NR_CLS] = { 256, 16, 0, 0, 0, 0, 0, 0, 0 };
static const uint32_t res_target[SKB_NR_CLS] = { 256, 8, 0, 0, 0, 0, 0, 0, 0 };
static const uint32_t res_high[SKB_NR_CLS] = { 1024, 32, 128, 64, 40,
					       32,   20, 16, 10 };
static const uint32_t res_relax[SKB_NR_CLS] = { 1024, 64, 0, 0, 0, 0, 0, 0, 0 };
#define SKB_RELAX_MS 10000

#define SLOT_BYTES(sz) ((sizeof(skb_slot_t) + (sz) + 63) & ~(size_t)63)
/* A fitted class's data area: what is left of `pages' pages after the
 * slab's large-allocation header and the slot header, so that the whole
 * slot (SLOT_BYTES, a multiple of 64 here) fills the pages without
 * spilling into one more. */
#define FIT_DATA(pages)                                                  \
	((uint32_t)((((pages) * PAGE_SIZE - sizeof(large_alloc_header_t)) & \
		     ~(size_t)63) -                                         \
		    sizeof(skb_slot_t)))

static const uint32_t cls_size[SKB_NR_CLS] = {
	SKB_SMALL_DATA, SKB_JUMBO_DATA, FIT_DATA(1), FIT_DATA(2),
	FIT_DATA(3),	FIT_DATA(4),	FIT_DATA(6), FIT_DATA(8),
	FIT_DATA(12),
};
static const uint32_t cls_count[SKB_NR_CLS] = { SKB_SMALL_COUNT,
						SKB_JUMBO_COUNT };
static const char *const cls_name[SKB_NR_CLS] = {
	"skb_small", "skb_jumbo", "skb_fit1",  "skb_fit2", "skb_fit3",
	"skb_fit4",  "skb_fit6",  "skb_fit8", "skb_fit12",
};
BUILD_BUG_ON(SKB_NR_CLS != 9);
BUILD_BUG_ON(FIT_DATA(1) <= SKB_SMALL_DATA);
BUILD_BUG_ON(FIT_DATA(12) >= SKB_JUMBO_DATA);

static uint8_t small_mem[SKB_SMALL_COUNT * SLOT_BYTES(SKB_SMALL_DATA)]
	__attribute__((aligned(64)));
static uint8_t jumbo_mem[SKB_JUMBO_COUNT * SLOT_BYTES(SKB_JUMBO_DATA)]
	__attribute__((aligned(64)));
static sk_buff_t clone_hdrs[SKB_CLONE_HDRS];

struct skb_class {
	spinlock_t lock;
	skb_slot_t *static_free; // static slots
	skb_slot_t *reserve; // free dynamic slots
	uint32_t nstatic_free;
	uint32_t nreserve;
	uint32_t ndyn; // dynamic slots in existence (reserve + in use)
	uint32_t _pad;
	uint8_t *mem_lo, *mem_hi; // the static array
};

static struct skb_class classes[SKB_NR_CLS];

static spinlock_t hdr_lock = SPINLOCK_INIT("skb_hdr");
static sk_buff_t *hdr_free; // free clone headers (static and dynamic)
static uint32_t hdr_nfree;
static uint32_t hdr_ndyn; // dynamic clone headers in existence
static volatile int skb_pool_ready;

static volatile uint64_t st_alloc[SKB_NR_CLS];
static volatile uint64_t st_alloc_dyn;
static volatile uint64_t st_promote;
static volatile uint64_t st_fail;
static volatile uint64_t st_clone;
static volatile uint64_t st_clone_fail;
static volatile uint64_t st_copy;
static volatile uint64_t st_expand;
static volatile uint64_t st_pull_tail;
static volatile uint64_t st_linearize;
static volatile uint64_t st_dyn_bytes;
static volatile uint64_t st_inuse_bytes;
static volatile uint64_t st_refill_runs;
static volatile uint64_t st_trim_frees;
static volatile uint64_t relax_since[SKB_NR_CLS]; // tick pressure ended
static volatile uint64_t fit_last_use[SKB_NR_CLS]; // tick a fitted slot went out
static volatile int refill_kicked;

void net_housekeeping_kick(void); // net.c

static inline void stat_add(volatile uint64_t *c, uint64_t v)
{
	__atomic_fetch_add(c, v, __ATOMIC_RELAXED);
}

static inline void stat_sub(volatile uint64_t *c, uint64_t v)
{
	__atomic_fetch_sub(c, v, __ATOMIC_RELAXED);
}

uint64_t skb_get_alloc_failures(void)
{
	return __atomic_load_n(&st_fail, __ATOMIC_RELAXED);
}

static size_t slot_bytes(int cls)
{
	return SLOT_BYTES(cls_size[cls]);
}

void skb_pool_init(void)
{
	uint64_t dyn = mm_get_free_pages() * PAGE_SIZE / 16 * 3;

	skb_dyn_limit = dyn > SKB_DYN_LIMIT_MIN ? dyn : SKB_DYN_LIMIT_MIN;
	for (int c = 0; c < SKB_NR_CLS; c++) {
		struct skb_class *k = &classes[c];
		uint8_t *mem = c == SKB_CLS_SMALL ? small_mem :
			       c == SKB_CLS_JUMBO ? jumbo_mem :
						    NULL; // fitted: no static pool
		size_t sb = slot_bytes(c);

		spinlock_init(&k->lock, cls_name[c]);
		k->static_free = NULL;
		k->reserve = NULL;
		k->nstatic_free = 0;
		k->nreserve = 0;
		k->ndyn = 0;
		k->mem_lo = mem;
		k->mem_hi = mem ? mem + sb * cls_count[c] : NULL;
		for (int i = (int)cls_count[c] - 1; i >= 0; i--) {
			skb_slot_t *s = (skb_slot_t *)(mem + sb * (size_t)i);

			s->skb.pool_sig = SKB_HDR_DEAD;
			s->sh.cls = (uint8_t)c;
			s->sh.dynamic = 0;
			s->sh.size = cls_size[c];
			s->sh.slot = s;
			s->free_next = k->static_free;
			k->static_free = s;
			k->nstatic_free++;
		}
	}
	hdr_free = NULL;
	hdr_nfree = 0;
	for (int i = SKB_CLONE_HDRS - 1; i >= 0; i--) {
		clone_hdrs[i].pool_sig = SKB_HDR_DEAD;
		clone_hdrs[i].hdr_dynamic = 0;
		clone_hdrs[i].next = hdr_free;
		hdr_free = &clone_hdrs[i];
		hdr_nfree++;
	}
	skb_pool_ready = 1;
	kprintf("skb: pool ready (%u small, %u jumbo, %u clone headers)\n",
		(unsigned)SKB_SMALL_COUNT, (unsigned)SKB_JUMBO_COUNT,
		(unsigned)SKB_CLONE_HDRS);
}

// ---- slots ----

static skb_slot_t *slot_take(int cls, int *dynamic)
{
	struct skb_class *k = &classes[cls];
	skb_slot_t *s;
	uint64_t f;

	spin_lock_irqsave(&k->lock, &f);
	s = k->static_free;
	if (s) {
		k->static_free = s->free_next;
		k->nstatic_free--;
		*dynamic = 0;
	} else if ((s = k->reserve) != NULL) {
		k->reserve = s->free_next;
		k->nreserve--;
		*dynamic = 1;
	}
	spin_unlock_irqrestore(&k->lock, f);
	return s;
}

/* A new dynamic slot from the slab.  Only with interrupts enabled. */
static skb_slot_t *slot_new_dynamic(int cls)
{
	size_t sb = slot_bytes(cls);
	struct skb_class *k = &classes[cls];
	skb_slot_t *s;
	uint64_t f;

	if (irqs_disabled())
		return NULL;
	if (__atomic_load_n(&st_dyn_bytes, __ATOMIC_RELAXED) + sb >
	    skb_dyn_limit)
		return NULL;
	s = slab_alloc(sb);
	if (!s)
		return NULL;
	stat_add(&st_dyn_bytes, sb);
	s->skb.pool_sig = SKB_HDR_DEAD;
	s->sh.cls = (uint8_t)cls;
	s->sh.dynamic = 1;
	s->sh.size = cls_size[cls];
	s->sh.slot = s;
	s->free_next = NULL;
	spin_lock_irqsave(&k->lock, &f);
	k->ndyn++;
	spin_unlock_irqrestore(&k->lock, f);
	return s;
}

static void slot_release(skb_slot_t *s)
{
	int cls = s->sh.cls;
	struct skb_class *k;
	uint64_t f;

	BUG_ON(cls >= SKB_NR_CLS);
	k = &classes[cls];
	stat_sub(&st_inuse_bytes, slot_bytes(cls));
	s->skb.pool_sig = SKB_HDR_DEAD;
	spin_lock_irqsave(&k->lock, &f);
	if (s->sh.dynamic) {
		s->free_next = k->reserve;
		k->reserve = s;
		k->nreserve++;
	} else {
		WARN_ON((uint8_t *)s < k->mem_lo || (uint8_t *)s >= k->mem_hi);
		s->free_next = k->static_free;
		k->static_free = s;
		k->nstatic_free++;
	}
	spin_unlock_irqrestore(&k->lock, f);
}

int skb_reserve_low(void)
{
	for (int c = 0; c < SKB_NR_CLS; c++) {
		struct skb_class *k = &classes[c];

		if (__atomic_load_n(&k->nstatic_free, __ATOMIC_RELAXED) <
			    res_low[c] &&
		    __atomic_load_n(&k->nreserve, __ATOMIC_RELAXED) <
			    res_target[c])
			return 1;
	}
	return 0;
}

static void maybe_kick_refill(int cls)
{
	struct skb_class *k = &classes[cls];

	if (__atomic_load_n(&k->nstatic_free, __ATOMIC_RELAXED) >= res_low[cls])
		return;
	if (__atomic_load_n(&k->nreserve, __ATOMIC_RELAXED) >= res_target[cls])
		return;
	if (__atomic_exchange_n(&refill_kicked, 1, __ATOMIC_ACQ_REL))
		return;
	net_housekeeping_kick();
}

static void skb_init_header(sk_buff_t *skb, skb_shared_info_t *sh,
			    uint8_t *head, uint32_t headroom)
{
	uint8_t dyn = skb->hdr_dynamic;

	mm_memset(skb, 0, sizeof(*skb));
	skb->hdr_dynamic = dyn;
	skb->refcount = 1;
	skb->pool_sig = SKB_HDR_MAGIC;
	skb->head = head;
	skb->data = head + headroom;
	skb->tail = skb->data;
	skb->end = head + sh->size;
	skb->shinfo = sh;
	skb->mac_header = SKB_HDR_UNSET;
	skb->network_header = SKB_HDR_UNSET;
	skb->transport_header = SKB_HDR_UNSET;
}

/* The skb of a slot just taken from class s->sh.cls. */
static sk_buff_t *slot_to_skb(skb_slot_t *s, int dyn, uint32_t headroom)
{
	if (dyn)
		stat_add(&st_alloc_dyn, 1);
	stat_add(&st_alloc[s->sh.cls], 1);
	stat_add(&st_inuse_bytes, slot_bytes(s->sh.cls));
	s->sh.dataref = 1;
	s->sh.slotref = 1; // the data's
	s->sh.gso_segs = 0;
	s->sh.gso_size = 0;
	s->sh.gso_type = 0;
	s->sh.tx_flags = 0;
	s->sh.nr_frags = 0;
	s->sh.frag_list = NULL;
	s->skb.hdr_dynamic = 0;
	skb_init_header(&s->skb, &s->sh, s->data, headroom);
	s->skb.truesize = (uint32_t)slot_bytes(s->sh.cls);
	s->skb.head_charged = 1;
	return &s->skb;
}

sk_buff_t *skb_alloc_headroom(uint32_t headroom, uint32_t min_payload)
{
	skb_slot_t *s = NULL;
	int cls, dyn = 0;

	if (!skb_pool_ready)
		return NULL;
	if (headroom > SKB_JUMBO_DATA || min_payload > SKB_JUMBO_DATA ||
	    headroom + min_payload > SKB_JUMBO_DATA) {
		WARN_RATELIMIT(1, "skb_alloc: oversized request %u+%u (max %u)",
			       headroom, min_payload,
			       (unsigned)SKB_JUMBO_DATA);
		stat_add(&st_fail, 1);
		return NULL;
	}
	cls = headroom + min_payload <= SKB_SMALL_DATA ? SKB_CLS_SMALL :
							 SKB_CLS_JUMBO;
	s = slot_take(cls, &dyn);
	if (!s) {
		s = slot_new_dynamic(cls);
		dyn = s != NULL;
	}
	if (!s && cls == SKB_CLS_SMALL) {
		s = slot_take(SKB_CLS_JUMBO, &dyn);
		if (s)
			stat_add(&st_promote, 1);
	}
	if (!s) {
		stat_add(&st_fail, 1);
		maybe_kick_refill(cls);
		return NULL;
	}
	maybe_kick_refill(s->sh.cls);
	return slot_to_skb(s, dyn, headroom);
}

sk_buff_t *skb_alloc(uint32_t min_payload)
{
	return skb_alloc_headroom(SKB_HEADROOM, min_payload);
}

sk_buff_t *skb_alloc_fit(uint32_t headroom, uint32_t min_payload)
{
	uint64_t need = (uint64_t)headroom + min_payload;
	skb_slot_t *s;
	int cls, dyn = 0;

	if (!skb_pool_ready)
		return NULL;
	if (need <= SKB_SMALL_DATA || need > cls_size[SKB_NR_CLS - 1])
		return skb_alloc_headroom(headroom, min_payload);
	for (cls = SKB_CLS_FIT0; cls < SKB_NR_CLS - 1; cls++)
		if (need <= cls_size[cls])
			break;
	s = slot_take(cls, &dyn);
	if (!s) {
		s = slot_new_dynamic(cls);
		dyn = s != NULL;
	}
	if (!s)
		return NULL;
	__atomic_store_n(&fit_last_use[cls], timer_ticks() | 1,
			 __ATOMIC_RELAXED);
	return slot_to_skb(s, dyn, headroom);
}

// ---- clone headers ----

static sk_buff_t *hdr_take(void)
{
	sk_buff_t *h;
	uint64_t f;

	spin_lock_irqsave(&hdr_lock, &f);
	h = hdr_free;
	if (h) {
		hdr_free = h->next;
		hdr_nfree--;
	}
	spin_unlock_irqrestore(&hdr_lock, f);
	if (h || irqs_disabled())
		return h;
	h = slab_alloc(sizeof(*h));
	if (!h)
		return NULL;
	mm_memset(h, 0, sizeof(*h));
	h->hdr_dynamic = 1;
	spin_lock_irqsave(&hdr_lock, &f);
	hdr_ndyn++;
	spin_unlock_irqrestore(&hdr_lock, f);
	return h;
}

static void hdr_release(sk_buff_t *h)
{
	uint64_t f;

	h->pool_sig = SKB_HDR_DEAD;
	spin_lock_irqsave(&hdr_lock, &f);
	h->next = hdr_free;
	hdr_free = h;
	hdr_nfree++;
	spin_unlock_irqrestore(&hdr_lock, f);
}

static inline int skb_hdr_embedded(const sk_buff_t *skb)
{
	return skb == &skb->shinfo->slot->skb;
}

/* Drop what the data holds besides its bytes: the page fragments' uses
 * and the frag_list.  Called once, when the last header using the data is
 * gone (any context). */
static void skb_release_data(skb_shared_info_t *sh)
{
	sk_buff_t *list = sh->frag_list;

	for (int i = 0; i < sh->nr_frags; i++)
		page_use_put(sh->frags[i].page);
	sh->nr_frags = 0;
	sh->frag_list = NULL;
	/* The links are left as they are: a member may be on the chain of
	 * another shared info too (an expanded or copied head shares the
	 * chain), which still walks them. */
	while (list) {
		sk_buff_t *next = list->next;

		skb_put(list);
		list = next;
	}
}

/* Drop one of the slot's two lives (the data's, the moved embedded
 * header's); the last returns it to its pool. */
static void slot_unref(skb_slot_t *s)
{
	if (__atomic_sub_fetch(&s->sh.slotref, 1, __ATOMIC_ACQ_REL) == 0)
		slot_release(s);
}

/* The data's last user is gone: what it holds, then its slot's life. */
static void data_release(skb_shared_info_t *sh)
{
	skb_release_data(sh);
	slot_unref(sh->slot);
}

/* What one header holds of its data's dataref. */
static inline uint32_t skb_dataref_share(const sk_buff_t *skb)
{
	return skb->nohdr ? (1u << SKB_DATAREF_SHIFT) + 1u : 1u;
}

void skb_put(sk_buff_t *skb)
{
	skb_shared_info_t *sh;
	skb_slot_t *home;
	uint32_t old;
	int embedded;

	if (!skb)
		return;
	if (unlikely(skb->pool_sig != SKB_HDR_MAGIC)) {
		WARN_ON_ONCE(1); /* skb_put of a dead or foreign header */
		return;
	}
	old = __atomic_fetch_sub(&skb->refcount, 1, __ATOMIC_ACQ_REL);
	if (unlikely(old == 0)) {
		WARN_ON_ONCE(1); /* refcount underflow (double free) */
		return;
	}
	if (old != 1)
		return;
	if (skb->destructor) {
		void (*d)(sk_buff_t *) = skb->destructor;

		skb->destructor = NULL;
		d(skb);
	}
	sh = skb->shinfo;
	embedded = skb_hdr_embedded(skb);
	home = skb->hdr_home;
	skb->pool_sig = SKB_HDR_DEAD;
	if (!embedded && !home) {
		stat_sub(&st_inuse_bytes, sizeof(sk_buff_t));
		hdr_release(skb);
	}
	/* The embedded header stays with its slot: it is reused only when
	 * the slot is, after the last header sharing the data is gone. */
	if (__atomic_sub_fetch(&sh->dataref, skb_dataref_share(skb),
			       __ATOMIC_ACQ_REL) == 0)
		data_release(sh);
	/* A header whose data moved away kept its own slot until now. */
	if (home)
		slot_unref(home);
}

void __skb_frag_ref(skb_frag_t *frag)
{
	page_use_get(frag->page);
}

void __skb_frag_unref(skb_frag_t *frag)
{
	page_use_put(frag->page);
}

/* The fragments and frag_list of `from' for a second shared info: a page
 * use per fragment, a hold (skb_get) per frag_list member. */
static void skb_share_frags(skb_shared_info_t *to,
			    const skb_shared_info_t *from)
{
	to->nr_frags = from->nr_frags;
	for (int i = 0; i < from->nr_frags; i++) {
		to->frags[i] = from->frags[i];
		page_use_get(to->frags[i].page);
	}
	to->frag_list = from->frag_list;
	for (sk_buff_t *l = from->frag_list; l; l = l->next)
		skb_get(l);
}

/* The memory an skb is charged for beyond its linear part (its
 * fragments' buffers). */
static uint32_t skb_frag_charge(const sk_buff_t *skb)
{
	uint32_t lin = skb->head_charged ?
			       (uint32_t)slot_bytes(skb->shinfo->cls) :
			       (uint32_t)sizeof(sk_buff_t);

	return skb->truesize > lin ? skb->truesize - lin : 0;
}

/* Header offsets of `skb' moved by `delta' bytes. */
static void skb_shift_offsets(sk_buff_t *skb, int delta)
{
	if (skb->mac_header != SKB_HDR_UNSET)
		skb->mac_header = (uint16_t)(skb->mac_header + delta);
	if (skb->network_header != SKB_HDR_UNSET)
		skb->network_header = (uint16_t)(skb->network_header + delta);
	if (skb->transport_header != SKB_HDR_UNSET)
		skb->transport_header = (uint16_t)(skb->transport_header + delta);
	if (skb->ip_summed == CHECKSUM_PARTIAL)
		skb->csum_start = (uint16_t)(skb->csum_start + delta);
}

int skb_expand_head_inplace(sk_buff_t *skb, uint32_t headroom,
			    uint32_t tailroom)
{
	skb_shared_info_t *old_sh;
	skb_slot_t *old_slot;
	uint32_t old_hr = skb_headroom(skb), hl = skb_headlen(skb);
	uint32_t frag_charge;
	sk_buff_t *n;
	int delta;

	BUG_ON(skb->pool_sig != SKB_HDR_MAGIC);
	if (old_hr >= headroom && skb_availroom(skb) >= tailroom &&
	    !skb_cloned(skb))
		return 0;
	if (headroom < old_hr)
		headroom = old_hr;
	if (headroom > SKB_JUMBO_DATA || tailroom > SKB_JUMBO_DATA ||
	    (uint64_t)headroom + hl + tailroom > SKB_JUMBO_DATA)
		return -ENOMEM;
	n = skb_alloc_fit(headroom, hl + tailroom);
	if (!n)
		return -ENOMEM;
	/* The linear part and the bytes in front of it (link and network
	 * headers already pulled stay readable at their offsets). */
	mm_memcpy(n->data - old_hr, skb->head, old_hr + hl);
	delta = (int)headroom - (int)old_hr;
	skb_shift_offsets(skb, delta);
	frag_charge = skb_frag_charge(skb);
	n->shinfo->gso_segs = skb->shinfo->gso_segs;
	n->shinfo->gso_size = skb->shinfo->gso_size;
	n->shinfo->gso_type = skb->shinfo->gso_type;
	skb_share_frags(n->shinfo, skb->shinfo);

	old_sh = skb->shinfo;
	old_slot = old_sh->slot;
	/* the header takes the new slot's data area over; the new slot's
	 * own (embedded) header is never used, its data use count is now
	 * this header's */
	skb->head = n->head;
	skb->data = n->data;
	skb->tail = n->data + hl;
	skb->end = n->end;
	skb->shinfo = n->shinfo;
	/* An skb a socket is charged for keeps its truesize (the charge is
	 * given back as it was taken). */
	if (!skb->destructor)
		skb->truesize = n->truesize + frag_charge;
	skb->head_charged = 1;
	skb->cloned = 0;
	n->pool_sig = SKB_HDR_DEAD;
	/* the old data: this header no longer uses it.  When the header
	 * lives in that very slot, the slot stays until the header goes
	 * (hdr_home: one more life of the slot); its data is released as
	 * soon as nobody uses it. */
	if (skb == &old_slot->skb && !skb->hdr_home) {
		__atomic_fetch_add(&old_sh->slotref, 1, __ATOMIC_ACQ_REL);
		skb->hdr_home = old_slot;
	}
	if (__atomic_sub_fetch(&old_sh->dataref, skb_dataref_share(skb),
			       __ATOMIC_ACQ_REL) == 0)
		data_release(old_sh);
	skb->nohdr = 0;
	stat_add(&st_expand, 1);
	return 0;
}

int pskb_expand_head(sk_buff_t *skb, uint32_t nhead, uint32_t ntail)
{
	uint64_t hr = (uint64_t)skb_headroom(skb) + nhead;
	uint64_t tr = (uint64_t)skb_availroom(skb) + ntail;

	if (hr > SKB_JUMBO_DATA || tr > SKB_JUMBO_DATA)
		return -ENOMEM;
	return skb_expand_head_inplace(skb, (uint32_t)hr, (uint32_t)tr);
}

int skb_cow_head(sk_buff_t *skb, uint32_t headroom)
{
	if (skb_headroom(skb) >= headroom && !skb_header_cloned(skb))
		return 0;
	return skb_expand_head_inplace(skb, headroom, skb_availroom(skb));
}

int skb_cow(sk_buff_t *skb, uint32_t headroom)
{
	if (skb_headroom(skb) >= headroom && !skb_cloned(skb))
		return 0;
	return skb_expand_head_inplace(skb, headroom, skb_availroom(skb));
}

sk_buff_t *skb_clone(sk_buff_t *skb)
{
	sk_buff_t *n;

	if (!skb)
		return NULL;
	BUG_ON(skb->pool_sig != SKB_HDR_MAGIC);
	n = hdr_take();
	if (!n) {
		stat_add(&st_clone_fail, 1);
		return NULL;
	}
	{
		uint8_t dyn = n->hdr_dynamic;

		mm_memcpy(n, skb, sizeof(*n));
		n->hdr_dynamic = dyn;
	}
	n->next = NULL;
	n->prev = NULL;
	n->ts_next = NULL;
	n->ts_prev = NULL;
	n->refcount = 1;
	n->pool_sig = SKB_HDR_MAGIC;
	n->hdr_home = NULL;
	n->destructor = NULL;
	n->sk = NULL;
	n->truesize = sizeof(sk_buff_t);
	n->head_charged = 0;
	n->nohdr = 0;
	n->cloned = 1;
	skb->cloned = 1;
	__atomic_fetch_add(&skb->shinfo->dataref, 1, __ATOMIC_ACQ_REL);
	stat_add(&st_inuse_bytes, sizeof(sk_buff_t));
	stat_add(&st_clone, 1);
	return n;
}

static void skb_copy_header(sk_buff_t *n, const sk_buff_t *o)
{
	n->dev = o->dev;
	n->protocol = o->protocol;
	n->ip_summed = o->ip_summed;
	n->pkt_type = o->pkt_type;
	n->csum = o->csum;
	n->hash = o->hash;
	n->tstamp_ns = o->tstamp_ns;
	n->src_ip = o->src_ip;
	n->dst_ip = o->dst_ip;
	n->ip_proto = o->ip_proto;
	n->rx_ttl = o->rx_ttl;
	n->queue_mapping = o->queue_mapping;
	n->priority = o->priority;
	mm_memcpy(n->cb, o->cb, SKB_CB_SIZE);
	n->shinfo->gso_segs = o->shinfo->gso_segs;
	n->shinfo->gso_size = o->shinfo->gso_size;
	n->shinfo->gso_type = o->shinfo->gso_type;
}

/* Header offsets of `o' carried over to `n' whose data starts `delta'
 * bytes further into its area. */
static void skb_copy_offsets(sk_buff_t *n, const sk_buff_t *o, int delta)
{
	if (o->mac_header != SKB_HDR_UNSET)
		n->mac_header = (uint16_t)(o->mac_header + delta);
	if (o->network_header != SKB_HDR_UNSET)
		n->network_header = (uint16_t)(o->network_header + delta);
	if (o->transport_header != SKB_HDR_UNSET)
		n->transport_header = (uint16_t)(o->transport_header + delta);
	if (o->ip_summed == CHECKSUM_PARTIAL)
		n->csum_start = (uint16_t)(o->csum_start + delta);
	n->csum_offset = o->csum_offset;
}

/* Fill the new linear skb `n' (data at `headroom' >= the old headroom)
 * with all of `skb': the bytes in front of its data too, so headers
 * already pulled stay readable at their offsets. */
static void skb_copy_all(sk_buff_t *n, const sk_buff_t *skb)
{
	uint32_t old_hr = skb_headroom(skb);

	mm_memcpy(n->data - old_hr, skb->head, old_hr);
	if (skb->len) {
		int rc = skb_copy_bits(skb, 0, skb_append(n, skb->len),
				       skb->len);

		BUG_ON(rc != 0);
	}
}

sk_buff_t *skb_copy_expand(const sk_buff_t *skb, uint32_t headroom,
			   uint32_t tailroom)
{
	uint32_t old_hr = skb_headroom(skb);
	sk_buff_t *n;

	if (headroom < old_hr)
		headroom = old_hr;
	if (headroom > SKB_JUMBO_DATA || tailroom > SKB_JUMBO_DATA ||
	    (uint64_t)headroom + skb->len + tailroom > SKB_JUMBO_DATA)
		return NULL;
	n = skb_alloc_headroom(headroom, skb->len + tailroom);
	if (!n)
		return NULL;
	skb_copy_all(n, skb);
	skb_copy_header(n, skb);
	skb_copy_offsets(n, skb, (int)headroom - (int)old_hr);
	stat_add(&st_copy, 1);
	return n;
}

sk_buff_t *skb_copy(const sk_buff_t *skb)
{
	return skb_copy_expand(skb, skb_headroom(skb), 0);
}

sk_buff_t *pskb_copy(sk_buff_t *skb)
{
	uint32_t hr = skb_headroom(skb), hl = skb_headlen(skb);
	sk_buff_t *n;

	if ((uint64_t)hr + hl > SKB_JUMBO_DATA)
		return NULL;
	n = skb_alloc_fit(hr, hl);
	if (!n)
		return NULL;
	mm_memcpy(n->data - hr, skb->head, hr + hl);
	n->tail = n->data + hl;
	n->len = skb->len;
	n->data_len = skb->data_len;
	skb_share_frags(n->shinfo, skb->shinfo);
	n->truesize += skb_frag_charge(skb);
	skb_copy_header(n, skb);
	skb_copy_offsets(n, skb, 0);
	stat_add(&st_copy, 1);
	return n;
}

sk_buff_t *skb_copy_fit(const sk_buff_t *skb)
{
	uint32_t hr = skb_headroom(skb);
	sk_buff_t *n = skb_alloc_fit(hr, skb->len);

	if (!n)
		return NULL;
	if (n->truesize >= skb->truesize) {
		skb_put(n);
		return NULL;
	}
	skb_copy_all(n, skb);
	skb_copy_header(n, skb);
	skb_copy_offsets(n, skb, 0);
	stat_add(&st_copy, 1);
	return n;
}

sk_buff_t *skb_unshare(sk_buff_t *skb)
{
	sk_buff_t *n;

	if (!skb || !skb_cloned(skb))
		return skb;
	n = skb_copy(skb);
	skb_put(skb);
	return n;
}

sk_buff_t *skb_realloc_headroom(sk_buff_t *skb, uint32_t headroom)
{
	sk_buff_t *n;

	if (!skb)
		return NULL;
	if (headroom <= skb_headroom(skb))
		return pskb_copy(skb);
	/* A header of its own with a private linear part of the room;
	 * the fragments stay shared. */
	n = skb_clone(skb);
	if (n && skb_expand_head_inplace(n, headroom, skb_availroom(n))) {
		skb_put(n);
		n = NULL;
	}
	return n;
}

void skb_add_rx_frag(sk_buff_t *skb, int i, struct page *page, int off,
		     int size, uint32_t truesize)
{
	if (WARN_RATELIMIT(i < 0 || i >= MAX_SKB_FRAGS || off < 0 || size < 0,
			   "skb_add_rx_frag: fragment %d (off %d size %d)", i,
			   off, size)) {
		/* the frame stays short; its length checks drop it */
		page_use_put(page);
		return;
	}
	skb_fill_page_desc(skb, i, page, (uint32_t)off, (uint32_t)size);
	skb->len += (uint32_t)size;
	skb->data_len += (uint32_t)size;
	skb->truesize += truesize;
}

/* Drop the frag_list chain starting at *pp (cut there).  The members'
 * links stay: another chain may share them (skb_release_data). */
static void skb_drop_list(sk_buff_t **pp)
{
	sk_buff_t *l = *pp;

	*pp = NULL;
	while (l) {
		sk_buff_t *next = l->next;

		skb_put(l);
		l = next;
	}
}

uint8_t *__pskb_pull_tail(sk_buff_t *skb, uint32_t delta)
{
	skb_shared_info_t *sh;
	int64_t eat;
	uint32_t k;

	if (delta > skb->data_len)
		return NULL;
	stat_add(&st_pull_tail, 1);
	/* Room for `delta' more bytes behind the linear part, and a
	 * private linear part (the fragment array is changed below). */
	eat = (int64_t)delta - (int64_t)skb_availroom(skb);
	if (eat > 0 || skb_cloned(skb)) {
		uint64_t want = skb_availroom(skb) + (eat > 0 ? eat : 0);
		uint64_t cap = SKB_JUMBO_DATA - skb_headroom(skb) -
			       skb_headlen(skb);

		/* some slack for the next pull when it fits */
		if (eat > 0)
			want = want + 128 <= cap ? want + 128 : want;
		if (want > cap || skb_expand_head_inplace(skb, skb_headroom(skb),
							  (uint32_t)want))
			return NULL;
	}
	BUG_ON(skb_copy_bits(skb, skb_headlen(skb), skb->tail, delta) != 0);
	sh = skb->shinfo;

	/* Drop what was pulled out of the frag_list, if it reached that
	 * far: the frag_list follows the page fragments. */
	if (sh->frag_list) {
		sk_buff_t *list, *insp = NULL, *clone = NULL;

		eat = delta;
		for (int i = 0; i < sh->nr_frags; i++)
			eat -= sh->frags[i].size;
		if (eat > 0) {
			list = sh->frag_list;
			insp = list;
			while (eat > 0) {
				if (list->len <= eat) {
					/* eaten whole */
					eat -= list->len;
					list = list->next;
					insp = list;
				} else {
					/* eaten partly: a member someone else
					 * holds is replaced by a clone */
					if (skb_shared(list)) {
						clone = skb_clone(list);
						if (!clone)
							return NULL;
						insp = list->next;
						list = clone;
					} else {
						insp = list;
					}
					if (!pskb_pull(list, (uint32_t)eat)) {
						skb_put(clone);
						return NULL;
					}
					break;
				}
			}
			/* drop the members pulled out entirely (their
			 * links stay: see skb_release_data) */
			while ((list = sh->frag_list) != insp) {
				sh->frag_list = list->next;
				skb_put(list);
			}
			if (clone) {
				clone->next = list;
				sh->frag_list = clone;
			}
		}
	}

	/* the page fragments pulled out */
	eat = delta;
	k = 0;
	for (int i = 0; i < sh->nr_frags; i++) {
		uint32_t size = sh->frags[i].size;

		if (size <= eat) {
			page_use_put(sh->frags[i].page);
			eat -= size;
		} else {
			sh->frags[k] = sh->frags[i];
			if (eat) {
				sh->frags[k].offset += (uint32_t)eat;
				sh->frags[k].size -= (uint32_t)eat;
				eat = 0;
			}
			k++;
		}
	}
	sh->nr_frags = (uint8_t)k;
	skb->tail += delta;
	skb->data_len -= delta;
	return skb->tail;
}

int __skb_linearize(sk_buff_t *skb)
{
	stat_add(&st_linearize, 1);
	return __pskb_pull_tail(skb, skb->data_len) ? 0 : -ENOMEM;
}

int ___pskb_trim(sk_buff_t *skb, uint32_t len)
{
	uint32_t offset = skb_headlen(skb);
	skb_shared_info_t *sh;
	int nfrags, i;
	sk_buff_t **fragp, *frag;

	if (skb_cloned(skb) && pskb_expand_head(skb, 0, 0))
		return -ENOMEM;
	sh = skb->shinfo;
	nfrags = sh->nr_frags;
	i = 0;
	if (offset >= len)
		goto drop_pages;
	for (; i < nfrags; i++) {
		uint32_t end = offset + sh->frags[i].size;

		if (end < len) {
			offset = end;
			continue;
		}
		sh->frags[i++].size = len - offset;
drop_pages:
		sh->nr_frags = (uint8_t)i;
		for (; i < nfrags; i++)
			page_use_put(sh->frags[i].page);
		if (sh->frag_list)
			skb_drop_list(&sh->frag_list);
		goto done;
	}
	for (fragp = &sh->frag_list; (frag = *fragp) != NULL;
	     fragp = &frag->next) {
		uint32_t end = offset + frag->len;

		if (skb_shared(frag)) {
			sk_buff_t *nfrag = skb_clone(frag);

			if (!nfrag)
				return -ENOMEM;
			nfrag->next = frag->next;
			skb_put(frag); // (its link stays, see skb_release_data)
			frag = nfrag;
			*fragp = frag;
		}
		if (end < len) {
			offset = end;
			continue;
		}
		if (end > len && pskb_trim(frag, len - offset))
			return -ENOMEM;
		if (frag->next)
			skb_drop_list(&frag->next);
		break;
	}
done:
	if (len > skb_headlen(skb)) {
		skb->data_len -= skb->len - len;
		skb->len = len;
	} else {
		skb->len = len;
		skb->data_len = 0;
		skb->tail = skb->data + len;
	}
	return 0;
}

/* Walk `len' bytes of `skb' from `off': fn(piece, n, pos, arg) for each
 * contiguous piece in order, pos counting from 0.  -EFAULT when the range
 * is outside the packet (nothing visited then). */
typedef void (*skb_walk_fn)(uint8_t *piece, uint32_t n, uint32_t pos,
			    void *arg);

static int skb_walk(const sk_buff_t *skb, uint32_t off, uint32_t len,
		    skb_walk_fn fn, void *arg, uint32_t pos)
{
	const skb_shared_info_t *sh = skb->shinfo;
	uint32_t start = skb_headlen(skb), copy;
	const sk_buff_t *l;

	if (off > skb->len || len > skb->len - off)
		return -EFAULT;
	if (!len)
		return 0;
	/* linear part */
	if (off < start) {
		copy = start - off;
		if (copy > len)
			copy = len;
		fn(skb->data + off, copy, pos, arg);
		len -= copy;
		off += copy;
		pos += copy;
		if (!len)
			return 0;
	}
	for (int i = 0; i < sh->nr_frags; i++) {
		uint32_t end = start + sh->frags[i].size;

		if (off < end) {
			copy = end - off;
			if (copy > len)
				copy = len;
			fn((uint8_t *)sh->frags[i].page + sh->frags[i].offset +
				   (off - start),
			   copy, pos, arg);
			len -= copy;
			off += copy;
			pos += copy;
			if (!len)
				return 0;
		}
		start = end;
	}
	for (l = sh->frag_list; l; l = l->next) {
		uint32_t end = start + l->len;

		if (off < end) {
			copy = end - off;
			if (copy > len)
				copy = len;
			if (skb_walk(l, off - start, copy, fn, arg, pos))
				return -EFAULT;
			len -= copy;
			off += copy;
			pos += copy;
			if (!len)
				return 0;
		}
		start = end;
	}
	/* the lengths did not add up (a corrupt skb) */
	WARN_ON_ONCE(1);
	return -EFAULT;
}

static void walk_copy_out(uint8_t *piece, uint32_t n, uint32_t pos, void *arg)
{
	mm_memcpy((uint8_t *)arg + pos, piece, n);
}

static void walk_copy_in(uint8_t *piece, uint32_t n, uint32_t pos, void *arg)
{
	mm_memcpy(piece, (const uint8_t *)arg + pos, n);
}

int skb_copy_bits(const sk_buff_t *skb, uint32_t off, void *to, uint32_t len)
{
	if (off > skb->len || len > skb->len - off)
		return -EFAULT;
	if (off + len <= skb_headlen(skb)) {
		if (len)
			mm_memcpy(to, skb->data + off, len);
		return 0;
	}
	return skb_walk(skb, off, len, walk_copy_out, to, 0);
}

int skb_store_bits(sk_buff_t *skb, uint32_t off, const void *from,
		   uint32_t len)
{
	return skb_walk(skb, off, len, walk_copy_in, (void *)from, 0);
}

// ---- checksums ----

uint32_t csum_partial(const void *buf, uint32_t len, uint32_t sum)
{
	const uint8_t *p = buf;
	uint64_t acc = sum;

	while (len >= 2) {
		acc += (uint32_t)p[0] | ((uint32_t)p[1] << 8);
		p += 2;
		len -= 2;
	}
	if (len)
		acc += p[0];
	while (acc >> 32)
		acc = (acc & 0xFFFFFFFFu) + (acc >> 32);
	return (uint32_t)acc;
}

static inline uint32_t sw16(uint32_t v)
{
	return ((v & 0xFF) << 8) | ((v >> 8) & 0xFF);
}

uint32_t csum_tcpudp_nofold(uint32_t saddr, uint32_t daddr, uint16_t len,
			    uint8_t proto, uint32_t sum)
{
	uint64_t acc = sum;

	acc += sw16(saddr >> 16) + sw16(saddr & 0xFFFF);
	acc += sw16(daddr >> 16) + sw16(daddr & 0xFFFF);
	acc += sw16(proto) + sw16(len);
	while (acc >> 32)
		acc = (acc & 0xFFFFFFFFu) + (acc >> 32);
	return (uint32_t)acc;
}

struct walk_csum {
	uint32_t sum;
};

static void walk_csum(uint8_t *piece, uint32_t n, uint32_t pos, void *arg)
{
	struct walk_csum *w = arg;

	w->sum = csum_block_add(w->sum, csum_partial(piece, n, 0), pos);
}

uint32_t skb_checksum(const sk_buff_t *skb, uint32_t off, uint32_t len,
		      uint32_t sum)
{
	struct walk_csum w = { .sum = sum };

	if (off > skb->len || len > skb->len - off)
		return sum;
	if (off + len <= skb_headlen(skb))
		return csum_partial(skb->data + off, len, sum);
	(void)skb_walk(skb, off, len, walk_csum, &w, 0);
	return w.sum;
}

int skb_checksum_help(sk_buff_t *skb)
{
	uint32_t start, pos;
	uint16_t check;

	if (skb->ip_summed != CHECKSUM_PARTIAL)
		return 0;
	if (skb->csum_start < skb_headroom(skb))
		return -EINVAL;
	start = skb->csum_start - skb_headroom(skb);
	if (start > skb->len || (uint64_t)start + skb->csum_offset + 2 >
					     skb_headlen(skb))
		return -EINVAL;
	pos = start + skb->csum_offset;
	/* the field is written: the linear part must be ours */
	if (skb_cloned(skb) && skb_expand_head_inplace(skb, skb_headroom(skb),
						       skb_availroom(skb)))
		return -ENOMEM;
	check = csum_fold(skb_checksum(skb, start, skb->len - start, 0));
	if (!check)
		check = 0xFFFF; // a zero sum is sent as all ones
	mm_memcpy(skb->data + pos, &check, 2);
	skb->ip_summed = CHECKSUM_NONE;
	return 0;
}

uint32_t skb_copy_and_csum_bits(const sk_buff_t *skb, uint32_t off,
				void *to, uint32_t len)
{
	if (skb_copy_bits(skb, off, to, len))
		return 0;
	return csum_partial(to, len, 0);
}

// ---- reserve maintenance ----

void skb_get_mem_stats(skb_mem_stats_t *out)
{
	uint64_t f;

	mm_memset(out, 0, sizeof(*out));
	for (int c = 0; c < SKB_NR_CLS; c++) {
		struct skb_class *k = &classes[c];

		out->alloc[c] = st_alloc[c];
		spin_lock_irqsave(&k->lock, &f);
		out->static_free[c] = k->nstatic_free;
		out->reserve[c] = k->nreserve;
		out->dyn_slots[c] = k->ndyn;
		spin_unlock_irqrestore(&k->lock, f);
		out->static_total[c] = cls_count[c];
	}
	out->alloc_dynamic = st_alloc_dyn;
	out->promote = st_promote;
	out->fail = st_fail;
	out->clone = st_clone;
	out->clone_fail = st_clone_fail;
	out->copy = st_copy;
	out->expand = st_expand;
	out->pull_tail = st_pull_tail;
	out->linearize = st_linearize;
	out->dyn_bytes = st_dyn_bytes;
	out->dyn_limit = skb_dyn_limit;
	out->inuse_bytes = st_inuse_bytes;
	out->refill_runs = st_refill_runs;
	out->trim_frees = st_trim_frees;
}

/* Give one reserve slot of class `c' back to the slab, if there is one
 * beyond `keep'.  Returns 1 when it freed a slot. */
static int reserve_trim_one(int c, uint32_t keep)
{
	struct skb_class *k = &classes[c];
	skb_slot_t *s = NULL;
	uint64_t f;

	spin_lock_irqsave(&k->lock, &f);
	if (k->nreserve > keep && k->reserve) {
		s = k->reserve;
		k->reserve = s->free_next;
		k->nreserve--;
		k->ndyn--;
	}
	spin_unlock_irqrestore(&k->lock, f);
	if (!s)
		return 0;
	slab_free(s);
	stat_sub(&st_dyn_bytes, slot_bytes(c));
	stat_add(&st_trim_frees, 1);
	return 1;
}

static void hdr_trim(void)
{
	/* Dynamic clone headers beyond what the static pool could not
	 * cover are given back: walk the free list for dynamic ones while
	 * more headers are free than the static pool holds. */
	for (;;) {
		sk_buff_t *h = NULL, **pp;
		uint64_t f;

		spin_lock_irqsave(&hdr_lock, &f);
		if (hdr_ndyn && hdr_nfree > SKB_CLONE_HDRS / 2) {
			for (pp = &hdr_free; *pp; pp = &(*pp)->next) {
				if ((*pp)->hdr_dynamic) {
					h = *pp;
					*pp = h->next;
					hdr_nfree--;
					hdr_ndyn--;
					break;
				}
			}
		}
		spin_unlock_irqrestore(&hdr_lock, f);
		if (!h)
			return;
		slab_free(h);
	}
}

int skb_reserve_maintain(void)
{
	int again = 0;
	uint64_t now = timer_ticks();

	might_sleep();
	__atomic_store_n(&refill_kicked, 0, __ATOMIC_RELEASE);
	for (int c = 0; c < SKB_NR_CLS; c++) {
		struct skb_class *k = &classes[c];
		uint32_t sfree = __atomic_load_n(&k->nstatic_free,
						 __ATOMIC_RELAXED);
		int added = 0;

		if (sfree < res_low[c]) {
			relax_since[c] = 0;
			/* Top the reserve up (bounded per run). */
			for (int i = 0; i < 64; i++) {
				skb_slot_t *s;
				uint64_t f;

				if (__atomic_load_n(&k->nreserve,
						    __ATOMIC_RELAXED) >=
				    res_target[c])
					break;
				s = slot_new_dynamic(c);
				if (!s)
					break;
				spin_lock_irqsave(&k->lock, &f);
				s->free_next = k->reserve;
				k->reserve = s;
				k->nreserve++;
				spin_unlock_irqrestore(&k->lock, f);
				added++;
			}
			if (added) {
				stat_add(&st_refill_runs, 1);
				if (__atomic_load_n(&k->nreserve,
						    __ATOMIC_RELAXED) <
				    res_target[c])
					again = 1;
			}
		} else if (c >= SKB_CLS_FIT0) {
			/* A fitted class relaxes when it has not been used for
			 * a while (it has no static pool to watch). */
			uint64_t used = __atomic_load_n(&fit_last_use[c],
							__ATOMIC_RELAXED);
			uint64_t since = used && used <= now ? used : now;

			relax_since[c] = since ? since : 1;
		} else if (sfree >= res_relax[c] ||
			   sfree == cls_count[c]) {
			if (!relax_since[c])
				relax_since[c] = now ? now : 1;
		}
		/* Excess beyond the high mark goes back at once. */
		for (int i = 0; i < 256 && reserve_trim_one(c, res_high[c]);
		     i++)
			;
		/* The whole reserve once the pressure has been gone a
		 * while. */
		if (relax_since[c] &&
		    now - relax_since[c] >= timer_ms_to_ticks(SKB_RELAX_MS)) {
			for (int i = 0; i < 256 && reserve_trim_one(c, 0); i++)
				;
			if (__atomic_load_n(&k->nreserve, __ATOMIC_RELAXED))
				again = 1;
		}
	}
	hdr_trim();
	return again;
}

// ---- queues ----

void skb_queue_init(skb_queue_t *q, const char *name)
{
	BUG_ON(q == NULL);
	q->head = NULL;
	q->tail = NULL;
	q->len = 0;
	spinlock_init(&q->lock, name);
}

void __skb_queue_tail(skb_queue_t *q, sk_buff_t *skb)
{
	skb->next = NULL;
	skb->prev = q->tail;
	if (q->tail)
		q->tail->next = skb;
	else
		q->head = skb;
	q->tail = skb;
	__atomic_store_n(&q->len, q->len + 1, __ATOMIC_RELEASE);
}

void __skb_queue_head(skb_queue_t *q, sk_buff_t *skb)
{
	skb->prev = NULL;
	skb->next = q->head;
	if (q->head)
		q->head->prev = skb;
	else
		q->tail = skb;
	q->head = skb;
	__atomic_store_n(&q->len, q->len + 1, __ATOMIC_RELEASE);
}

void __skb_unlink(sk_buff_t *skb, skb_queue_t *q)
{
	BUG_ON(q->len == 0);
	if (skb->prev)
		skb->prev->next = skb->next;
	else
		q->head = skb->next;
	if (skb->next)
		skb->next->prev = skb->prev;
	else
		q->tail = skb->prev;
	skb->next = NULL;
	skb->prev = NULL;
	__atomic_store_n(&q->len, q->len - 1, __ATOMIC_RELEASE);
	WARN_ON((q->head == NULL) != (q->len == 0));
}

sk_buff_t *__skb_dequeue(skb_queue_t *q)
{
	sk_buff_t *skb = q->head;

	if (skb)
		__skb_unlink(skb, q);
	return skb;
}

sk_buff_t *__skb_dequeue_tail(skb_queue_t *q)
{
	sk_buff_t *skb = q->tail;

	if (skb)
		__skb_unlink(skb, q);
	return skb;
}

void skb_queue_tail(skb_queue_t *q, sk_buff_t *skb)
{
	uint64_t f;

	if (!skb)
		return;
	spin_lock_irqsave(&q->lock, &f);
	__skb_queue_tail(q, skb);
	spin_unlock_irqrestore(&q->lock, f);
}

void skb_queue_head(skb_queue_t *q, sk_buff_t *skb)
{
	uint64_t f;

	if (!skb)
		return;
	spin_lock_irqsave(&q->lock, &f);
	__skb_queue_head(q, skb);
	spin_unlock_irqrestore(&q->lock, f);
}

sk_buff_t *skb_dequeue(skb_queue_t *q)
{
	sk_buff_t *skb;
	uint64_t f;

	spin_lock_irqsave(&q->lock, &f);
	skb = __skb_dequeue(q);
	spin_unlock_irqrestore(&q->lock, f);
	return skb;
}

sk_buff_t *skb_dequeue_tail(skb_queue_t *q)
{
	sk_buff_t *skb;
	uint64_t f;

	spin_lock_irqsave(&q->lock, &f);
	skb = __skb_dequeue_tail(q);
	spin_unlock_irqrestore(&q->lock, f);
	return skb;
}

void skb_unlink(sk_buff_t *skb, skb_queue_t *q)
{
	uint64_t f;

	spin_lock_irqsave(&q->lock, &f);
	__skb_unlink(skb, q);
	spin_unlock_irqrestore(&q->lock, f);
}

void skb_queue_splice_tail_init(skb_queue_t *from, skb_queue_t *to)
{
	sk_buff_t *h, *t;
	uint32_t n;
	uint64_t f1, f2;

	if (from == to)
		return;
	spin_lock_irqsave(&from->lock, &f1);
	h = from->head;
	t = from->tail;
	n = from->len;
	from->head = from->tail = NULL;
	__atomic_store_n(&from->len, 0, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&from->lock, f1);
	if (!h)
		return;
	spin_lock_irqsave(&to->lock, &f2);
	h->prev = to->tail;
	if (to->tail)
		to->tail->next = h;
	else
		to->head = h;
	to->tail = t;
	__atomic_store_n(&to->len, to->len + n, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&to->lock, f2);
}

sk_buff_t *skb_queue_take_all(skb_queue_t *q, uint32_t *count)
{
	sk_buff_t *h;
	uint64_t f;

	spin_lock_irqsave(&q->lock, &f);
	h = q->head;
	if (count)
		*count = q->len;
	q->head = q->tail = NULL;
	__atomic_store_n(&q->len, 0, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&q->lock, f);
	return h;
}

void skb_queue_purge(skb_queue_t *q)
{
	sk_buff_t *skb = skb_queue_take_all(q, NULL);

	while (skb) {
		sk_buff_t *next = skb->next;

		skb->next = skb->prev = NULL;
		skb_put(skb);
		skb = next;
	}
}
