// LikeOS -- mremap(2): resize or move a mapping without copying pages.
//
// A growing heap or hash table wants more address space at the same place
// if that is free, and somewhere else otherwise -- either way keeping the
// pages it already has rather than copying them.  Growing in place extends
// the region record; moving carries the page-table entries over to the new
// address one by one and unlinks them from the old, so the physical pages
// change address without ever being touched.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/smp.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h>

#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2
#define MREMAP_DONTUNMAP 4

/* Carry [old, old+len) to `new': every present PTE is re-created at the
 * new address with the same bits and cleared at the old one.  Pages that
 * were never faulted in stay absent, which the new region's `lazy' flag
 * accounts for.  False: no memory for page tables, and every page is back
 * where it was. */
static bool move_ptes(task_t *cur, uint64_t old, uint64_t new, uint64_t len)
{
	/* Unpopulated page-table subtrees of the source are stepped over. */
	for (uint64_t off = mm_pt_next_table(cur->pml4, old, old + len) - old;
	     off < len;
	     off = mm_pt_next_table(cur->pml4, old + off + PAGE_SIZE,
				    old + len) - old) {
		uint64_t *pte =
			mm_get_page_table_from_pml4(cur->pml4, old + off, false);

		if (!pte || !(*pte & PAGE_PRESENT))
			continue;
		uint64_t entry = *pte;

		if (!mm_set_page_in_address_space(cur->pml4, new + off,
						  entry & PTE_ADDR_MASK,
						  entry & ~PTE_ADDR_MASK)) {
			move_ptes(cur, new, old, off);
			return false;
		}
		*pte = 0;
	}
	/* Both ranges changed on every CPU running this address space. */
	smp_tlb_shootdown_mm_sync(virt_to_phys(cur->pml4));
	return true;
}

