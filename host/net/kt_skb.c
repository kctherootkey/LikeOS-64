/* Kernel-side probes for the non-linear skb tests of the network harness
 * (host/test-net.sh; called from t_core.c as n0_kt_skb_nl_*): page
 * fragments and the frag_list, pulling, trimming, linearizing, copying,
 * checksums, the header/payload split of dataref, page release through
 * the page-use registry, the transmit path's linearizing, and the
 * single-CPU RCU of the harness.
 *
 * Every function returns 0 on success, otherwise the line of the failed
 * check with a message in kt_msg (kt_core.c).
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/net.h>
#include <kernel/net/skb.h>
#include <kernel/net/netdevice.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/page_use.h>
#include <kernel/io/console.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/rcu.h>
#include <kernel/ke/rculist.h>
#include "kstubs.h"

extern char kt_msg[256];

#define KT(cond, ...)                                                   \
	do {                                                            \
		if (!(cond)) {                                          \
			ksnprintf(kt_msg, sizeof(kt_msg), __VA_ARGS__); \
			return __LINE__;                                \
		}                                                       \
	} while (0)

#define KTC(call)                                                       \
	do {                                                            \
		int l_ = (call);                                        \
		if (l_)                                                 \
			return l_;                                      \
	} while (0)

/* ---- test pages: registered 4 KB blocks, either freed at the last put
 * or (pool pages) kept and recycled ---- */
struct tpage {
	struct page_use u;
	void *mem;
	int pool; // kept at count zero: released into tp_pool_free
};

static int tp_live; // pages registered and not freed
static int tp_released; // pool pages handed back by their release
static int tp_release_irqoff; // ... with interrupts disabled

static void tp_release(struct page *page, struct page_use *u)
{
	struct tpage *t = (struct tpage *)u;

	(void)page;
	if (t->pool) {
		/* a page pool takes the page back (it stays registered) */
		tp_released++;
		if (irqs_disabled())
			tp_release_irqoff++;
		return;
	}
	kfree(t->mem);
	kfree(t);
	tp_live--;
}

static struct page *tp_alloc(int pool, uint8_t fill)
{
	struct tpage *t = kalloc(sizeof(*t));
	uint8_t *mem, *pg;

	if (!t)
		return NULL;
	mem = kalloc(2 * 4096);
	if (!mem) {
		kfree(t);
		return NULL;
	}
	pg = (uint8_t *)(((uintptr_t)mem + 4095) & ~(uintptr_t)4095);
	mm_memset(pg, fill, 4096);
	t->mem = mem;
	t->pool = pool;
	if (page_use_add(&t->u, (struct page *)pg, 0, pool, tp_release, NULL)) {
		kfree(mem);
		kfree(t);
		return NULL;
	}
	tp_live++;
	return (struct page *)pg;
}

/* End a pool page (count zero): unregister and free. */
static void tp_pool_free(struct page *pg)
{
	struct tpage *t = (struct tpage *)page_use_remove(pg);

	if (t) {
		kfree(t->mem);
		kfree(t);
		tp_live--;
	}
}

/* An skb holding ref[0..len) as: `head' bytes linear, then page
 * fragments of the sizes in frag_sz[] (nfrag of them), then frag_list
 * members of the sizes in list_sz[] (each half linear, half one page
 * fragment). */
static sk_buff_t *mk(const uint8_t *ref, uint32_t head, const uint32_t *frag_sz,
		     int nfrag, const uint32_t *list_sz, int nlist)
{
	/* (not skb_alloc, whose room past the request the harness poisons:
	 * pulls grow the linear part into it) */
	sk_buff_t *skb = skb_alloc_headroom(SKB_HEADROOM, head ? head : 1);
	uint32_t pos = 0;
	sk_buff_t **tail;

	if (!skb)
		return NULL;
	if (head)
		mm_memcpy(skb_append(skb, head), ref, head);
	pos = head;
	for (int i = 0; i < nfrag; i++) {
		struct page *pg = tp_alloc(0, 0xEE);
		uint32_t off = 100 + 7 * (uint32_t)i; // odd offsets in the page

		if (!pg) {
			skb_put(skb);
			return NULL;
		}
		mm_memcpy((uint8_t *)pg + off, ref + pos, frag_sz[i]);
		skb_add_rx_frag(skb, i, pg, (int)off, (int)frag_sz[i], 4096);
		pos += frag_sz[i];
	}
	tail = &skb_shinfo(skb)->frag_list;
	for (int i = 0; i < nlist; i++) {
		uint32_t h = list_sz[i] / 2, f = list_sz[i] - h;
		sk_buff_t *m = skb_alloc_headroom(SKB_HEADROOM, h ? h : 1);

		if (!m) {
			skb_put(skb);
			return NULL;
		}
		if (h)
			mm_memcpy(skb_append(m, h), ref + pos, h);
		if (f) {
			struct page *pg = tp_alloc(0, 0xDD);

			if (!pg) {
				skb_put(m);
				skb_put(skb);
				return NULL;
			}
			mm_memcpy((uint8_t *)pg + 3, ref + pos + h, f);
			skb_add_rx_frag(m, 0, pg, 3, (int)f, 4096);
		}
		*tail = m;
		tail = &m->next;
		skb->len += list_sz[i];
		skb->data_len += list_sz[i];
		pos += list_sz[i];
	}
	return skb;
}

