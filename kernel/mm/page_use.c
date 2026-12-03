// LikeOS kernel - use counts of shared pages (see kernel/mm/page_use.h)
//
// A hash table of the owners' records, keyed by the block's address, with
// one spinlock per stripe of buckets (taken with interrupts disabled:
// puts come from every context).  The release runs after the lock is
// dropped.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/mm/page_use.h>
#include <kernel/ke/sched.h> // spinlock_t
#include <kernel/ke/syscall.h> // EINVAL, EEXIST
#include <kernel/uapi/bug.h>
#include <kernel/io/console.h> // kprintf (WARN)

#define PU_BUCKETS 1024
#define PU_LOCKS 64
#define PU_PAGE_SHIFT 12

static struct page_use *pu_hash[PU_BUCKETS];
static spinlock_t pu_locks[PU_LOCKS] = {
	[0 ... PU_LOCKS - 1] = SPINLOCK_INIT("page_use")
};

static unsigned int pu_bucket(const struct page *page)
{
	uint64_t pfn = (uint64_t)(unsigned long)page >> PU_PAGE_SHIFT;

	/* Fibonacci hashing of the page number (consecutive pages spread
	 * over the table). */
	return (unsigned int)((pfn * 0x9E3779B97F4A7C15ULL) >> 54) &
	       (PU_BUCKETS - 1);
}

static spinlock_t *pu_lock_of(unsigned int bucket)
{
	return &pu_locks[bucket % PU_LOCKS];
}

/* The link that points at `page''s record (lock held), NULL if none. */
static struct page_use **pu_slot(unsigned int bucket, const struct page *page)
{
	for (struct page_use **pp = &pu_hash[bucket]; *pp; pp = &(*pp)->next)
		if ((*pp)->page == page)
			return pp;
	return NULL;
}

int page_use_add(struct page_use *u, struct page *page, unsigned int order,
		 int keep, void (*release)(struct page *page,
					   struct page_use *u),
		 void *arg)
{
	unsigned int b;
	uint64_t f;

	if (!u || !page || !release ||
	    ((unsigned long)page & ((1u << PU_PAGE_SHIFT) - 1)))
		return -EINVAL;
	u->page = page;
	u->ref = 1;
	u->order = (uint16_t)order;
	u->keep = keep ? 1 : 0;
	u->release = release;
	u->arg = arg;
	b = pu_bucket(page);
	spin_lock_irqsave(pu_lock_of(b), &f);
	if (pu_slot(b, page)) {
		spin_unlock_irqrestore(pu_lock_of(b), f);
		return -EEXIST;
	}
	u->next = pu_hash[b];
	pu_hash[b] = u;
	spin_unlock_irqrestore(pu_lock_of(b), f);
	return 0;
}

struct page_use *page_use_remove(struct page *page)
{
	unsigned int b = pu_bucket(page);
	struct page_use **pp, *u = NULL;
	uint64_t f;

	spin_lock_irqsave(pu_lock_of(b), &f);
	pp = pu_slot(b, page);
	if (pp) {
		u = *pp;
		*pp = u->next;
		u->next = NULL;
	}
	spin_unlock_irqrestore(pu_lock_of(b), f);
	WARN_RATELIMIT(u && u->ref > 0, "page_use: page %p unregistered in use",
		  page);
	return u;
}

void page_use_get(struct page *page)
{
	unsigned int b = pu_bucket(page);
	struct page_use **pp;
	uint64_t f;

	spin_lock_irqsave(pu_lock_of(b), &f);
	pp = pu_slot(b, page);
	if (pp)
		(*pp)->ref++;
	spin_unlock_irqrestore(pu_lock_of(b), f);
	WARN_RATELIMIT(!pp, "page_use: get of unregistered page %p", page);
}

void page_use_put(struct page *page)
{
	unsigned int b = pu_bucket(page);
	struct page_use **pp, *u = NULL;
	uint64_t f;

	spin_lock_irqsave(pu_lock_of(b), &f);
	pp = pu_slot(b, page);
	if (!pp) {
		spin_unlock_irqrestore(pu_lock_of(b), f);
		WARN_RATELIMIT(1, "page_use: put of unregistered page %p", page);
		return;
	}
	u = *pp;
	if (u->ref <= 0) {
		/* a put without a use: an owner's free (recycled) block */
		spin_unlock_irqrestore(pu_lock_of(b), f);
		WARN_RATELIMIT(1, "page_use: put of an unused page %p", page);
		return;
	}
	if (--u->ref > 0) {
		spin_unlock_irqrestore(pu_lock_of(b), f);
		return;
	}
	if (!u->keep) {
		*pp = u->next;
		u->next = NULL;
	}
	spin_unlock_irqrestore(pu_lock_of(b), f);
	u->release(page, u);
}

struct page_use *page_use_find(const struct page *page)
{
	unsigned int b = pu_bucket(page);
	struct page_use **pp;
	uint64_t f;

	spin_lock_irqsave(pu_lock_of(b), &f);
	pp = pu_slot(b, page);
	spin_unlock_irqrestore(pu_lock_of(b), f);
	return pp ? *pp : NULL;
}

int page_use_count(const struct page *page)
{
	unsigned int b = pu_bucket(page);
	struct page_use **pp;
	int ref = 0;
	uint64_t f;

	spin_lock_irqsave(pu_lock_of(b), &f);
	pp = pu_slot(b, page);
	if (pp)
		ref = (*pp)->ref;
	spin_unlock_irqrestore(pu_lock_of(b), f);
	return ref;
}
