/*
 * LikeOS -- address-space reservations: what a mapping costs, walking page
 * tables that are mostly absent, what resident memory counts as, and how
 * much a process weighs when memory runs out.
 *
 * A reservation is a private mapping nobody can touch yet (PROT_NONE): a
 * language runtime's heap cage, an allocator's pools, a JIT's code area.
 * It is address space and nothing else -- no page, no page table -- until a
 * part of it is made accessible with mprotect() and then touched.  So:
 *
 *   - a reservation is not checked against the machine's memory, and may be
 *     far larger than an accessible mapping (MM_RESERVE_MAX against
 *     MM_ACCESS_MAX);
 *   - the check an accessible anonymous mapping gets at mmap() time (no
 *     single mapping larger than all the RAM there is) is made instead when
 *     mprotect() opens a reservation up, over the part being opened;
 *   - pages are charged when they are faulted in, as for any lazy mapping.
 *
 * The per-page loops over such ranges (munmap, mprotect, mremap) step over
 * page-table subtrees that do not exist (mm_pt_next_table()), so a range of
 * a terabyte with a few pages in it costs a few walks, not 2^28 of them.
 *
 * Pure: no locks, no kernel services, so host/test-mmreserve.sh compiles this
 * very file.  MM_PT_TABLE() turns a table entry into a pointer to the table
 * it names; the kernel's definition goes through the direct map.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef KERNEL_MM_RESERVE_H
#define KERNEL_MM_RESERVE_H

/* Largest accessible mapping one call may make. */
#define MM_ACCESS_MAX (64ULL << 30)
/* Largest private PROT_NONE reservation one call may make: a 1 TB cage
 * plus the guard regions placed around it, with room to spare, still a
 * small part of the 128 TB user half. */
#define MM_RESERVE_MAX (2ULL << 40)

/* The PTE of a resident page whose mapping allows no access at all.  The
 * user bit is clear, so every user access faults; this software bit (one
 * the processor ignores) says the page still belongs to the process --
 * fork shares it copy-on-write and teardown releases it like any other
 * user page -- and that no fault on it may be resolved. */
#define PAGE_PROT_NONE (1ULL << 52)

static inline int mm_prot_accessible(uint64_t prot)
{
	return (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) != 0;
}

/* Is a mapping of this kind a reservation (address space only)? */
static inline int mm_is_reservation(uint64_t prot, uint64_t flags)
{
	return !mm_prot_accessible(prot) && !(flags & MAP_SHARED);
}

/* Does an accessible mapping of this kind count against the machine's
 * memory?  Anonymous memory does, unless the caller said MAP_NORESERVE;
 * a file mapping is backed by its file. */
static inline int mm_is_charged(uint64_t flags, int anonymous)
{
	return anonymous && !(flags & MAP_NORESERVE);
}

/* May one mmap() of `length' bytes (already page-rounded) be made?
 * `ram' is the machine's usable memory in bytes (0: unknown).
 * 0 or -ENOMEM. */
static inline int mm_reserve_check_mmap(uint64_t length, uint64_t prot,
					uint64_t flags, int anonymous,
					uint64_t ram)
{
	if (mm_is_reservation(prot, flags))
		return length > MM_RESERVE_MAX ? -ENOMEM : 0;
	if (length > MM_ACCESS_MAX)
		return -ENOMEM;
	if (mm_is_charged(flags, anonymous) && ram && length > ram)
		return -ENOMEM;
	return 0;
}

/* mprotect() opening `opening' bytes of charged reservations (the sum over
 * the regions it makes accessible that were PROT_NONE): the same bound the
 * mapping would have met had it been made accessible to begin with.
 * 0 or -ENOMEM. */
static inline int mm_reserve_check_open(uint64_t opening, uint64_t ram)
{
	if (opening > MM_ACCESS_MAX)
		return -ENOMEM;
	if (ram && opening > ram)
		return -ENOMEM;
	return 0;
}

/* How much of a region [r_start, r_start + r_len) with protection r_prot
 * and flags r_flags an mprotect() of [addr, end) to protection `prot'
 * opens up: the overlap, when the region is a charged anonymous
 * reservation (`anon': no file, no device behind it) and `prot' makes it
 * accessible; 0 otherwise.  Summed over the regions of the range and handed
 * to mm_reserve_check_open(). */