static void ref_fill(uint8_t *ref, uint32_t n, uint32_t seed)
{
	for (uint32_t i = 0; i < n; i++)
		ref[i] = (uint8_t)(i * 7 + seed + (i >> 8));
}

/* The whole packet equals ref[from..from+len) (read through
 * skb_copy_bits). */
static int same(const sk_buff_t *skb, const uint8_t *ref, uint32_t len)
{
	static uint8_t buf[8192];

	KT(skb->len == len, "len %u, want %u", skb->len, len);
	KT(skb_copy_bits(skb, 0, buf, len) == 0, "copy_bits");
	for (uint32_t i = 0; i < len; i++)
		KT(buf[i] == ref[i], "byte %u: %02x, want %02x", i, buf[i],
		   ref[i]);
	return 0;
}

static const uint32_t FR[3] = { 300, 1, 777 };
static const uint32_t FL[2] = { 501, 64 };
#define NL_BODY (300 + 1 + 777 + 501 + 64) // the fragments and the frag_list
#define NL_TOTAL (200 + NL_BODY)

/* Layout, accessors, copy_bits / store_bits / header_pointer, checksums
 * at every offset. */
int kt_skb_nl_layout(void)
{
	static uint8_t ref[NL_TOTAL], buf[NL_TOTAL];
	sk_buff_t *skb, *it;
	int n = 0;

	tp_live = 0;
	ref_fill(ref, NL_TOTAL, 1);
	skb = mk(ref, 200, FR, 3, FL, 2);
	KT(skb, "mk");
	KT(tp_live == 5, "pages %d", tp_live);
	KT(skb_is_nonlinear(skb) && skb_headlen(skb) == 200 &&
		   skb->data_len == NL_TOTAL - 200 &&
		   skb_shinfo(skb)->nr_frags == 3 && skb_has_frag_list(skb),
	   "layout: headlen %u data_len %u frags %u", skb_headlen(skb),
	   skb->data_len, skb_shinfo(skb)->nr_frags);
	KT(skb_pagelen(skb) == 200 + 300 + 1 + 777, "pagelen %u",
	   skb_pagelen(skb));
	KT(skb_tailroom(skb) == 0, "tailroom of a non-linear skb");
	skb_walk_frags(skb, it)
		n++;
	KT(n == 2, "frag_list members %d", n);
	KT(skb_frag_size(&skb_shinfo(skb)->frags[1]) == 1 &&
		   *(uint8_t *)skb_frag_address(&skb_shinfo(skb)->frags[1]) ==
			   ref[500],
	   "frag accessors");
	KTC(same(skb, ref, NL_TOTAL));
	/* every (offset, length) window across the pieces */
	for (uint32_t off = 0; off < NL_TOTAL; off += 37)
		for (uint32_t len = 0; off + len <= NL_TOTAL; len += 53) {
			uint32_t want, got;

			KT(skb_copy_bits(skb, off, buf, len) == 0, "copy %u+%u",
			   off, len);
			for (uint32_t i = 0; i < len; i++)
				KT(buf[i] == ref[off + i], "copy %u+%u byte %u",
				   off, len, i);
			want = csum_fold(csum_partial(ref + off, len, 0));
			got = csum_fold(skb_checksum(skb, off, len, 0));
			KT(want == got, "checksum %u+%u: %04x, want %04x", off,
			   len, got, want);
			got = csum_fold(skb_copy_and_csum_bits(skb, off, buf,
							       len));
			KT(want == got, "copy_and_csum %u+%u", off, len);
		}
	KT(skb_copy_bits(skb, NL_TOTAL - 1, buf, 2) < 0, "copy past the end");
	KT(skb_copy_bits(skb, NL_TOTAL, buf, 0) == 0, "empty copy at the end");
	/* the checksum of a range with an odd start continues a sum */
	{
		uint32_t a = skb_checksum(skb, 0, 501, 0);
		uint32_t b = skb_checksum(skb, 501, NL_TOTAL - 501, 0);

		KT(csum_fold(csum_block_add(a, b, 501)) ==
			   csum_fold(csum_partial(ref, NL_TOTAL, 0)),
		   "csum_block_add at an odd offset");
	}
	/* header_pointer: in the head without a copy, across with one */
	{
		uint8_t hb[64];
		uint8_t *p = skb_header_pointer(skb, 10, 20, hb);

		KT(p == skb->data + 10, "header_pointer in the head");
		p = skb_header_pointer(skb, 190, 40, hb);
		KT(p == hb && p[0] == ref[190] && p[39] == ref[229],
		   "header_pointer across");
		KT(!skb_header_pointer(skb, NL_TOTAL - 10, 20, hb),
		   "header_pointer past the end");
	}
	/* store_bits across every piece, read back */
	for (uint32_t i = 0; i < NL_TOTAL; i++)
		buf[i] = (uint8_t)~ref[i];
	KT(skb_store_bits(skb, 150, buf + 150, NL_TOTAL - 160) == 0, "store");
	for (uint32_t i = 150; i < NL_TOTAL - 10; i++)
		ref[i] = (uint8_t)~ref[i];
	KTC(same(skb, ref, NL_TOTAL));
	skb_put(skb);
	KT(tp_live == 0, "pages not released: %d", tp_live);
	return 0;
}