static int64_t sys_mremap_locked(uint64_t old_addr, uint64_t old_size,
				 uint64_t new_size, uint64_t flags,
				 uint64_t new_addr)
{
	task_t *cur = task_mm_owner(sched_current());

	if (!cur)
		return -EFAULT;
	if (flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP))
		return -EINVAL;
	if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE))
		return -EINVAL;
	if ((flags & MREMAP_DONTUNMAP) && !(flags & MREMAP_MAYMOVE))
		return -EINVAL;
	if (old_addr & (PAGE_SIZE - 1))
		return -EINVAL;
	if (old_addr >= TASK_SIZE || old_size > TASK_SIZE - old_addr)
		return -EFAULT;
	if (new_size > TASK_SIZE)
		return -ENOMEM;
	old_size = PAGE_ALIGN(old_size);
	new_size = PAGE_ALIGN(new_size);
	if (new_size == 0)
		return -EINVAL;

	mmap_region_t *r = mm_find_mmap_region(cur, old_addr);

	if (!r || r->start > old_addr)
		return -EFAULT;
	/* The range must lie within one record (a split record is two
	 * mappings as far as this call is concerned). */
	if (old_size && old_addr + old_size > r->start + r->length)
		return -EFAULT;
	if (r->device)
		return -EINVAL; /* device windows do not move */
	if ((flags & MREMAP_DONTUNMAP) && (r->file || (r->flags & MAP_SHARED)))
		return -EINVAL;

	/* The size the mapping grows to meets the bounds a new mapping of
	 * that size would (kernel/mm/reserve.h): a reservation stays a
	 * reservation, an accessible anonymous mapping may not outgrow the
	 * machine. */
	if (new_size > old_size &&
	    mm_reserve_check_mmap(new_size, r->prot, r->flags, !r->file,
				  mm_get_usable_pages() * PAGE_SIZE) < 0)
		return -ENOMEM;

	/* Shrinking in place: give back the tail. */
	if (!(flags & MREMAP_FIXED) && new_size <= old_size) {
		if (new_size < old_size &&
		    mm_unmap_range_and_regions(cur, old_addr + new_size,
					       old_size - new_size) < 0)
			return -ENOMEM;
		return (int64_t)old_addr;
	}

	uint64_t grow = new_size - old_size;

	/* Growing in place: the record ends at old_addr+old_size and the
	 * space beyond it is unclaimed. */
	if (!(flags & MREMAP_FIXED) &&
	    old_addr + old_size == r->start + r->length &&
	    user_range_valid(old_addr, new_size) &&
	    mm_range_is_free(cur, old_addr + old_size, old_addr + new_size) &&
	    !meets_stack_guard(cur, old_addr + old_size, old_addr + new_size)) {
		mm_region_resize(cur, r, r->start, r->length + grow);
		/* The new tail has no pages: it must be demand-faulted. */
		r->lazy = true;
		mm_merge_region_neighbours(cur, r);
		return (int64_t)old_addr;
	}

	if (!(flags & MREMAP_MAYMOVE))
		return -ENOMEM;

	/* Moving.  Pick the destination. */
	uint64_t dest;

	if (flags & MREMAP_FIXED) {
		if (new_addr & (PAGE_SIZE - 1))
			return -EINVAL;
		if (!user_range_valid(new_addr, new_size))
			return -EINVAL;
		if (new_addr < old_addr + old_size && old_addr < new_addr + new_size)
			return -EINVAL; /* overlaps the source */
		if (mm_unmap_range_and_regions(cur, new_addr, new_size) < 0)
			return -ENOMEM;
		dest = new_addr;
	} else {
		/* The top-down first fit sys_mmap uses (kernel/mm/mmap.c).
		 * The source range is still recorded while the destination is
		 * chosen, so the two can never overlap. */
		dest = mmap_find_gap(cur, new_size);
		if (!dest)
			return -ENOMEM;
		if (dest < cur->mmap_base)
			cur->mmap_base = dest;
	}

	/* When the source ends inside its record, what follows it needs one of
	 * its own.  Now, while there is a way back. */
	bool unmap_old = old_size && !(flags & MREMAP_DONTUNMAP);

	if (unmap_old && !mm_region_split(cur, old_addr + old_size))
		return -ENOMEM;

	/* A fresh record for the destination, carrying the source's
	 * attributes; claimed only now, after the teardown above, for the
	 * reason sys_mmap gives. */
	mmap_region_t *nr = mm_alloc_mmap_region(cur);

	if (!nr) {
		mm_merge_regions_in(cur, old_addr, old_addr + old_size);
		return -ENOMEM;
	}
	/* mm_alloc_mmap_region may have grown the table; re-find the source. */
	r = mm_find_mmap_region(cur, old_addr);
	if (!r)
		return -EFAULT;

	nr->start = dest;
	nr->length = new_size;
	nr->prot = r->prot;
	nr->flags = r->flags;
	nr->fd = r->fd;
	nr->offset = r->offset + (old_addr - r->start);
	nr->lazy = true; /* any part not carried over faults on demand */
	nr->file = r->file;
	nr->no_write = r->no_write;
	nr->wb_file = r->wb_file;
	nr->device = false;
	nr->device_phys = 0;
	nr->dev_obj = NULL;
	mm_region_ref_hold(nr);
	mm_region_insert(cur, nr);

	uint64_t carry = old_size < new_size ? old_size : new_size;

	if (!move_ptes(cur, old_addr, dest, carry)) {
		mm_unmap_range_and_regions(cur, dest, new_size);
		mm_merge_regions_in(cur, old_addr, old_addr + old_size);
		return -ENOMEM;
	}

	/* The source range: gone (its PTEs are already cleared, so only the
	 * record is released), or kept as an empty mapping with
	 * MREMAP_DONTUNMAP. */
	if (unmap_old)
		mm_unmap_range_and_regions(cur, old_addr, old_size);
	else if (old_size)
		r->lazy = true;
	mm_merge_regions_in(cur, dest, dest + new_size);

	return (int64_t)dest;
}

int64_t sys_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size,
		   uint64_t flags, uint64_t new_addr)
{
	RUN_WRITE_LOCKED(sys_mremap_locked(old_addr, old_size, new_size, flags,
					   new_addr));
}