static inline uint64_t mm_reserve_opening(uint64_t r_start, uint64_t r_len,
					  uint64_t r_prot, uint64_t r_flags,
					  int anon, uint64_t addr, uint64_t end,
					  uint64_t prot)
{
	uint64_t lo, hi;

	if (!anon || !mm_prot_accessible(prot) || mm_prot_accessible(r_prot) ||
	    !mm_is_charged(r_flags, anon))
		return 0;
	if (end <= r_start || addr >= r_start + r_len)
		return 0;
	lo = addr > r_start ? addr : r_start;
	hi = end < r_start + r_len ? end : r_start + r_len;
	return hi - lo;
}

/* The bits a resident user page gets for protection `prot'.  The caller
 * adds what belongs to the page rather than to the protection (device,
 * caching and dirty-tracking bits, the dirty bit, copy-on-write). */
static inline uint64_t mm_prot_pte_flags(uint64_t prot)
{
	uint64_t f = PAGE_PRESENT;

	if (!mm_prot_accessible(prot))
		return f | PAGE_NO_EXECUTE | PAGE_PROT_NONE;
	f |= PAGE_USER;
	if (prot & PROT_WRITE)
		f |= PAGE_WRITABLE;
	if (!(prot & PROT_EXEC))
		f |= PAGE_NO_EXECUTE;
	return f;
}

/* The first address in [va, end) whose last-level table exists -- one that
 * can have a resident page -- or `end'.  A large page counts as one.  Used
 * to step over the unpopulated parts of a range instead of looking every
 * page of it up.  Page-table pages of a live address space are never freed
 * (only at its destruction), so a table found here stays. */
#ifndef MM_PT_TABLE
#define MM_PT_TABLE(e) ((const uint64_t *)phys_to_virt((e) & PTE_ADDR_MASK))
#endif

static inline uint64_t mm_pt_next_table(const uint64_t *pml4, uint64_t va,
					uint64_t end)
{
	va &= ~(uint64_t)(PAGE_SIZE - 1);
	while (va < end) {
		uint64_t e = pml4[(va >> 39) & 0x1FF];
		uint64_t step, next;

		if (!(e & PAGE_PRESENT)) {
			step = 1ULL << 39;
		} else {
			e = MM_PT_TABLE(e)[(va >> 30) & 0x1FF];
			if (!(e & PAGE_PRESENT)) {
				step = 1ULL << 30;
			} else if (e & PAGE_SIZE_FLAG) {
				return va;
			} else {
				e = MM_PT_TABLE(e)[(va >> 21) & 0x1FF];
				if (!(e & PAGE_PRESENT))
					step = 1ULL << 21;
				else
					return va;
			}
		}
		next = (va & ~(step - 1)) + step;
		if (next <= va)
			return end; /* wrapped past the top */
		va = next;
	}
	return end;
}

/* The entry that maps `va': the last-level entry, or the large-page entry
 * covering it; NULL when a table on the way down to it does not exist.
 * `*bytes' (may be NULL) is the size the entry maps.  Read without a lock:
 * tables of a live address space stay (see above). */
static inline const uint64_t *mm_pt_leaf(const uint64_t *pml4, uint64_t va,
					 uint64_t *bytes)
{
	const uint64_t *t = pml4;
	uint64_t e = t[(va >> 39) & 0x1FF];

	if (!(e & PAGE_PRESENT))
		return NULL;
	t = MM_PT_TABLE(e);
	e = t[(va >> 30) & 0x1FF];
	if (!(e & PAGE_PRESENT))
		return NULL;
	if (e & PAGE_SIZE_FLAG) {
		if (bytes)
			*bytes = 1ULL << 30;
		return &t[(va >> 30) & 0x1FF];
	}
	t = MM_PT_TABLE(e);
	e = t[(va >> 21) & 0x1FF];
	if (!(e & PAGE_PRESENT))
		return NULL;
	if (e & PAGE_SIZE_FLAG) {
		if (bytes)
			*bytes = 1ULL << 21;
		return &t[(va >> 21) & 0x1FF];
	}
	t = MM_PT_TABLE(e);
	if (bytes)
		*bytes = PAGE_SIZE;
	return &t[(va >> 12) & 0x1FF];
}

/* Is `e' the entry of a resident page no access may reach (PROT_NONE)?
 * The kernel itself is not stopped by the cleared user bit, so whatever
 * it reads or writes for the process has to ask this first. */
static inline int mm_pte_prot_none(uint64_t e)
{
	return (e & PAGE_PRESENT) && (e & PAGE_PROT_NONE);
}