/* pskb_may_pull / __pskb_pull_tail / pskb_pull at every length, with a
 * shared frag_list member. */
int kt_skb_nl_pull(void)
{
	static uint8_t ref[NL_TOTAL];

	tp_live = 0;
	ref_fill(ref, NL_TOTAL, 2);
	const uint32_t tot = 40 + NL_BODY;

	for (uint32_t want = 0; want <= tot + 1; want += 23) {
		sk_buff_t *skb = mk(ref, 40, FR, 3, FL, 2), *held;
		int ok;

		KT(skb, "mk");
		/* someone else holds the first frag_list member: a partial
		 * pull must not change it under them */
		held = skb_get(skb_shinfo(skb)->frag_list);
		ok = pskb_may_pull(skb, want);
		KT(ok == (want <= tot), "may_pull %u: %d", want, ok);
		if (ok)
			KT(skb_headlen(skb) >= want, "headlen %u < %u",
			   skb_headlen(skb), want);
		KTC(same(skb, ref, tot));
		KT(held->len == 501, "a held member changed: %u", held->len);
		skb_put(held);
		if (want <= tot) {
			uint8_t *d = pskb_pull(skb, want);

			KT(d && skb->len == tot - want, "pskb_pull %u", want);
			KTC(same(skb, ref + want, tot - want));
		}
		skb_put(skb);
		KT(tp_live == 0, "pages not released after a pull of %u: %d",
		   want, tp_live);
	}
	/* a full linearize, and the cow variant on a clone */
	{
		sk_buff_t *skb = mk(ref, 0, FR, 3, FL, 2), *c;

		KT(skb, "mk");
		KT(skb_linearize(skb) == 0 && !skb_is_nonlinear(skb) &&
			   !skb_has_frag_list(skb) &&
			   skb_shinfo(skb)->nr_frags == 0,
		   "linearize");
		KTC(same(skb, ref, NL_BODY));
		KT(tp_live == 0, "pages kept after linearize: %d", tp_live);
		c = skb_clone(skb);
		KT(c && skb_cloned(c), "clone");
		KT(skb_linearize_cow(c) == 0 && !skb_cloned(c) &&
			   c->shinfo != skb->shinfo,
		   "linearize_cow of a clone");
		KTC(same(c, ref, NL_BODY));
		skb_put(c);
		skb_put(skb);
	}
	return 0;
}

