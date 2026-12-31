/*
 * The search tree over a process's region table.
 *
 * The records of a process's mappings are slots of one array
 * (task_t::mmap_regions), found by index and copied as one block at fork.  The
 * ones in use are at the same time the nodes of a balanced tree ordered by
 * address, linked by slot number, so that the copy needs no repair.  Every
 * node knows the lowest and the highest address of the records below it and
 * the largest gap between them: finding the record of an address, its
 * neighbours, and the highest gap that is large enough all take one walk down
 * or up the tree, however many mappings there are.
 *
 * Rules:
 *   - A record is in the tree exactly while it is in use.  Only the functions
 *     here change that, and the start and the length of a record in use.
 *   - Records never overlap, and none is empty.
 *   - Everything that changes the tree holds the address space's lock for
 *     writing (or is the only one that knows the table: exec, fork).  A search
 *     holds it for reading.  A search without it (a dying process, a crash
 *     report) may miss a record, but it ends: it is bounded by the depth.
 *   - mm_alloc_mmap_region() may move the whole table.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_MM_REGIONS_H
#define _KERNEL_MM_REGIONS_H

#include <kernel/ke/sched.h>

/* More than the depth of a tree of TASK_MAX_MMAP records (1.44 log2 n). */
#define MM_REGION_DEPTH 32

/* Slot numbers count from 1: 0 is "none", so a zeroed table is an empty
 * tree. */
static inline mmap_region_t *mm_region_slot(const task_t *t, uint32_t ref)
{
	return ref && ref <= t->mmap_capacity ? t->mmap_regions + ref - 1 :
						NULL;
}

static inline uint32_t mm_region_ref(const task_t *t, const mmap_region_t *r)
{
	return (uint32_t)(r - t->mmap_regions) + 1;
}

static inline uint64_t mm_region_end(const mmap_region_t *r)
{
	return r->start + r->length;
}

/* An empty table: whatever is in the slots is of no meaning any more. */
void mm_regions_reset(task_t *t);

/* Put a record that mm_alloc_mmap_region() gave out, with start and length
 * filled in, into use. */
void mm_region_insert(task_t *t, mmap_region_t *r);
/* Take one out of use; its slot is free again.  What the record holds is
 * released before (mm_region_ref_drop()). */
void mm_region_remove(task_t *t, mmap_region_t *r);
/* Give a record in use another range that lies between its neighbours. */
void mm_region_resize(task_t *t, mmap_region_t *r, uint64_t start,
		      uint64_t length);
/* Insert `tail', a new record, and shorten `r' to where it begins: it has the
 * end of the range of `r'. */
void mm_region_cut(task_t *t, mmap_region_t *r, mmap_region_t *tail);
/* The opposite: remove `next', which begins where `r' ends, and make `r'
 * longer by it. */
void mm_region_join(task_t *t, mmap_region_t *r, mmap_region_t *next);

/* The record with the lowest address, and the ones beside one; NULL: none. */
mmap_region_t *mm_region_first(const task_t *t);
mmap_region_t *mm_region_next(const task_t *t, const mmap_region_t *r);
mmap_region_t *mm_region_prev(const task_t *t, const mmap_region_t *r);
/* The lowest record that ends above `addr': the one `addr' lies in, or the
 * next one above it.  From the tree. */
mmap_region_t *mm_region_search(task_t *t, uint64_t addr);

/* The same.  The record that answered last time is tried first: faults and
 * system calls come in runs. */
static inline mmap_region_t *mm_region_from(task_t *t, uint64_t addr)
{
	mmap_region_t *r = mm_region_slot(t, t->mmap_hint);

	if (r && r->in_use && addr >= r->start && addr < mm_region_end(r))
		return r;
	return mm_region_search(t, addr);
}

/* No record has a byte in [start, end)? */
static inline bool mm_range_is_free(task_t *t, uint64_t start, uint64_t end)
{
	const mmap_region_t *r = mm_region_from(t, start);

	return !r || r->start >= end;
}

/* The highest address at which `length' bytes are free, all of them at or
 * above `floor' and below `ceiling'; 0 if there is none. */
uint64_t mm_region_gap_below(const task_t *t, uint64_t ceiling,
			     uint64_t floor, uint64_t length);

#endif /* _KERNEL_MM_REGIONS_H */