/* How much of [addr, addr + len) lies before the first resident PROT_NONE
 * page of the tables under `pml4': `len' when there is none.  Pages that
 * are not resident are not judged here (the caller resolves them, or the
 * access faults).  The range is a user one, already checked not to wrap. */
static inline uint64_t mm_prot_none_prefix(const uint64_t *pml4, uint64_t addr,
					   uint64_t len)
{
	uint64_t end = addr + len, p;

	if (!len)
		return 0;
	p = mm_pt_next_table(pml4, addr, end);
	while (p < end) {
		const uint64_t *e = mm_pt_leaf(pml4, p, NULL);

		if (e && mm_pte_prot_none(*e))
			return p > addr ? p - addr : 0;
		p = mm_pt_next_table(pml4, (p & ~(uint64_t)(PAGE_SIZE - 1)) +
						   PAGE_SIZE, end);
	}
	return len;
}

/* ---- what resident memory counts as (/proc/<pid>/smaps_rollup) ----------
 *
 * The page tables and the frames' holder counts are what the kernel has: an
 * entry's dirty and accessed bits, and how many holders a frame has.  A
 * frame of a private file mapping that is still the file's cached page is
 * also held by the page cache, which is not another process mapping it, so
 * that one holder is not counted as a sharer. */
struct mm_rollup {
	uint64_t rss; /* bytes resident */
	uint64_t pss; /* proportional share, in bytes << MM_PSS_SHIFT */
	uint64_t pss_dirty, pss_anon, pss_file;
	uint64_t shared_clean, shared_dirty;
	uint64_t private_clean, private_dirty;
	uint64_t accessed, anonymous; /* accessed: smaps' "Referenced:" */
};

#define MM_PSS_SHIFT 12

/* Count one resident entry `e' mapping `bytes' (a page, or a large page)
 * whose frame has `refs' holders.  `file': it belongs to a file mapping
 * (anything else is anonymous memory); `cached': a private file mapping,
 * where a read-only entry may be the cache's own frame. */
static inline void mm_rollup_add(struct mm_rollup *ro, uint64_t e,
				 uint64_t bytes, unsigned refs, int file,
				 int cached)
{
	/* A private copy made by a write (writable, no longer copy-on-write)
	 * is the process's anonymous memory, whatever mapping it is in. */
	int copied = (e & PAGE_WRITABLE) && !(e & PAGE_COW);
	int anon = !file || (cached && copied);
	unsigned mappers = refs ? refs : 1;
	int dirty = (e & PAGE_DIRTY) != 0;
	uint64_t share;

	if (file && cached && !copied && mappers > 1)
		mappers--; /* the page cache's own hold */
	share = (bytes << MM_PSS_SHIFT) / mappers;
	ro->rss += bytes;
	ro->pss += share;
	if (dirty)
		ro->pss_dirty += share;
	if (anon) {
		ro->pss_anon += share;
		ro->anonymous += bytes;
	} else {
		ro->pss_file += share;
	}
	if (mappers > 1) {
		if (dirty)
			ro->shared_dirty += bytes;
		else
			ro->shared_clean += bytes;
	} else {
		if (dirty)
			ro->private_dirty += bytes;
		else
			ro->private_clean += bytes;
	}
	if (e & PAGE_ACCESSED)
		ro->accessed += bytes;
}

/* ---- out of memory ----------------------------------------------------------
 *
 * How strongly a process is preferred as the victim when memory runs out:
 * what it has resident, moved by its oom_score_adj (-1000..1000) in
 * thousandths of all the memory there is -- +1000 puts it ahead of any
 * other, -1000 takes it out of the choice altogether (0 is returned).
 * Never below 1 otherwise, so an adjusted process stays a candidate. */
#define OOM_SCORE_ADJ_MIN (-1000)
#define OOM_SCORE_ADJ_MAX 1000

static inline uint64_t mm_oom_badness(uint64_t resident, int adj,
				      uint64_t total)
{
	int64_t points;

	if (adj <= OOM_SCORE_ADJ_MIN)
		return 0;
	if (adj > OOM_SCORE_ADJ_MAX)
		adj = OOM_SCORE_ADJ_MAX;
	if (total < resident)
		total = resident;
	points = (int64_t)resident + (int64_t)adj * (int64_t)total / 1000;
	return points > 0 ? (uint64_t)points : 1;
}

#endif /* KERNEL_MM_RESERVE_H */