/* pskb_trim at every length, on private and shared data. */
int kt_skb_nl_trim(void)
{
	static uint8_t ref[NL_TOTAL];

	tp_live = 0;
	const uint32_t tot = 120 + NL_BODY;

	ref_fill(ref, NL_TOTAL, 3);
	for (uint32_t len = 0; len <= tot; len += 19) {
		for (int shared = 0; shared < 2; shared++) {
			sk_buff_t *skb = mk(ref, 120, FR, 3, FL, 2), *c = NULL;
			sk_buff_t *held = NULL;

			KT(skb, "mk");
			if (shared == 1) {
				c = skb_clone(skb);
				held = skb_get(skb_shinfo(skb)->frag_list->next);
			}
			KT(pskb_trim(skb, len) == 0, "trim %u", len);
			KTC(same(skb, ref, len));
			if (c) {
				/* the clone keeps all of it */
				KTC(same(c, ref, tot));
				KT(held->len == 64, "held member trimmed");
				skb_put(held);
				skb_put(c);
			}
			skb_put(skb);
			KT(tp_live == 0, "pages after a trim to %u: %d", len,
			   tp_live);
		}
	}
	return 0;
}

/* Copies: skb_copy (all linear), pskb_copy (fragments shared),
 * skb_unshare, expand_head with the bytes in front of the data kept. */
int kt_skb_nl_copy(void)
{
	static uint8_t ref[NL_TOTAL];
	sk_buff_t *skb, *c, *p;
	struct page *pg0;
	const uint32_t tot = 64 + NL_BODY;

	tp_live = 0;
	ref_fill(ref, NL_TOTAL, 4);
	skb = mk(ref, 64, FR, 3, FL, 2);
	KT(skb, "mk");
	/* a link header in front of the data, pulled: it must survive */
	skb_push(skb, 14);
	for (int i = 0; i < 14; i++)
		skb->data[i] = (uint8_t)(0xA0 + i);
	skb_reset_mac_header(skb);
	skb_pull(skb, 14);
	pg0 = skb_frag_page(&skb_shinfo(skb)->frags[0]);
	KT(page_use_count(pg0) == 1, "page uses %d", page_use_count(pg0));

	c = skb_copy(skb);
	KT(c && !skb_is_nonlinear(c), "skb_copy is linear");
	KTC(same(c, ref, tot));
	KT(skb_mac_header(c)[0] == 0xA0 && skb_mac_header(c)[13] == 0xAD,
	   "skb_copy kept the pulled link header");
	skb_put(c);

	p = pskb_copy(skb);
	KT(p && skb_is_nonlinear(p) && skb_headlen(p) == 64 &&
		   p->shinfo != skb->shinfo,
	   "pskb_copy");
	KT(page_use_count(pg0) == 2, "pskb_copy shares the pages: %d",
	   page_use_count(pg0));
	KTC(same(p, ref, tot));
	KT(skb_mac_header(p)[5] == 0xA5, "pskb_copy kept the link header");
	skb_put(p);
	KT(page_use_count(pg0) == 1, "pskb_copy's uses dropped: %d",
	   page_use_count(pg0));

	/* expand_head of a cloned non-linear skb: a new linear part, the
	 * fragments shared until the clone goes */
	c = skb_clone(skb);
	KT(pskb_expand_head(skb, 64, 32) == 0, "expand_head");
	KT(!skb_cloned(skb) && skb_headroom(skb) >= SKB_HEADROOM + 64 &&
		   skb_availroom(skb) >= 32,
	   "room after expand: %u/%u", skb_headroom(skb), skb_availroom(skb));
	KT(page_use_count(pg0) == 2, "both datas hold the page: %d",
	   page_use_count(pg0));
	KT(skb_mac_header(skb)[0] == 0xA0, "expand kept the link header");
	KTC(same(skb, ref, tot));
	KTC(same(c, ref, tot));
	skb_put(c);
	KT(page_use_count(pg0) == 1, "the clone's data let go: %d",
	   page_use_count(pg0));
	/* unshare of a cloned skb: a linear private copy */
	c = skb_clone(skb);
	c = skb_unshare(c);
	KT(c && !skb_cloned(c) && !skb_is_nonlinear(c), "unshare");
	KTC(same(c, ref, tot));
	skb_put(c);
	skb_put(skb);
	KT(tp_live == 0, "pages leaked: %d", tp_live);
	return 0;
}

/* The header/payload split: the clone/header_cloned matrix, cow on each
 * side, and the data released whatever the order. */
