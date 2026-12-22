// LikeOS -- mprotect.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/ke/smp.h>
#include <kernel/fs/icache.h>
#include <kernel/mm/reserve.h>

static int64_t sys_mprotect_locked(uint64_t addr, uint64_t len, uint64_t prot)
{
	task_t *cur = sched_current();
	if (!cur) {
		return -ESRCH;
	}

	// Validate alignment
	if (addr & (PAGE_SIZE - 1)) {
		return -EINVAL;
	}

	/* Nothing to change.  Carried on, an empty range at an address inside
	 * a region still counted as overlapping it: the region was split there
	 * and the "covered" middle part became a record of length zero -- one
	 * that holds a reference to the region's file or buffer and that no
	 * unmap can ever find again.  JavaScriptCore asks for exactly this
	 * (protecting the unused tail of a reservation whose initial size is
	 * its maximum). */
	if (len == 0)
		return 0;
	/* Round up length to page boundary; a range that wraps past the top
	 * of the address space describes nothing. */
	if (len > ~0ULL - (PAGE_SIZE - 1))
		return -ENOMEM;
	uint64_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
	if (addr + pages * PAGE_SIZE <= addr)
		return -ENOMEM;

	/* A shared mapping of a descriptor not open for writing stays
	 * unwritable (mmap: no_write).  Decided over the whole range before
	 * anything changes. */
	if (prot & 0x2) { // PROT_WRITE
		task_t *mm = task_mm_owner(cur);
		uint64_t end = addr + pages * PAGE_SIZE;

		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			mmap_region_t *r = &mm->mmap_regions[i];

			if (r->in_use && r->no_write && end > r->start &&
			    addr < r->start + r->length)
				return -EACCES;
		}
	}

	/* Opening a reservation (kernel/mm/reserve.h): the anonymous
	 * PROT_NONE parts of the range that become accessible meet the check
	 * the mapping would have met at mmap() time had it been accessible
	 * then.  Decided over the whole range before anything changes. */
	{
		task_t *mm = task_mm_owner(cur);
		uint64_t end = addr + pages * PAGE_SIZE;
		uint64_t opening = 0;

		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			mmap_region_t *r = &mm->mmap_regions[i];

			if (!r->in_use)
				continue;
			opening += mm_reserve_opening(r->start, r->length,
						      r->prot, r->flags,
						      !r->file && !r->device,
						      addr, end, prot);
		}
		if (mm_reserve_check_open(opening,
					  mm_get_usable_pages() * PAGE_SIZE) < 0)
			return -ENOMEM;
	}

	/* The entry bits this protection gives a resident page.  PROT_NONE
	 * clears the user bit: the page stays the process's (its contents
	 * come back when it is opened again) but no user access reaches it. */
	uint64_t flags = mm_prot_pte_flags(prot);

	// Update page table entries
	uint64_t *pml4 = cur->pml4;
	if (!pml4) {
		return -EFAULT;
	}

	/* In a shared file mapping an entry's dirty bit is the only record
	 * of what was stored and is still to be written to the file
	 * (mm_region_writes_back), so the entries rebuilt below keep it. */
	bool keep_dirty = false;
	{
		task_t *mm = task_mm_owner(cur);
		uint64_t end = addr + pages * PAGE_SIZE;

		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			mmap_region_t *r = &mm->mmap_regions[i];

			if (mm_region_writes_back(r) && end > r->start &&
			    addr < r->start + r->length) {
				keep_dirty = true;
				break;
			}
		}
	}

	/* Keep the region records describing the protection the pages actually
	 * have -- including when the range covers only PART of a region, which
	 * has to SPLIT it.
	 *
	 * This used to honour a full-region cover only, leaving a partial
	 * mprotect to change the page tables while the record kept the old
	 * protection for the whole span.  Two things follow, and the second is
	 * expensive:
	 *
	 *   - a lazy page in the changed part faults in with the RECORD's
	 *     protection, undoing the mprotect;
	 *   - the record still looks like its neighbours, so mappings that are
	 *     no longer alike merge with each other.  A thread stack is exactly
	 *     this shape -- one mmap of guard+stack, then mprotect(PROT_NONE)
	 *     over the guard alone -- so every stack stayed one RW record and
	 *     each new one coalesced onto the last.  The region count then
	 *     stays flat while the mapped total climbs by a stack per thread,
	 *     which reads as a leak and hides the guard page from the records
	 *     entirely.
	 *
	 * Split into up to three: the part before the range keeps the old
	 * protection, the covered part takes the new one, and any tail keeps
	 * the old.  Out of slots, the region is left whole with its protection
	 * unchanged -- the page tables below are still updated, which is the
	 * same partial state as before, but it is now the rare failure case
	 * rather than the normal path. */
	{
		task_t *mm = task_mm_owner(cur);
		uint64_t end = addr + pages * PAGE_SIZE;

		for (uint32_t i = 0; i < mm->mmap_capacity; i++) {
			mmap_region_t *r = &mm->mmap_regions[i];
			uint64_t r_end;

			if (!r->in_use)
				continue;
			r_end = r->start + r->length;
			if (end <= r->start || addr >= r_end)
				continue; /* no overlap */

			if (addr <= r->start && end >= r_end) {
				/* The tracker counts writable records, and
				 * this one may just have become one or
				 * stopped being one. */
				mm_region_census(r, 0);
				r->prot = prot; /* whole region */
				mm_region_census(r, 1);
				continue;
			}

			/* Carve the tail off first, so `r' can then be trimmed
			 * to the head and the middle handled by the next loop
			 * iteration or by this one's own adjustment. */
			if (end < r_end) {
				size_t ridx = (size_t)(r - mm->mmap_regions);
				mmap_region_t *tail =
					mm_alloc_mmap_region(mm);

				/* Claiming a slot can grow -- and move -- the
				 * table, so the pointer is rebuilt. */
				r = &mm->mmap_regions[ridx];
				if (!tail)
					continue;
				*tail = *r;
				tail->start = end;
				tail->length = r_end - end;
				tail->offset = r->offset + (end - r->start);
				mm_region_ref_hold(tail);
				tail->in_use = true;
				r->length = end - r->start;
				r_end = end;
			}

			if (addr > r->start) {
				size_t ridx = (size_t)(r - mm->mmap_regions);
				mmap_region_t *mid =
					mm_alloc_mmap_region(mm);

				r = &mm->mmap_regions[ridx];
				if (!mid)
					continue;
				*mid = *r;
				mid->start = addr;
				mid->length = r_end - addr;
				mid->offset = r->offset + (addr - r->start);
				mid->prot = prot;
				/* Counted by the hold below, which sees the
				 * protection just assigned. */
				mm_region_ref_hold(mid);
				mid->in_use = true;
				r->length = addr - r->start;
			} else {
				mm_region_census(r, 0);
				r->prot = prot;
				mm_region_census(r, 1);
			}
		}
	}

	/* Every resident page of the range takes the new protection.  Pages
	 * that are not resident get it from the region record when they are
	 * faulted in.  Unpopulated page-table subtrees are stepped over, so a
	 * reservation of a terabyte costs a handful of walks. */
	uint64_t end_va = addr + pages * PAGE_SIZE;

	for (uint64_t vaddr = mm_pt_next_table(pml4, addr, end_va);
	     vaddr < end_va;
	     vaddr = mm_pt_next_table(pml4, vaddr + PAGE_SIZE, end_va)) {
		uint64_t page_flags = flags;

		// Get current PTE
		uint64_t phys = mm_get_physical_address_from_pml4(pml4, vaddr);
		if (phys == 0) {
			// Page not mapped
			continue;
		}

		/* Device MMIO PTEs (/dev/fb0): the marker and caching bits
		 * must survive protection changes — losing PAGE_DEVICE would
		 * make a later unmap free BAR memory into the allocator. */
		{
			uint64_t *pte =
				mm_get_page_table_from_pml4(pml4, vaddr, false);
			if (pte && (*pte & PAGE_DEVICE)) {
				page_flags |= PAGE_DEVICE |
					      (*pte & (PAGE_WRITE_THROUGH |
						       PAGE_CACHE_DISABLE));
				/* An entry whose write bit the dirty tracker
				 * is holding keeps that state: the bit is the
				 * tracker's to give back (through the write
				 * fault, which records the page first), not
				 * this call's.  Restoring it here would let
				 * writes through with nothing recording them. */
				if ((*pte & PAGE_DIRTY_TRACKED) &&
				    !(*pte & PAGE_WRITABLE)) {
					page_flags |= PAGE_DIRTY_TRACKED;
					page_flags &= ~(uint64_t)PAGE_WRITABLE;
				} else if (*pte & PAGE_DIRTY_TRACKED) {
					page_flags |= PAGE_DIRTY_TRACKED;
				}
			}
		}

		if (keep_dirty) {
			uint64_t *pte =
				mm_get_page_table_from_pml4(pml4, vaddr, false);

			if (pte && !(*pte & PAGE_DEVICE) && (*pte & PAGE_DIRTY))
				page_flags |= PAGE_DIRTY;
		}

		/* Write permission on a page of a private mapping that is not
		 * this mapping's alone -- copy-on-write after fork, or a page
		 * of the page cache that a private file mapping maps -- is
		 * granted the way a write fault grants it: the entry stays
		 * read-only, marked copy-on-write, and the first write copies
		 * the page.  Setting the write bit directly would let this
		 * process write into a frame others still map (the other side
		 * of a fork, every process using the same library page, the
		 * cached file itself).  Taking write permission away also
		 * takes the copy-on-write mark: such a page must fault, not be
		 * copied, when written. */
		if ((page_flags & PAGE_WRITABLE) && !(page_flags & PAGE_DEVICE)) {
			uint64_t *pte =
				mm_get_page_table_from_pml4(pml4, vaddr, false);
			mmap_region_t *pr =
				mm_find_mmap_region(task_mm_owner(cur), vaddr);
			int shared_map = pr && (pr->flags & MAP_SHARED);

			if (pte && !shared_map &&
			    ((*pte & PAGE_COW) ||
			     mm_get_page_refcount(phys & ~0xFFFULL) > 1))
				page_flags = (page_flags & ~PAGE_WRITABLE) |
					     PAGE_COW;
		}

		// Remap with new protection
		if (keep_dirty && !(page_flags & PAGE_DEVICE)) {
			/* Exchanged, not stored: a write on another CPU may
			 * set the dirty bit between the look above and the
			 * rewrite, and that bit is the only record of the
			 * store that the file still has to get. */
			uint64_t *pte =
				mm_get_page_table_from_pml4(pml4, vaddr, false);

			if (pte) {
				uint64_t ov = __atomic_exchange_n(
					pte, (phys & ~0xFFFULL) | page_flags,
					__ATOMIC_SEQ_CST);

				if (ov & PAGE_DIRTY)
					__atomic_fetch_or(pte, PAGE_DIRTY,
							  __ATOMIC_SEQ_CST);
				continue;
			}
		}
		mm_map_page_in_address_space(pml4, vaddr, phys, page_flags);
	}

	// Flush TLB for modified pages on local CPU
	// Use virt_to_phys() for the PML4 pointer itself (not mm_get_physical_address)
	// "memory": the entry updates above must be in the tables before the
	// reload, not merely before it in the source.
	__asm__ volatile("mov %0, %%cr3" : : "r"(virt_to_phys(pml4)) : "memory");

	// TLB shootdown: threads sharing this address space (CLONE_VM) may be running
	// on other CPUs with stale TLB entries.  Only those CPUs can be: wait
	// for them, not for every CPU of the machine.
	smp_tlb_shootdown_mm_sync(virt_to_phys(pml4));

	return 0;
}

int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
	RUN_WRITE_LOCKED(sys_mprotect_locked(addr, len, prot));
}
