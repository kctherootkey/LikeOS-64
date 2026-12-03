// LikeOS kernel - use counts of pages shared between drivers and the
// network stack
//
// A receive buffer a device wrote into is often a page (or a block of
// 2^order pages) that a driver hands to the network stack as a fragment
// of a packet (an skb page fragment, kernel/net/skb.h): the packet, its
// clones, and the driver may all hold the page for a while, and the last
// one to let go must give it back -- to the page allocator, or to the
// page pool it came from.  This is the registry that counts those uses.
//
// A page block is named by the direct-map address of its first byte
// (struct page * is that address; nothing is read through the type).  Its
// owner registers it with a record it provides (struct page_use, which the
// registry links into a hash table) and a release function:
//   * page_use_add() registers the block with a use count of one (the
//     owner's);
//   * page_use_get()/page_use_put() take and drop uses; any context, hard
//     interrupts included, no sleeping;
//   * when the count reaches zero the release function runs, in the
//     context of the last page_use_put():
//       - a block added with `keep' == 0 (an ordinary allocation) is
//         unregistered first; the release frees the pages and the record;
//       - a block added with `keep' != 0 (a page pool's page) stays
//         registered at count zero; the release recycles it (page_use_get
//         starts its next life) or ends it with page_use_remove() and
//         frees it.  A put on such a block at count zero is a bug (WARN,
//         ignored);
//     so the release function must be callable with interrupts disabled:
//     it may take interrupts-off spinlocks and free physical pages, and
//     must defer anything that needs interrupts on (the slab allocator);
//   * page_use_remove() unregisters a block (its owner, at count zero);
//   * page_use_find()/page_use_count() look a block up (diagnostics,
//     tests, and telling a registered buffer from a heap one).
// Lookups take a per-bucket spinlock with interrupts disabled (64 locks,
// striped by bucket): no global lock is taken per packet.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_MM_PAGE_USE_H
#define KERNEL_MM_PAGE_USE_H

#include <kernel/uapi/types.h>

struct page; // a page block, named by its direct-map address

struct page_use {
	struct page_use *next; // hash chain (the registry's)
	struct page *page; // the block's first byte
	int32_t ref; // uses
	uint16_t order; // 2^order pages
	uint16_t keep; // stays registered at count zero
	void (*release)(struct page *page, struct page_use *u);
	void *arg; // the owner's
};

/* Register `page' (2^order pages) with record `u' and a use count of one.
 * `release' runs when the count reaches zero (see above).  0, or -EINVAL
 * (NULL arguments, an address that is not page aligned) or -EEXIST (the
 * block is registered already).  Any context. */
int page_use_add(struct page_use *u, struct page *page, unsigned int order,
		 int keep, void (*release)(struct page *page,
					   struct page_use *u),
		 void *arg);
/* Unregister `page': its record, or NULL when it was not registered.  A
 * block still in use is unregistered all the same (WARN).  Any
 * context. */
struct page_use *page_use_remove(struct page *page);
/* Take a use.  Any context. */
void page_use_get(struct page *page);
/* Drop a use; the last one runs the release.  Any context. */
void page_use_put(struct page *page);
/* The record of a registered block, NULL otherwise (no use taken: only
 * as stable as the caller's own use of the block).  Any context. */
struct page_use *page_use_find(const struct page *page);
/* The use count of a registered block, 0 when it is not registered. */
int page_use_count(const struct page *page);

#endif // KERNEL_MM_PAGE_USE_H