int kt_skb_nl_split(void)
{
	skb_mem_stats_t m0, m1;
	sk_buff_t *q, *c1, *c2;
	uint32_t free0;

	skb_get_mem_stats(&m0);
	free0 = m0.static_free[SKB_CLS_SMALL];
	q = skb_alloc_headroom(128, 1000);
	KT(q, "alloc");
	mm_memset(skb_append(q, 1000), 0x5A, 1000);
	KT(!skb_cloned(q) && !skb_header_cloned(q), "fresh");
	c1 = skb_clone(q);
	KT(skb_cloned(q) && skb_cloned(c1) && skb_header_cloned(c1) &&
		   skb_header_cloned(q),
	   "plain clone: both shared");
	skb_put(c1);
	KT(!skb_cloned(q), "clone gone");

	/* the queued skb uses its payload only */
	__skb_header_release(q);
	KT(q->nohdr && q->shinfo->dataref == 1u + (1u << SKB_DATAREF_SHIFT),
	   "header release: dataref %x", q->shinfo->dataref);
	KT(!skb_cloned(q), "a payload-only skb alone is not cloned");
	c1 = skb_clone(q);
	KT(!c1->nohdr && skb_cloned(q) && skb_cloned(c1), "clone of it");
	KT(!skb_header_cloned(c1), "the clone owns the headroom");
	/* the clone pushes headers: no copy */
	skb_get_mem_stats(&m0);
	KT(skb_cow_head(c1, 54) == 0 && c1->shinfo == q->shinfo,
	   "cow_head copied");
	mm_memset(skb_push(c1, 54), 0x11, 54);
	skb_get_mem_stats(&m1);
	KT(m1.expand == m0.expand && m1.copy == m0.copy, "a copy was made");
	/* a second clone while the first is out: its headroom is shared */
	c2 = skb_clone(q);
	KT(skb_header_cloned(c2) && skb_header_cloned(c1),
	   "two clones share the headroom");
	KT(skb_cow_head(c2, 54) == 0 && c2->shinfo != q->shinfo &&
		   !skb_cloned(c2),
	   "cow_head of the second clone");
	KT(c2->data[0] == 0x5A && c2->len == 1000, "second clone's data");
	skb_put(c2);
	/* writing the payload of the clone needs a private copy */
	KT(skb_cow(c1, 0) == 0 && c1->shinfo != q->shinfo && !skb_cloned(c1),
	   "cow of the clone");
	KT(c1->data[0] == 0x11 && c1->data[54] == 0x5A, "cow kept the bytes");
	skb_put(c1);
	KT(q->shinfo->dataref == 1u + (1u << SKB_DATAREF_SHIFT),
	   "dataref back: %x", q->shinfo->dataref);
	/* moving a payload-only embedded header's data (it pins its slot) */
	c1 = skb_clone(q);
	KT(skb_expand_head_inplace(q, 256, 0) == 0 && !q->nohdr &&
		   q->hdr_home != NULL,
	   "expand of the payload-only header");
	KT(!skb_cloned(c1), "the clone is the old data's only user now");
	skb_put(q);
	skb_put(c1);
	skb_get_mem_stats(&m1);
	KT(m1.static_free[SKB_CLS_SMALL] == free0,
	   "small slots leaked: %u -> %u", free0,
	   m1.static_free[SKB_CLS_SMALL]);
	return 0;
}

/* Page release through the registry: a pool page returns to its pool
 * when the last skb holding it goes, in any context (interrupts off
 * too), not before. */
int kt_skb_nl_pages(void)
{
	struct page *pg;
	sk_buff_t *skb, *c;
	uint64_t f;

	tp_live = 0;
	tp_released = 0;
	tp_release_irqoff = 0;
	pg = tp_alloc(1, 0x42);
	KT(pg, "pool page");
	KT(page_use_count(pg) == 1, "fresh pool page %d", page_use_count(pg));
	skb = skb_alloc_headroom(SKB_HEADROOM, 64);
	KT(skb, "alloc");
	mm_memset(skb_append(skb, 14), 1, 14);
	/* two fragments of the same page (the driver's use goes to the
	 * first, a second taken for the second) */
	skb_add_rx_frag(skb, 0, pg, 0, 1000, 2048);
	page_use_get(pg);
	skb_add_rx_frag(skb, 1, pg, 2048, 500, 2048);
	KT(page_use_count(pg) == 2 && skb->len == 1514 &&
		   skb->truesize >= 4096,
	   "rx frags: uses %d len %u truesize %u", page_use_count(pg),
	   skb->len, skb->truesize);
	c = skb_clone(skb);
	skb_put(skb);
	KT(tp_released == 0 && page_use_count(pg) == 2,
	   "released while a clone holds it");
	/* the last skb goes in "hard interrupt" context */
	f = local_irq_save();
	skb_put(c);
	local_irq_restore(f);
	KT(tp_released == 1 && tp_release_irqoff == 1 && page_use_count(pg) == 0,
	   "pool release: %d (irqoff %d), uses %d", tp_released,
	   tp_release_irqoff, page_use_count(pg));
	/* recycled: the pool hands it out again */
	page_use_get(pg);
	skb = skb_alloc_headroom(SKB_HEADROOM, 64);
	skb_add_rx_frag(skb, 0, pg, 0, 100, 4096);
	KT(skb_linearize(skb) == 0 && tp_released == 2,
	   "linearize released the page: %d", tp_released);
	skb_put(skb);
	tp_pool_free(pg);
	KT(tp_live == 0, "pages leaked: %d", tp_live);
	/* a fragment index out of range is refused, the page put back */
	pg = tp_alloc(0, 0);
	skb = skb_alloc(64);
	skb_add_rx_frag(skb, MAX_SKB_FRAGS, pg, 0, 10, 4096);
	KT(skb->len == 0 && tp_live == 0, "bad fragment index taken");
	skb_put(skb);
	return 0;
}

/* CHECKSUM_PARTIAL finished in software over fragments. */
int kt_skb_nl_csum_help(void)
{
	static uint8_t ref[NL_TOTAL];
	sk_buff_t *skb;
	uint16_t check;
	uint32_t start = 34; // a TCP checksum after Ethernet + IP
	const uint32_t tot = 64 + NL_BODY;

	tp_live = 0;
	ref_fill(ref, NL_TOTAL, 5);
	ref[start + 16] = 0;
	ref[start + 17] = 0;
	skb = mk(ref, 64, FR, 3, FL, 2);
	KT(skb, "mk");
	skb->ip_summed = CHECKSUM_PARTIAL;
	skb->csum_start = (uint16_t)(skb_headroom(skb) + start);
	skb->csum_offset = 16;
	KT(skb_checksum_help(skb) == 0 && skb->ip_summed == CHECKSUM_NONE,
	   "checksum_help");
	mm_memcpy(&check, skb->data + start + 16, 2);
	KT(check == csum_fold(csum_partial(ref + start, tot - start, 0)) ||
		   (check == 0xFFFF &&
		    !csum_fold(csum_partial(ref + start, tot - start, 0))),
	   "checksum %04x", check);
	/* the result verifies: summing again over it gives zero */
	KT(csum_fold(skb_checksum(skb, start, tot - start, 0)) == 0,
	   "does not verify");
	skb_put(skb);
	KT(tp_live == 0, "pages leaked: %d", tp_live);
	return 0;
}

/* The transmit path: a device without scatter-gather gets linear skbs,
 * one with it gets them as they are. */
static sk_buff_t *xl_last;
static int xl_nonlinear;

static int xl_xmit(sk_buff_t *skb, net_device_t *dev)
{
	(void)dev;
	xl_nonlinear = skb_is_nonlinear(skb);
	skb_put(xl_last);
	xl_last = skb_get(skb);
	skb_put(skb);
	return NETDEV_TX_OK;
}

int kt_skb_nl_xmit(void)
{
	static net_device_t d;
	static uint8_t ref[NL_TOTAL];
	sk_buff_t *skb;

	tp_live = 0;
	ref_fill(ref, NL_TOTAL, 6);
	mm_memset(&d, 0, sizeof(d));
	d.name = "xl0";
	d.mtu = 9000;
	d.xmit = xl_xmit;
	d.priv_flags = IFF_NO_QUEUE;
	spinlock_init(&d.lock, "xl");
	KT(net_register(&d) == 0, "register");
	KT(d.core_ready && (d.flags & IFF_UP) && netif_carrier_ok(&d),
	   "core state");
	for (int feat = 0; feat < 4; feat++) {
		d.features = (feat & 1 ? NETIF_F_SG : 0) |
			     (feat & 2 ? NETIF_F_FRAGLIST : 0);
		skb = mk(ref, 64, FR, 3, FL, 2);
		KT(skb, "mk");
		skb->dev = &d;
		KT(dev_queue_xmit(skb) == NET_XMIT_SUCCESS, "xmit");
		KT(xl_last, "nothing sent");
		KT(xl_nonlinear == (feat == 3), "features %d: non-linear %d",
		   feat, xl_nonlinear);
		KTC(same(xl_last, ref, 64 + NL_BODY));
		/* only fragments, no frag_list: SG alone suffices */
		skb = mk(ref, 64, FR, 3, NULL, 0);
		skb->dev = &d;
		KT(dev_queue_xmit(skb) == NET_XMIT_SUCCESS, "xmit");
		KT(xl_nonlinear == ((feat & 1) != 0),
		   "features %d, frags only: non-linear %d", feat,
		   xl_nonlinear);
		KTC(same(xl_last, ref, 64 + 300 + 1 + 777));
	}
	skb_put(xl_last);
	xl_last = NULL;
	KT(tp_live == 0, "pages leaked: %d", tp_live);
	return 0;
}

/* The harness's RCU: read-side rules, callbacks oldest first after a
 * grace period, rcu_barrier, kfree_rcu, the list operations. */
struct rnode {
	struct list_head node;
	struct rcu_head rcu;
	int id;
};

static int r_order[8], r_n;

static void r_cb(struct rcu_head *h)
{
	struct rnode *n = (struct rnode *)((uint8_t *)h -
					   __builtin_offsetof(struct rnode, rcu));

	r_order[r_n++] = n->id;
	kfree(n);
}

int kt_rcu_basic(void)
{
	static LIST_HEAD(rl);
	struct rnode *n, *pos;
	uint64_t run0 = test_rcu_cb_run;
	int seen;

	r_n = 0;
	for (int i = 0; i < 4; i++) {
		n = kalloc(sizeof(*n));
		KT(n, "alloc");
		n->id = i;
		list_add_tail_rcu(&n->node, &rl);
	}
	/* a reader walks while an entry is unlinked: it still walks on */
	rcu_read_lock();
	rcu_read_lock(); // sections nest
	seen = 0;
	list_for_each_entry_rcu(pos, &rl, node) {
		if (pos->id == 1) {
			// the writer (no lock needed here: one thread)
			list_del_rcu(&pos->node);
			call_rcu(&pos->rcu, r_cb);
		}
		seen++;
	}
	rcu_read_unlock();
	KT(percpu_preempt_count() == 1, "nesting");
	rcu_read_unlock();
	KT(seen == 4, "walk across a removal saw %d", seen);
	KT(r_n == 0, "callback ran inside the section");
	/* the others, newest last */
	list_for_each_entry_rcu(pos, &rl, node)
		;
	while (!list_empty(&rl)) {
		n = list_first_or_null_rcu(&rl, struct rnode, node);
		list_del_rcu(&n->node);
		if (n->id == 2) {
			kfree_rcu(n, rcu);
			r_order[r_n++] = 100; // kfree_rcu runs no callback
		} else {
			call_rcu(&n->rcu, r_cb);
		}
	}
	KT(r_n == 1, "callbacks ran before a grace period");
	rcu_barrier();
	KT(r_n == 4 && r_order[0] == 100 && r_order[1] == 1 &&
		   r_order[2] == 0 && r_order[3] == 3,
	   "callback order %d %d %d %d (%d)", r_order[0], r_order[1],
	   r_order[2], r_order[3], r_n);
	KT(test_rcu_cb_run - run0 == 4, "callbacks run %llu",
	   (unsigned long long)(test_rcu_cb_run - run0));
	{
		unsigned long c = get_state_synchronize_rcu();

		synchronize_rcu();
		KT(poll_state_synchronize_rcu(c), "a grace period passed");
	}
	return 0;
}

/* skb memory counters (copies and moved linear parts), for the TCP
 * transmit measurement. */
unsigned long long kt_skb_copies(void)
{
	skb_mem_stats_t m;

	skb_get_mem_stats(&m);
	return m.copy + m.expand;
}

unsigned long long kt_nl_frames(void)
{
	extern uint64_t g_nl_frames;

	return g_nl_frames;
}

/* Switch the non-linear receive mode of this instance (a test that wants
 * page-charged frames whatever TESTNET_NONLINEAR says). */
void kt_nl_set(int on)
{
	extern void glue_nl_set(int on);

	glue_nl_set(on);
}
