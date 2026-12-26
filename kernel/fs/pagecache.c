// LikeOS Unified Page Cache
//
// Caches file data pages indexed by (inode_id, page_index).  inode_id is the
// FS-native identifier (FAT32 start cluster, EXT4 inode number); the cache
// stores it as an opaque key.  All disk translation (block_to_lba, chain
// walking, writeback) goes through vfs_superblock_t->ops, so this file has
// no FAT32 (or EXT4) knowledge.
//
// CLOCK eviction on a global LRU ring.  Per-bucket spinlocks for the hash
// table; global spinlock for LRU/dirty lists.  Dirty writeback on the
// timer + close/sync.  Sequential read-ahead with adaptive window sizing.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/pagecache.h>
#include <kernel/fs/vfs_sb.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/vmscan.h>
#include <kernel/io/console.h>
#include <kernel/dev/block/block.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/timer.h>
#include <kernel/fs/icache.h>
#include <kernel/uapi/bug.h>

// Read sectors from block device (chunked).
//
// `lba' and `count' are in the DEVICE's logical sectors -- the unit the
// filesystems' block_to_lba() returns (ext4: part_lba_offset + block *
// sectors_per_block with sectors_per_block = block_size / bdev->sector_size;
// FAT32: BPB sectors, which the FAT32 mount requires to equal the device's
// sector size).  So the byte stride through `buf' is count * sector_size of
// the device: 512 on the usual disk, 4096 on a 4Kn disk.  A device that does
// not report a sector size is taken as 512-byte, the unit every caller used
// before devices with other sizes existed.
#define PC_MAX_SECTORS_PER_READ 128

static unsigned long pc_sector_bytes(const block_device_t *bdev)
{
	unsigned long ss = bdev->sector_size;
	return ss ? ss : 512;
}

static int pc_read_sectors(const block_device_t *bdev, unsigned long lba,
			   unsigned long count, void *buf)
{
	if (!bdev || !bdev->read)
		return ST_IO; /* -5, the value this always returned */
	const unsigned long ss = pc_sector_bytes(bdev);
	unsigned long offset = 0;
	while (count > 0) {
		unsigned long chunk = (count > PC_MAX_SECTORS_PER_READ) ?
					      PC_MAX_SECTORS_PER_READ :
					      count;
		int st = bdev->read((block_device_t *)bdev, lba, chunk,
				    (uint8_t *)buf + offset);
		if (st != 0)
			return st;
		lba += chunk;
		offset += chunk * ss;
		count -= chunk;
	}
	return 0; // ST_OK
}

static int pc_write_sectors(const block_device_t *bdev, unsigned long lba,
			    unsigned long count, const void *buf)
{
	if (!bdev || !bdev->write)
		return ST_IO; /* -5, the value this always returned */
	const unsigned long ss = pc_sector_bytes(bdev);
	unsigned long offset = 0;
	while (count > 0) {
		unsigned long chunk = (count > PC_MAX_SECTORS_PER_READ) ?
					      PC_MAX_SECTORS_PER_READ :
					      count;
		int st = bdev->write((block_device_t *)bdev, lba, chunk,
				     (const uint8_t *)buf + offset);
		if (st != 0)
			return st;
		lba += chunk;
		offset += chunk * ss;
		count -= chunk;
	}
	return 0;
}

// ============================================================================
// Global page cache state
// ============================================================================

// Hash table: array of bucket heads, each with its own spinlock.
typedef struct pc_bucket {
	pc_page_t *head;
	spinlock_t lock;
} pc_bucket_t;

/* The table: PC_HASH_BUCKETS static ones at boot, replaced at init by one
 * sized to the machine's memory. */
static pc_bucket_t pc_hash_boot[PC_HASH_BUCKETS];
static pc_bucket_t *pc_hash = pc_hash_boot;
static unsigned long pc_hash_n = PC_HASH_BUCKETS;
static unsigned long pc_hash_mask = PC_HASH_BUCKETS - 1;

/* The per-file index: every file with pages in the cache has a record, and
 * the record lists those pages (pc_page_t.f_next).  Dropping a file's pages
 * -- truncate, unlink, O_TRUNC -- walks that list instead of the whole
 * cache, which on a machine with gigabytes cached was millions of pages per
 * call, with the filesystem's metadata lock held by the caller.
 *
 * Lock order: pc_lru_lock -> a hash bucket's lock -> a file bucket's lock.
 * A page is linked into its file's list when it enters the hash and
 * unlinked when it leaves it, both under its hash bucket's lock, so a page
 * on a list is always one the hash can find. */
typedef struct pc_file {
	struct pc_file *next; /* file bucket chain */
	struct vfs_superblock *sb;
	unsigned long cluster_id;
	pc_page_t *pages; /* newest first */
	unsigned long npages;
} pc_file_t;

typedef struct pc_fbucket {
	pc_file_t *head;
	spinlock_t lock;
} pc_fbucket_t;

static pc_fbucket_t pc_fhash[PC_FILE_BUCKETS];

// Global LRU doubly-linked list (circular) with a sentinel node.
// CLOCK hand points into this list.
static pc_page_t pc_lru_sentinel; // sentinel (not a real page)
static pc_page_t *pc_clock_hand; // CLOCK eviction scan position
static spinlock_t pc_lru_lock = SPINLOCK_INIT("pc_lru");

// Dirty list: doubly-linked with a sentinel.
static pc_page_t pc_dirty_sentinel;
static spinlock_t pc_dirty_lock = SPINLOCK_INIT("pc_dirty");

/* How many pages are on that list.
 *
 * Counted by list membership rather than by the dirty flag: membership has
 * exactly two chokepoints, both below and both under pc_dirty_lock, whereas
 * the flag is cleared in half a dozen places and a count that drifts either
 * throttles writers that need not wait or fails to throttle the ones that
 * must.  Guarded by pc_dirty_lock. */
static unsigned long pc_dirty_pages;

// Statistics
static volatile uint64_t pc_stat_hits;
static volatile uint64_t pc_stat_misses;
static volatile uint64_t pc_stat_readahead;
static volatile uint64_t pc_stat_evictions;
static volatile uint64_t pc_stat_writebacks;
static volatile uint64_t pc_stat_total_pages;

// Writeback flag — set by timer, consumed by a deferred context.
// Since we don't have kernel threads yet, writeback is done synchronously
// on the next cache access after the timer sets the flag.
static volatile int pc_writeback_pending;

// Initialized flag
static int pc_initialized;

// ============================================================================
// Hash function
// ============================================================================

/* A full 64-bit mix: every bit of the input reaches the low bits the table
 * uses.  The multiply-and-mask this replaces saw only the low bits of the
 * file id, and an ext4 id keeps the inode number in bits 32-62 with zeros
 * below: the bucket depended on the page index alone, so page 0 of every
 * cached file shared one chain, tens of thousands long, walked by every
 * lookup. */
static inline unsigned long pc_mix(unsigned long x)
{
	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdUL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53UL;
	x ^= x >> 33;
	return x;
}

static inline unsigned long pc_hash_key(unsigned long cluster_id,
					unsigned long page_index)
{
	return pc_mix(cluster_id ^ pc_mix(page_index + 0x9e3779b97f4a7c15UL)) &
	       pc_hash_mask;
}

static inline unsigned long pc_fkey(struct vfs_superblock *sb,
				    unsigned long cluster_id)
{
	return pc_mix(cluster_id ^ (unsigned long)sb) & (PC_FILE_BUCKETS - 1);
}

/* The record of a file (its file bucket's lock held), or NULL. */
static pc_file_t *pc_file_find_locked(unsigned long fb,
				      struct vfs_superblock *sb,
				      unsigned long cluster_id)
{
	for (pc_file_t *f = pc_fhash[fb].head; f; f = f->next)
		if (f->cluster_id == cluster_id && f->sb == sb)
			return f;
	return 0;
}

/* Has the file a record already? */
static int pc_file_exists(struct vfs_superblock *sb, unsigned long cluster_id)
{
	unsigned long fb = pc_fkey(sb, cluster_id);
	uint64_t flags;
	int found;

	spin_lock_irqsave(&pc_fhash[fb].lock, &flags);
	found = pc_file_find_locked(fb, sb, cluster_id) != 0;
	spin_unlock_irqrestore(&pc_fhash[fb].lock, flags);
	return found;
}

/* Link a page that has just entered the hash into its file's list (its hash
 * bucket's lock held).  A file with no record yet takes *spare (allocated by
 * the caller beforehand; set to NULL when used).  0: no record and no spare
 * -- the caller takes the page out of the hash again. */
static int pc_file_link(pc_page_t *pg, pc_file_t **spare)
{
	unsigned long fb = pc_fkey(pg->sb, pg->cluster_id);
	uint64_t flags;
	pc_file_t *f;

	spin_lock_irqsave(&pc_fhash[fb].lock, &flags);
	f = pc_file_find_locked(fb, pg->sb, pg->cluster_id);
	if (!f) {
		if (!spare || !*spare) {
			spin_unlock_irqrestore(&pc_fhash[fb].lock, flags);
			return 0;
		}
		f = *spare;
		*spare = 0;
		f->sb = pg->sb;
		f->cluster_id = pg->cluster_id;
		f->pages = 0;
		f->npages = 0;
		f->next = pc_fhash[fb].head;
		pc_fhash[fb].head = f;
	}
	pg->file = f;
	pg->f_prev = 0;
	pg->f_next = f->pages;
	if (f->pages)
		f->pages->f_prev = pg;
	f->pages = pg;
	f->npages++;
	spin_unlock_irqrestore(&pc_fhash[fb].lock, flags);
	return 1;
}

/* Unlink a page leaving the hash from its file's list (its hash bucket's
 * lock held, or the page out of the hash already and unreachable).  Returns
 * the file's record when that was its last page: taken out of the index,
 * for the caller to free once it holds no spinlock. */
static pc_file_t *pc_file_unlink(pc_page_t *pg)
{
	pc_file_t *f = pg->file;
	pc_file_t *dead = 0;
	uint64_t flags;

	if (!f)
		return 0;
	unsigned long fb = pc_fkey(f->sb, f->cluster_id);

	spin_lock_irqsave(&pc_fhash[fb].lock, &flags);
	if (pg->f_prev)
		pg->f_prev->f_next = pg->f_next;
	else
		f->pages = pg->f_next;
	if (pg->f_next)
		pg->f_next->f_prev = pg->f_prev;
	pg->f_prev = pg->f_next = 0;
	pg->file = 0;
	if (--f->npages == 0) {
		pc_file_t **pp = &pc_fhash[fb].head;

		while (*pp && *pp != f)
			pp = &(*pp)->next;
		if (*pp)
			*pp = f->next;
		dead = f;
	}
	spin_unlock_irqrestore(&pc_fhash[fb].lock, flags);
	return dead;
}

// ============================================================================
// LRU list helpers (caller must hold pc_lru_lock)
// ============================================================================

static inline void lru_insert_head(pc_page_t *page)
{
	WARN_ON(page->lru_next != NULL ||
		page->lru_prev !=
			NULL); /* double lru_insert_head: page already on LRU list */
	page->lru_next = pc_lru_sentinel.lru_next;
	page->lru_prev = &pc_lru_sentinel;
	pc_lru_sentinel.lru_next->lru_prev = page;
	pc_lru_sentinel.lru_next = page;
}

static inline void lru_remove(pc_page_t *page)
{
	WARN_ON_ONCE(
		!page->lru_prev &&
		!page->lru_next); /* lru_remove on page not linked into LRU: double-remove or corruption */
	if (page->lru_prev)
		page->lru_prev->lru_next = page->lru_next;
	if (page->lru_next)
		page->lru_next->lru_prev = page->lru_prev;
	page->lru_prev = 0;
	page->lru_next = 0;
}

static int pc_wb_split(vfs_superblock_t *sb);
static int pc_writeback_batch_io(vfs_superblock_t *sb, pc_page_t **batch,
				 int n);

// ============================================================================
// Dirty list helpers (caller must hold pc_dirty_lock)
// ============================================================================

static inline void dirty_list_add(pc_page_t *page)
{
	if (page->dirty_next || page->dirty_prev)
		return; // already on dirty list
	page->dirty_next = pc_dirty_sentinel.dirty_next;
	page->dirty_prev = &pc_dirty_sentinel;
	pc_dirty_sentinel.dirty_next->dirty_prev = page;
	pc_dirty_sentinel.dirty_next = page;
	pc_dirty_pages++;
}

static inline void dirty_list_remove(pc_page_t *page)
{
	/* Membership is what the count tracks, so a remove that removes
	 * nothing must not decrement it. */
	if (!page->dirty_prev && !page->dirty_next)
		return;
	if (page->dirty_prev)
		page->dirty_prev->dirty_next = page->dirty_next;
	if (page->dirty_next)
		page->dirty_next->dirty_prev = page->dirty_prev;
	page->dirty_prev = 0;
	page->dirty_next = 0;
	WARN_ON(pc_dirty_pages == 0);
	if (pc_dirty_pages)
		pc_dirty_pages--;
}

// ============================================================================
// Page allocation / deallocation
// ============================================================================

// Allocate a pc_page_t descriptor + a physical data page.
static pc_page_t *pc_page_alloc(void)
{
	might_sleep();
	pc_page_t *pg = (pc_page_t *)kalloc(sizeof(pc_page_t));
	if (!pg)
		return 0;
	mm_memset(pg, 0, sizeof(*pg));

	uint64_t phys = mm_allocate_physical_page();
	if (!phys) {
		kfree(pg);
		return 0;
	}
	pg->phys_addr = phys;
	pg->data = (uint8_t *)phys_to_virt(phys);
	WARN_ON(phys &
		(PAGE_SIZE - 1)); /* allocated physical page not page-aligned */
	WARN_ON(pg->data ==
		NULL); /* phys_to_virt returned NULL for valid physical page */
	return pg;
}

/* Free a pc_page_t descriptor and drop the cache's reference on its frame.
 *
 * A reference, not the frame: a private mapping of the file may map this
 * very frame (vfs_ops_t.cache_page) and holds a reference of its own, so
 * the frame stays for it after the cache has let go -- detached by a
 * truncate, say -- and goes back to the allocator with the last of them. */
static void pc_page_free(pc_page_t *pg)
{
	if (!pg)
		return;
	if (pg->phys_addr) {
		mm_put_page(pg->phys_addr);
		pg->phys_addr = 0;
		pg->data = 0;
	}
	kfree(pg);
}

/* ---- Page flags and references -------------------------------------------
 *
 * The flags word is changed from several processors at once (a lookup marks
 * a page referenced while writeback clears its dirty bit), so every change is
 * one atomic operation: a plain read-modify-write would lose the other's bit.
 *
 * The frame lives as long as anybody refers to it.  The cache holds one
 * reference while the page can be found (hash and LRU); whoever uses the page
 * outside the cache's locks -- a reader or writer copying, writeback storing
 * it -- holds one more, taken while it still finds the page under the lock of
 * the hash bucket, the LRU or the dirty list.  Holds nest: each holder drops
 * only its own.  Detaching the page from the cache (invalidation, reclaim)
 * drops the cache's reference, and the last reference frees the frame -- so
 * a page detached while a copy is in flight on another processor is freed
 * when that copy is done, never under it.
 *
 * Reclaim takes only a page whose one reference is the cache's, and freezes
 * the count at zero under the bucket lock before unhashing it: a lookup
 * needs that lock to take a reference, so none can appear meanwhile. */
static inline uint32_t pc_flags(const pc_page_t *p)
{
	return __atomic_load_n(&p->flags, __ATOMIC_ACQUIRE);
}

static inline void pc_set_flags(pc_page_t *p, uint32_t f)
{
	__atomic_fetch_or(&p->flags, f, __ATOMIC_ACQ_REL);
}

static inline void pc_clear_flags(pc_page_t *p, uint32_t f)
{
	__atomic_fetch_and(&p->flags, ~f, __ATOMIC_ACQ_REL);
}

/* Set `f'; nonzero when it was set already. */
static inline int pc_test_and_set_flags(pc_page_t *p, uint32_t f)
{
	return (__atomic_fetch_or(&p->flags, f, __ATOMIC_ACQ_REL) & f) != 0;
}

/* A reference to a page the caller found under the lock of a list it is on
 * (hash bucket, LRU, dirty list): on any of them it still has the cache's
 * reference, so the count is not zero. */
static inline void pc_page_get(pc_page_t *p)
{
	refcount_inc(&p->refs);
}

void pagecache_put(pc_page_t *p)
{
	if (!p)
		return;
	if (refcount_dec_and_test(&p->refs)) {
		/* Everything the other holders did to the page happens
		 * before the free: their releases end in the count, which
		 * this reads back with acquire. */
		(void)__atomic_load_n(&p->refs.counter, __ATOMIC_ACQUIRE);
		/* The last reference goes only after the page left the cache. */
		WARN_ON_ONCE(p->lru_next || p->lru_prev || p->dirty_next ||
			     p->dirty_prev);
		pc_page_free(p);
	}
}

/* Writeback lets go of a page it took (PC_PAGE_LOCKED and a reference):
 * freed here when it was detached from the cache meanwhile. */
static void pc_wb_release(pc_page_t *p)
{
	if (!p)
		return;
	pc_clear_flags(p, PC_PAGE_LOCKED);
	pagecache_put(p);
}

// ============================================================================
// Walk cluster chain to get the cluster at page_index
// ============================================================================

// Returns the FS-native block_id (cluster number on FAT32) that contains
// the data for page_index, given the file's first block_id and the
// filesystem's block size.
//
// A page is 4096 bytes; a block may be 4096, 8192, 16384 ... or smaller.
// pages_per_block = block_size / PAGE_SIZE.
// block_index = page_index / pages_per_block.
// sub_index   = page_index % pages_per_block.
//
// Uses the icache's chain cache for O(1) lookups; falls back to linear
// chain walk via sb->ops->next_block().  Returns 0 on error / past EOF.
static unsigned long pc_walk_chain(vfs_superblock_t *sb,
				   unsigned long start_block,
				   unsigned long block_index)
{
	unsigned long result;

	/* Positional ids need no walk (and no per-inode chain cache, whose
	 * size limit would make blocks past it unreachable). */
	if (sb->ops->block_at) {
		result = vfs_sb_block_at(sb, start_block, block_index);
		return (result != 0 && result < vfs_sb_end_of_chain(sb)) ?
			       result :
			       0;
	}
	result = icache_chain_get(start_block, block_index, sb);
	if (result != 0 && result < vfs_sb_end_of_chain(sb))
		return result;
	return 0;
}

// ============================================================================
// Delayed allocation at writeback (vfs_sb_ops_t.alloc_blocks)
// ============================================================================

/* Block `block_index' of `chain_id' has no disk location: no id, or an id
 * whose LBA is 0.  Asked the way writeback maps a block (the walk, then the
 * filesystem's direct map).  Caller holds lock_io(). */
static int pc_wb_block_unplaced(vfs_superblock_t *sb, unsigned long chain_id,
				unsigned long block_index)
{
	unsigned long blk = pc_walk_chain(sb, chain_id, block_index);

	if (blk == 0)
		blk = vfs_sb_map_block(sb, chain_id, block_index);
	return blk == 0 || blk >= vfs_sb_end_of_chain(sb) ||
	       vfs_sb_block_to_lba(sb, blk) == 0;
}

/* Ask the filesystem to place blocks [first, first + count) of `chain_id'.
 * 0 when writeback may go on (placed, or nothing to place), < 0 when the
 * data has nowhere to go yet and must stay dirty.  Caller holds lock_io(). */
static int pc_wb_alloc(vfs_superblock_t *sb, unsigned long chain_id,
		       unsigned long first, unsigned long count)
{
	int r = sb->ops->alloc_blocks(sb, chain_id, first, count);

	if (r < 0) {
		WARN_RATELIMIT(
			1,
			"pagecache: delayed allocation failed (%d) for file 0x%lx blocks %lu..%lu - the data stays dirty",
			r, chain_id, first, first + count - 1);
		return r;
	}
	WARN_ON_ONCE(r != 0 && r != VFS_SB_ALLOC_NONE);
	return 0;
}

/* Before one dirty page is stored by the per-page writeback paths: when the
 * filesystem allocates late and a block of the page has no location yet,
 * have it placed.  0: store the page as usual; < 0: leave it dirty.
 * Without an alloc_blocks hook this is always 0 and does nothing.  Caller
 * holds lock_io() and has the page taken for writeback. */
static int pc_wb_delalloc_page(vfs_superblock_t *sb, const pc_page_t *p)
{
	unsigned long bs, first, count;

	if (!sb->ops->alloc_blocks)
		return 0;
	bs = vfs_sb_block_size(sb);
	if (!bs)
		return 0;
	if (bs >= PAGE_SIZE) {
		first = p->page_index / (bs / PAGE_SIZE);
		count = 1;
	} else {
		count = PAGE_SIZE / bs;
		first = p->page_index * count;
	}
	for (unsigned long i = 0; i < count; i++)
		if (pc_wb_block_unplaced(sb, p->cluster_id, first + i))
			return pc_wb_alloc(sb, p->cluster_id, first, count);
	return 0;
}

// ============================================================================
// Initialization
// ============================================================================

void pagecache_init(void)
{
	if (pc_initialized)
		return;

	/* The hash table, sized to the machine: a bucket per 4 pages of RAM
	 * (rounded down to a power of two), so a cache filling most of memory
	 * still has chains of a few pages.  The boot table when the memory for
	 * a larger one cannot be had. */
	{
		memory_stats_t ms;
		unsigned long want = PC_HASH_BUCKETS;

		mm_get_memory_stats(&ms);
		while (want < PC_HASH_BUCKETS_MAX &&
		       want * 2 <= ms.total_pages / 4)
			want *= 2;
		while (want > PC_HASH_BUCKETS) {
			/* Never given back, and too big a part of the memory
			 * below 4 GB on a large machine. */
			uint64_t phys = mm_allocate_contiguous_pages_high(
				(want * sizeof(pc_bucket_t) + PAGE_SIZE - 1) /
				PAGE_SIZE);

			if (phys) {
				pc_hash = (pc_bucket_t *)phys_to_virt(phys);
				break;
			}
			want /= 2;
		}
		if (pc_hash == pc_hash_boot)
			want = PC_HASH_BUCKETS;
		pc_hash_n = want;
		pc_hash_mask = want - 1;
	}
	for (unsigned long i = 0; i < pc_hash_n; i++) {
		pc_hash[i].head = 0;
		pc_hash[i].lock = (spinlock_t)SPINLOCK_INIT("pc_bucket");
	}
	for (unsigned long i = 0; i < PC_FILE_BUCKETS; i++) {
		pc_fhash[i].head = 0;
		pc_fhash[i].lock = (spinlock_t)SPINLOCK_INIT("pc_file");
	}

	// Initialize LRU sentinel (circular: points to itself)
	pc_lru_sentinel.lru_next = &pc_lru_sentinel;
	pc_lru_sentinel.lru_prev = &pc_lru_sentinel;
	pc_clock_hand = &pc_lru_sentinel;

	// Initialize dirty sentinel
	pc_dirty_sentinel.dirty_next = &pc_dirty_sentinel;
	pc_dirty_sentinel.dirty_prev = &pc_dirty_sentinel;

	// Zero stats
	pc_stat_hits = 0;
	pc_stat_misses = 0;
	pc_stat_readahead = 0;
	pc_stat_evictions = 0;
	pc_stat_writebacks = 0;
	pc_stat_total_pages = 0;

	pc_writeback_pending = 0;
	pc_initialized = 1;

	kprintf("pagecache: initialized (%lu hash buckets)\n", pc_hash_n);
}

// ============================================================================
// Lookup (cache-only, no disk I/O)
// ============================================================================

/* The page was used: the first use marks it referenced, any later one
 * active. */
static inline void pc_mark_used(pc_page_t *pg)
{
	uint32_t fl = pc_flags(pg);

	if (!(fl & PC_PAGE_REFERENCED))
		pc_set_flags(pg, PC_PAGE_REFERENCED);
	else if (!(fl & PC_PAGE_ACTIVE))
		pc_set_flags(pg, PC_PAGE_ACTIVE);
}

/* The cached page, marked referenced; with `hold', a reference is taken for
 * the caller under the bucket lock -- the lock reclaim needs to take it. */
static pc_page_t *pc_find(const vfs_superblock_t *sb,
			  unsigned long cluster_id, unsigned long page_index,
			  int hold, int use)
{
	if (!pc_initialized)
		return 0;

	unsigned long bucket = pc_hash_key(cluster_id, page_index);
	uint64_t flags;
	spin_lock_irqsave(&pc_hash[bucket].lock, &flags);

	pc_page_t *pg = pc_hash[bucket].head;
	while (pg) {
		if (pg->cluster_id == cluster_id &&
		    pg->page_index == page_index && pg->sb == sb) {
			if (use)
				pc_mark_used(pg);
			if (hold)
				pc_page_get(pg);
			spin_unlock_irqrestore(&pc_hash[bucket].lock, flags);
			return pg;
		}
		pg = pg->hash_next;
	}

	spin_unlock_irqrestore(&pc_hash[bucket].lock, flags);
	return 0;
}

static pc_page_t *pc_lookup(const vfs_superblock_t *sb,
			    unsigned long cluster_id, unsigned long page_index,
			    int hold)
{
	return pc_find(sb, cluster_id, page_index, hold, 1);
}

/* Is the page there?  Asking is not using it. */
static int pc_cached(const vfs_superblock_t *sb, unsigned long cluster_id,
		     unsigned long page_index)
{
	return pc_find(sb, cluster_id, page_index, 0, 0) != 0;
}

pc_page_t *pagecache_lookup(struct vfs_superblock *sb, unsigned long cluster_id,
			    unsigned long page_index)
{
	return pc_lookup(sb, cluster_id, page_index, 0);
}

pc_page_t *pagecache_lookup_held(struct vfs_superblock *sb,
				 unsigned long cluster_id,
				 unsigned long page_index)
{
	return pc_lookup(sb, cluster_id, page_index, 1);
}

// ============================================================================
// Insert a page into the hash table + LRU
// ============================================================================

/* Insert `page' (fresh, never published) into the hash and the LRU in one
 * step -- the LRU lock taken first, then the bucket lock, the order reclaim
 * nests them in -- so a page that can be found is always on the LRU, and an
 * invalidation never meets one half inserted.  With `hold', the page returned
 * carries a reference for the caller.  When the key is cached already the
 * cached page is returned and `page' is the caller's to free. */
static pc_page_t *pc_insert(pc_page_t *page, int hold)
{
	BUG_ON(!page);
	WARN_ON(page->data ==
		NULL); /* inserting a page with no backing data buffer */
	WARN_ON(page->cluster_id <
		2); /* cluster_id < 2 is reserved in FAT32 - wrong page being cached */
	if (!pc_initialized || !page)
		return 0;

	unsigned long bucket = pc_hash_key(page->cluster_id, page->page_index);
	uint64_t lru_flags, flags;
	/* A record for the file, if it has none yet: allocated here, where
	 * no spinlock is held. */
	pc_file_t *spare = 0;

	int tried = 0;

	if (!pc_file_exists(page->sb, page->cluster_id)) {
again:
		tried = 1;
		spare = (pc_file_t *)kalloc(sizeof(pc_file_t));
	}
	spin_lock_irqsave(&pc_lru_lock, &lru_flags);
	spin_lock_irqsave(&pc_hash[bucket].lock, &flags);

	// Check for duplicate
	pc_page_t *existing = pc_hash[bucket].head;
	while (existing) {
		if (existing->cluster_id == page->cluster_id &&
		    existing->page_index == page->page_index &&
		    existing->sb == page->sb) {
			// Already cached — return existing, caller should free `page`
			pc_mark_used(existing);
			if (hold)
				pc_page_get(existing);
			spin_unlock_irqrestore(&pc_hash[bucket].lock, flags);
			spin_unlock_irqrestore(&pc_lru_lock, lru_flags);
			if (spare)
				kfree(spare);
			return existing;
		}
		existing = existing->hash_next;
	}

	/* Into its file's list first: without a record (no memory for one)
	 * it is not cached at all, as when the page itself could not be had. */
	if (!pc_file_link(page, &spare)) {
		spin_unlock_irqrestore(&pc_hash[bucket].lock, flags);
		spin_unlock_irqrestore(&pc_lru_lock, lru_flags);
		/* The record was there a moment ago, and went with the file's
		 * last page: with one of our own, from the start -- the page
		 * may have been cached meanwhile. */
		if (!tried)
			goto again;
		return 0;
	}
	/* The cache's reference, and the caller's. */
	refcount_set(&page->refs, hold ? 2 : 1);
	// Insert at head of hash chain
	page->hash_next = pc_hash[bucket].head;
	pc_hash[bucket].head = page;
	lru_insert_head(page);
	spin_unlock_irqrestore(&pc_hash[bucket].lock, flags);
	spin_unlock_irqrestore(&pc_lru_lock, lru_flags);
	if (spare)
		kfree(spare);

	__sync_fetch_and_add(&pc_stat_total_pages, 1);
	return page;
}

pc_page_t *pagecache_insert(pc_page_t *page)
{
	return pc_insert(page, 0);
}

/* A page the filesystem filled itself (see pagecache.h).  Filled completely
 * before pc_insert() publishes it, so no lookup can see it half filled; a
 * key cached meanwhile keeps its page and the new one is freed unseen. */
pc_page_t *pagecache_install(struct vfs_superblock *sb,
			     unsigned long cluster_id, unsigned long page_index,
			     const void *src, unsigned long len, int hold)
{
	pc_page_t *pg, *r;

	might_sleep();
	VM_BUG_ON(sb == NULL);
	if (!pc_initialized || !sb || cluster_id < 2)
		return 0;
	if (WARN_ON_ONCE(len > PAGE_SIZE || (len && !src)))
		return 0;

	pagecache_reclaim_if_needed();
	pg = pc_page_alloc();
	if (!pg)
		return 0;
	pg->cluster_id = cluster_id;
	pg->sb = sb;
	pg->page_index = page_index;
	if (len)
		mm_memcpy(pg->data, src, len);
	if (len < PAGE_SIZE)
		mm_memset(pg->data + len, 0, PAGE_SIZE - len);
	pg->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
	r = pc_insert(pg, hold);
	if (r != pg)
		pc_page_free(pg);
	return r;
}

// ============================================================================
// Remove a page from hash table (caller must hold bucket lock)
// ============================================================================

/* 1 when the page was in the bucket (and is not any more), 0 when it was not
 * there -- an invalidation took it out first. */
static int hash_remove_locked(pc_page_t *page, unsigned long bucket,
			      pc_file_t **dead)
{
	lockdep_assert_held(&pc_hash[bucket].lock);
	pc_page_t **pp = &pc_hash[bucket].head;
	*dead = 0;
	while (*pp) {
		if (*pp == page) {
			*pp = page->hash_next;
			page->hash_next = 0;
			*dead = pc_file_unlink(page);
			return 1;
		}
		pp = &(*pp)->hash_next;
	}
	return 0;
}

// ============================================================================
// CLOCK eviction — pagecache_shrink()
// ============================================================================

/* Go once over `max_scan' pages from the clock hand on, oldest first, and
 * free up to `nr_pages' of them.  All of it runs with the LRU lock held and
 * interrupts off (but for the moments a page is being freed or stored), so
 * the callers below keep max_scan small and come back for more: the hand
 * keeps its place.  *looked_at counts the pages looked at. */
static unsigned long pc_shrink(unsigned long nr_pages, unsigned long max_scan,
			       int flush_dirty, unsigned long *looked_at)
{
	unsigned long reclaimed = 0;
	unsigned long scanned = 0;

	uint64_t lru_flags;
	spin_lock_irqsave(&pc_lru_lock, &lru_flags);

	while (reclaimed < nr_pages && scanned < max_scan) {
		// Advance clock hand
		if (pc_clock_hand == &pc_lru_sentinel)
			pc_clock_hand = pc_lru_sentinel.lru_prev;
		if (pc_clock_hand == &pc_lru_sentinel)
			break; // empty list

		pc_page_t *pg = pc_clock_hand;
		pc_clock_hand = pg->lru_prev;
		scanned++;
		uint32_t fl = pc_flags(pg);

		/* Skip pages somebody holds besides the cache: a copy into or
		 * out of it is in flight, or writeback has it. */
		if ((fl & PC_PAGE_LOCKED) || refcount_read(&pg->refs) != 1)
			continue;

		/* Skip pages a process has mapped: the frame is the mapping's
		 * too (it holds a reference of its own on it), and dropping
		 * the page from the cache would leave the mapping on a frame
		 * the cache no longer knows -- a later read would bring the
		 * same file page in a second time, and writes to the file
		 * would no longer reach the mapping.  It becomes reclaimable
		 * once the last mapping is gone. */
		if (mm_get_page_refcount(pg->phys_addr) > 1)
			continue;

		/* In repeated use: it stays for another round, in which it
		 * has to be used again.  A page used only once goes now. */
		if (fl & PC_PAGE_ACTIVE) {
			pc_clear_flags(pg,
				       PC_PAGE_ACTIVE | PC_PAGE_REFERENCED);
			continue;
		}

		// Skip dirty pages unless we're allowed to flush them
		if (fl & PC_PAGE_DIRTY) {
			if (!flush_dirty)
				continue;
			/* Write it back before it can be evicted.  The I/O
			 * needs the LRU lock dropped, so the page is taken for
			 * writeback first -- unless a flush has it already --
			 * and held (it is on the LRU, so it has the cache's
			 * reference and can take one more). */
			/* A filesystem being unmounted stores its own pages
			 * and then takes them all out; its superblock may not
			 * be touched once that has begun. */
			vfs_superblock_t *sb = pg->sb;
			if (!sb || sb->pc_dying)
				continue;
			if (pc_test_and_set_flags(pg, PC_PAGE_LOCKED))
				continue;
			pc_page_get(pg);
			__atomic_add_fetch(&sb->pc_wb_active, 1,
					   __ATOMIC_ACQ_REL);
			spin_unlock_irqrestore(&pc_lru_lock, lru_flags);

			// Flush this single dirty page inline through the generic sb
			// ops.  Everything FS-specific (cluster math, FAT chain walk)
			// lives behind block_to_lba() / next_block().
			int flush_ok = 0;
			if (pc_wb_split(sb) && vfs_sb_block_size(sb) == PAGE_SIZE) {
				/* Mapped under the shared mapping lock and
				 * written with no filesystem lock: reclaim runs
				 * inside whatever task needed memory, which may
				 * hold that filesystem's locks itself.  The
				 * batch writer retires or releases the page. */
				pc_page_t *one[1] = { pg };

				(void)pc_writeback_batch_io(sb, one, 1);
				__atomic_sub_fetch(&sb->pc_wb_active, 1,
						   __ATOMIC_ACQ_REL);
				spin_lock_irqsave(&pc_lru_lock, &lru_flags);
				continue;
			}
			{
				const block_device_t *bdev = vfs_sb_bdev(sb);
				unsigned long bs = vfs_sb_block_size(sb);
				unsigned long ss = vfs_sb_sector_size(sb);
				unsigned long secs_per_block = bs / ss;
				unsigned long eoc = vfs_sb_end_of_chain(sb);
				vfs_sb_lock_io(sb);
				if (pc_flags(pg) & PC_PAGE_DEAD) {
					/* Invalidated while this waited for
					 * the I/O lock: its blocks are not its
					 * own any more -- never stored. */
				} else if (pc_wb_delalloc_page(sb, pg) < 0) {
					/* Nowhere to store it yet: it
					 * stays dirty (flush_ok 0). */
				} else if (bs >= PAGE_SIZE) {
					unsigned long ppb = bs / PAGE_SIZE;
					if (ppb == 0)
						ppb = 1;
					unsigned long ci = pg->page_index / ppb;
					unsigned long sp = pg->page_index % ppb;
					unsigned long dc = pc_walk_chain(
						sb, pg->cluster_id, ci);
					unsigned long dc_lba =
						(dc >= 2 && dc < eoc) ?
							vfs_sb_block_to_lba(sb, dc) :
							0;
					/* lba 0 == a hole (block_to_lba sentinel)
					 * or an unmapped block.  Writing a dirty
					 * page there would clobber the superblock
					 * and needs block allocation we do not do;
					 * leave it dirty instead. */
					if (dc >= 2 && dc < eoc && dc_lba != 0) {
						unsigned long lba = dc_lba;
						flush_ok = 1;
						if (bs == PAGE_SIZE) {
							if (pc_write_sectors(
								    bdev, lba,
								    secs_per_block,
								    pg->data) != 0)
								flush_ok = 0;
						} else {
							void *tmp = kalloc(bs);
							if (!tmp ||
							    pc_read_sectors(
								    bdev, lba,
								    secs_per_block,
								    tmp) != 0) {
								flush_ok = 0;
							} else {
								mm_memcpy(
									(uint8_t *)tmp +
										sp * PAGE_SIZE,
									pg->data,
									PAGE_SIZE);
								if (pc_write_sectors(
									    bdev,
									    lba,
									    secs_per_block,
									    tmp) != 0)
									flush_ok = 0;
							}
							if (tmp)
								kfree(tmp);
						}
					}
				} else {
					unsigned long bpp = PAGE_SIZE / bs;
					unsigned long fco =
						pg->page_index * bpp;
					unsigned long cur = pc_walk_chain(
						sb, pg->cluster_id, fco);
					unsigned off = 0;
					flush_ok = 1;
					for (unsigned long c = 0; c < bpp;
					     c++) {
						if (cur == 0 || cur >= eoc)
							break;
						unsigned long lba =
							vfs_sb_block_to_lba(
								sb, cur);
						/* Skip holes (lba 0): never
						 * write over the superblock. */
						if (lba != 0 &&
						    pc_write_sectors(
							    bdev, lba,
							    secs_per_block,
							    pg->data + off) != 0)
							flush_ok = 0;
						off += bs;
						if (c + 1 < bpp)
							cur = vfs_sb_next_block(
								sb, cur);
					}
				}
				vfs_sb_unlock_io(sb);
			}
			__atomic_sub_fetch(&sb->pc_wb_active, 1,
					   __ATOMIC_ACQ_REL);
			if (flush_ok) {
				pc_clear_flags(pg, PC_PAGE_DIRTY);
				uint64_t df;
				spin_lock_irqsave(&pc_dirty_lock, &df);
				dirty_list_remove(pg);
				spin_unlock_irqrestore(&pc_dirty_lock, df);
				__sync_fetch_and_add(&pc_stat_writebacks, 1);
			}
			pc_wb_release(pg);

			spin_lock_irqsave(&pc_lru_lock, &lru_flags);
			// If flush succeeded, the page is now clean and can be
			// evicted on the next pass. Don't count it yet.
			continue;
		}

		/* Evict it.  Under its bucket lock (nested inside the LRU
		 * lock, as in pc_insert) the count is frozen from the cache's
		 * one reference to none: no lookup can take a reference while
		 * the lock is held, and once the page is out of the hash none
		 * can find it.  A page no longer in the hash is being
		 * invalidated, which drops the cache's reference itself. */
		unsigned long bucket =
			pc_hash_key(pg->cluster_id, pg->page_index);
		uint64_t bucket_flags, freeze_flags;
		int one = 1, frozen;

		spin_lock_irqsave(&pc_hash[bucket].lock, &bucket_flags);
		/* A page dirtied since the look above is on the dirty list,
		 * where a flusher takes a reference under the dirty lock alone.
		 * The freeze is made under that lock too, and only of a page
		 * that is not on the list: one that is frozen cannot get there
		 * any more. */
		spin_lock_irqsave(&pc_dirty_lock, &freeze_flags);
		frozen = !(pc_flags(pg) & (PC_PAGE_DIRTY | PC_PAGE_LOCKED)) &&
			 __atomic_compare_exchange_n(&pg->refs.counter, &one, 0,
						     0, __ATOMIC_ACQ_REL,
						     __ATOMIC_ACQUIRE);
		spin_unlock_irqrestore(&pc_dirty_lock, freeze_flags);
		if (!frozen) {
			spin_unlock_irqrestore(&pc_hash[bucket].lock,
					       bucket_flags);
			continue;
		}
		pc_file_t *dead_file = 0;

		if (!hash_remove_locked(pg, bucket, &dead_file)) {
			refcount_set(&pg->refs, 1);
			spin_unlock_irqrestore(&pc_hash[bucket].lock,
					       bucket_flags);
			continue;
		}
		spin_unlock_irqrestore(&pc_hash[bucket].lock, bucket_flags);
		lru_remove(pg);
		spin_unlock_irqrestore(&pc_lru_lock, lru_flags);
		if (dead_file)
			kfree(dead_file);

		// Remove from dirty list if present
		uint64_t dirty_flags;
		spin_lock_irqsave(&pc_dirty_lock, &dirty_flags);
		dirty_list_remove(pg);
		spin_unlock_irqrestore(&pc_dirty_lock, dirty_flags);

		// Free the page: unreachable, and nobody refers to it
		pc_page_free(pg);
		__sync_fetch_and_sub(&pc_stat_total_pages, 1);
		__sync_fetch_and_add(&pc_stat_evictions, 1);
		reclaimed++;

		// Re-acquire LRU lock for next iteration
		spin_lock_irqsave(&pc_lru_lock, &lru_flags);
	}

	spin_unlock_irqrestore(&pc_lru_lock, lru_flags);
	*looked_at += scanned;
	return reclaimed;
}

unsigned long pagecache_shrink(unsigned long nr_pages, int flush_dirty)
{
	unsigned long max_scan, looked_at = 0;

	if (!pc_initialized || nr_pages == 0)
		return 0;
	/* Bounded by what was asked for, not by how big the cache is: see
	 * pc_shrink(). */
	max_scan = nr_pages * 8;
	if (max_scan < 64)
		max_scan = 64;
	if (max_scan > pc_stat_total_pages * 2)
		max_scan = pc_stat_total_pages * 2;
	return pc_shrink(nr_pages, max_scan, flush_dirty, &looked_at);
}

/* Pages looked at with interrupts off in one step. */
#define PC_SCAN_STEP 256

unsigned long pagecache_reclaim(unsigned long nr_pages, unsigned long nr_scan)
{
	unsigned long freed = 0, scanned = 0;

	if (!pc_initialized)
		return 0;
	if (!nr_scan)
		nr_scan = pc_stat_total_pages * 2 + PC_SCAN_STEP;
	while (freed < nr_pages && scanned < nr_scan) {
		unsigned long before = scanned;
		unsigned long step = nr_scan - scanned;

		if (step > PC_SCAN_STEP)
			step = PC_SCAN_STEP;
		freed += pc_shrink(nr_pages - freed, step, 0, &scanned);
		if (scanned == before)
			break; /* nothing cached at all */
	}
	return freed;
}

// ============================================================================
// Memory pressure check
// ============================================================================

/* Ask the writeback thread to run.  Reclaim can only drop CLEAN pages, so a
 * cache full of dirty ones has nothing to give until they have been written;
 * this is how a caller that just failed an allocation says so. */
void pagecache_request_writeback(void)
{
	if (pc_initialized)
		pc_writeback_pending = 1;
}

void pagecache_reclaim_if_needed(void)
{
	if (!pc_initialized)
		return;
	uint64_t free = mm_get_avail_pages();

	/* Reclaim never writes dirty pages back from here, however short of
	 * memory we are.
	 *
	 * This runs from inside a cache lookup, and a lookup is reached from
	 * the read path, which holds the metadata lock SHARED.  Writing a page
	 * back takes the filesystem's I/O lock for writing, and asking for a
	 * writer while a reader is held is a deadlock -- reachable the moment
	 * anything puts dirty pages in this cache.
	 *
	 * Clean pages can still be dropped, which is what relieves the
	 * pressure; the dirty ones are handed to the thread whose job that is,
	 * and become reclaimable once it has written them. */
	/* Below the low level the reclaim thread takes over (vmscan.c): it
	 * frees the page cache and the other caches together, with no lock
	 * held.  Only below the minimum, where the next allocations would
	 * fail before that thread got its turn, does the reader drop clean
	 * pages itself -- a bounded batch, up to the low level. */
	if (free < vm_wmark_low())
		vm_wake_reclaim();
	if (free < vm_wmark_min()) {
		unsigned long target = vm_wmark_low() - free;

		if (target > 128)
			target = 128;
		pagecache_reclaim(target, target * 32);
		/* Ask for writeback so the dirty pages stop being unreclaimable. */
		pc_writeback_pending = 1;
	}
}

// ============================================================================
// Coalesced read — read up to 64KB of contiguous pages in one USB transfer
// ============================================================================

// Maximum pages to coalesce in one read: 64KB / 4KB = 16
#define PC_COALESCE_MAX 16

// Try to read page_index (and up to PC_COALESCE_MAX-1 subsequent pages)
// in a single I/O if their underlying FS blocks are physically contiguous
// on disk.  Must be called under sb->ops->lock_io().
// Returns the requested page on success, NULL if the first page's blocks
// are not contiguous (caller should fall back to per-block reads).
// With `hold', the requested page is returned held (a reference).
static pc_page_t *pc_coalesced_read(vfs_superblock_t *sb,
				    unsigned long cluster_id,
				    unsigned long start_cluster,
				    unsigned long page_index,
				    unsigned long file_size, int hold)
{
	might_sleep();
	VM_BUG_ON(sb == NULL);
	const block_device_t *bdev = vfs_sb_bdev(sb);
	unsigned long bs = vfs_sb_block_size(sb);
	unsigned long ss = vfs_sb_sector_size(sb);
	unsigned long eoc = vfs_sb_end_of_chain(sb);
	unsigned long file_pages = (file_size + PAGE_SIZE - 1) / PAGE_SIZE;
	unsigned long spp = PAGE_SIZE / ss; // sectors per page

	unsigned long run_start_lba = 0;
	unsigned long run_sectors = 0;
	unsigned long run_count = 0;

	/* Mapping phase.  Drivers with a shared mapping lock let the transfer
	 * below run with no filesystem lock at all (they fence data-block
	 * lifetime per inode); drivers without keep lock_io across both. */
	int split = (sb->ops->lock_map != 0);
	if (split)
		sb->ops->lock_map(sb);
	else
		vfs_sb_lock_io(sb);

	for (unsigned long pi = page_index;
	     pi < file_pages && run_count < PC_COALESCE_MAX; pi++) {
		if (pi != page_index && pc_cached(sb, cluster_id, pi))
			break;

		unsigned long page_lba;

		if (bs >= PAGE_SIZE) {
			unsigned long ppb = bs / PAGE_SIZE;
			if (!ppb)
				ppb = 1;
			unsigned long ci = pi / ppb;
			unsigned long sub = pi % ppb;
			unsigned long cl = pc_walk_chain(sb, start_cluster, ci);
			if (!cl || cl >= eoc)
				break;
			unsigned long cl_lba = vfs_sb_block_to_lba(sb, cl);
			/* A hole stays a hole for every page of the block. */
			page_lba = cl_lba ? cl_lba + sub * spp : 0;
		} else {
			unsigned long bpp = PAGE_SIZE / bs;
			unsigned long fci = pi * bpp;
			unsigned long fc =
				pc_walk_chain(sb, start_cluster, fci);
			if (!fc || fc >= eoc)
				break;
			int ok = 1;
			/* Positional ids (block_at) are consecutive whatever
			 * the disk layout is, so for them consecutive ids say
			 * nothing: the blocks' LBAs must be consecutive too --
			 * or all holes, which reads as a zero page.  Anything
			 * else (fragmented, part hole) takes the per-block
			 * read in pc_get(). */
			unsigned long fc_lba = 0, spb = bs / ss;
			if (sb->ops->block_at) {
				fc_lba = vfs_sb_block_to_lba(sb, fc);
				if (!spb)
					ok = 0;
			}
			for (unsigned long c = 1; ok && c < bpp; c++) {
				unsigned long nc = pc_walk_chain(
					sb, start_cluster, fci + c);
				if (nc != fc + c) {
					ok = 0;
					break;
				}
				if (sb->ops->block_at) {
					unsigned long nl =
						vfs_sb_block_to_lba(sb, nc);
					if (fc_lba ? nl != fc_lba + c * spb :
						     nl != 0) {
						ok = 0;
						break;
					}
				}
			}
			if (!ok) {
				if (run_count == 0) {
					if (split)
						sb->ops->unlock_map(sb);
					else
						vfs_sb_unlock_io(sb);
					return 0;
				}
				break;
			}
			page_lba = vfs_sb_block_to_lba(sb, fc);
		}

		/* A hole maps to LBA 0 (block_to_lba's sentinel — LBA 0 is the
		 * boot/superblock, never file data).  It must read as zeros, not
		 * as whatever is on the disk there.  End any run in progress
		 * before the hole; if the requested page itself is the hole,
		 * hand back a freshly zeroed page. */
		if (page_lba == 0) {
			if (run_count > 0)
				break;
			if (split)
				sb->ops->unlock_map(sb);
			else
				vfs_sb_unlock_io(sb);
			pc_page_t *zpg = pc_page_alloc();
			if (!zpg)
				return 0;
			zpg->cluster_id = cluster_id;
			zpg->sb = sb;
			zpg->page_index = page_index;
			mm_memset(zpg->data, 0, PAGE_SIZE);
			zpg->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
			pc_page_t *zr = pc_insert(zpg, hold);
			if (zr != zpg)
				pc_page_free(zpg);
			return zr;
		}

		if (run_count == 0) {
			run_start_lba = page_lba;
		} else if (page_lba != run_start_lba + run_sectors) {
			break;
		}

		run_sectors += spp;
		run_count++;
	}

	/* Mapping complete.  With a shared mapping lock the transfer below is
	 * lock-free (the run cannot be freed/reused under us: the caller holds
	 * the file's inode lock, which every data-freeing op takes exclusive).
	 * Without one, lock_io stays held across the transfer (old behaviour;
	 * released by pc_io_done below). */
	if (split)
		sb->ops->unlock_map(sb);
#define pc_io_done(sb)                          \
	do {                                    \
		if (!split)                     \
			vfs_sb_unlock_io((sb)); \
	} while (0)

	if (run_count == 0) {
		pc_io_done(sb);
		return 0;
	}

	// --- Single page fast path: read directly into page data ---
	if (run_count == 1) {
		pc_page_t *pg = pc_page_alloc();
		if (!pg) {
			pc_io_done(sb);
			return 0;
		}
		pg->cluster_id = cluster_id;
		pg->sb = sb;
		pg->page_index = page_index;
		if (pc_read_sectors(bdev, run_start_lba, run_sectors,
				    pg->data) != 0) {
			pc_page_free(pg);
			pc_io_done(sb);
			return 0;
		}
		pc_io_done(sb);
		unsigned long psb = page_index * PAGE_SIZE;
		if (psb + PAGE_SIZE > file_size) {
			unsigned long v = file_size - psb;
			mm_memset(pg->data + v, 0, PAGE_SIZE - v);
		}
		pg->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
		pc_page_t *r = pc_insert(pg, hold);
		if (r != pg)
			pc_page_free(pg);
		return r;
	}

	// --- Multi-page path: one big I/O, then distribute into pages ---
	unsigned long total_bytes = run_sectors * ss;
	void *buf = kalloc(total_bytes);
	if (!buf) {
		pc_page_t *pg = pc_page_alloc();
		if (!pg) {
			pc_io_done(sb);
			return 0;
		}
		pg->cluster_id = cluster_id;
		pg->sb = sb;
		pg->page_index = page_index;
		if (pc_read_sectors(bdev, run_start_lba, spp, pg->data) != 0) {
			pc_page_free(pg);
			pc_io_done(sb);
			return 0;
		}
		pc_io_done(sb);
		unsigned long psb = page_index * PAGE_SIZE;
		if (psb + PAGE_SIZE > file_size) {
			unsigned long v = file_size - psb;
			mm_memset(pg->data + v, 0, PAGE_SIZE - v);
		}
		pg->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
		pc_page_t *r = pc_insert(pg, hold);
		if (r != pg)
			pc_page_free(pg);
		return r;
	}

	if (pc_read_sectors(bdev, run_start_lba, run_sectors, buf) != 0) {
		kfree(buf);
		pc_io_done(sb);
		return 0;
	}
	pc_io_done(sb);

	// Distribute the big buffer into individual cache pages
	pc_page_t *result = 0;
	for (unsigned long i = 0; i < run_count; i++) {
		unsigned long pi = page_index + i;
		pc_page_t *pg = pc_page_alloc();
		if (!pg)
			break;
		pg->cluster_id = cluster_id;
		pg->sb = sb;
		pg->page_index = pi;
		mm_memcpy(pg->data, (uint8_t *)buf + i * PAGE_SIZE, PAGE_SIZE);

		unsigned long psb = pi * PAGE_SIZE;
		if (psb + PAGE_SIZE > file_size) {
			unsigned long v = file_size - psb;
			mm_memset(pg->data + v, 0, PAGE_SIZE - v);
		}

		/* read along with the one asked for: not used yet */
		pg->flags = PC_PAGE_VALID |
			    (i ? PC_PAGE_READAHEAD : PC_PAGE_REFERENCED);

		/* the requested page is the caller's: held when asked */
		pc_page_t *ins = pc_insert(pg, hold && i == 0);
		if (ins != pg)
			pc_page_free(pg);

		if (i == 0)
			result = ins;
		else
			__sync_fetch_and_add(&pc_stat_readahead, 1);
	}

	kfree(buf);
	return result;
#undef pc_io_done
}

// ============================================================================
// pagecache_get() — the primary read path
// ============================================================================

/* With `hold', the page is returned held for the caller (pagecache_put). */
static pc_page_t *pc_get(unsigned long cluster_id, unsigned long page_index,
			 unsigned long file_size, struct vfs_superblock *sb,
			 unsigned long start_cluster, int hold)
{
	VM_BUG_ON(sb == NULL);
	VM_BUG_ON(start_cluster < 2);
	if (!pc_initialized || !sb || start_cluster < 2)
		return 0;

	/* Deferred writeback does NOT happen here.
	 *
	 * Writing back takes the filesystem's I/O lock exclusively, and this is
	 * reached from the read path, which holds the metadata lock SHARED.
	 * Taking a writer while holding a reader is a deadlock, and it was only
	 * ever dormant because nothing put dirty pages in this cache for it to
	 * find -- writes went straight to the device.  Once they stopped doing
	 * that, the first read after a write wedged the machine.
	 *
	 * The periodic flush belongs where no filesystem lock is held: the
	 * commit thread picks it up (see the ordered-data flush in the journal
	 * commit), which is a context that owns its locks from the outside. */

	// 1. Try cache lookup (no I/O lock needed); held when asked
	pc_page_t *pg = pc_lookup(sb, cluster_id, page_index, hold);
	if (pg) {
		WARN_ON_ONCE(!(
			pc_flags(pg) &
			PC_PAGE_VALID)); /* lookup returned a page without PC_PAGE_VALID: stale insertion */
		__sync_fetch_and_add(&pc_stat_hits, 1);
		return pg;
	}

	// 2. Cache miss — need to read from disk
	__sync_fetch_and_add(&pc_stat_misses, 1);

	unsigned long file_pages = (file_size + PAGE_SIZE - 1) / PAGE_SIZE;
	if (page_index >= file_pages)
		return 0;

	pagecache_reclaim_if_needed();

	// 3. Try coalesced read: up to 64KB of contiguous pages in one transfer.
	//    (Handles its own locking: mapping under the driver's shared map
	//    lock when provided, transfer unlocked; else lock_io across both.)
	pc_page_t *result = pc_coalesced_read(sb, cluster_id, start_cluster,
					      page_index, file_size, hold);
	if (result)
		return result;

	// 4. Fallback for fragmented files (block_size < PAGE_SIZE with
	//    non-contiguous blocks inside a single page).  Collect the LBAs
	//    under the mapping lock first, then read them with the same
	//    locking policy as above.
	{
		const block_device_t *bdev = vfs_sb_bdev(sb);
		unsigned long bs = vfs_sb_block_size(sb);
		unsigned long ss = vfs_sb_sector_size(sb);
		unsigned long eoc = vfs_sb_end_of_chain(sb);
		unsigned long blocks_per_page = PAGE_SIZE / bs;
		if (blocks_per_page == 0)
			blocks_per_page = 1;
		unsigned long first_ci = page_index * blocks_per_page;
		/* PAGE_SIZE / bs is at most 8 (512-byte blocks). */
		unsigned long lbas[8];
		unsigned long nlba = 0;

		pc_page_t *new_pg = pc_page_alloc();
		if (!new_pg)
			return 0;
		new_pg->cluster_id = cluster_id;
		new_pg->sb = sb;
		new_pg->page_index = page_index;

		int split = (sb->ops->lock_map != 0);
		if (split)
			sb->ops->lock_map(sb);
		else
			vfs_sb_lock_io(sb);

		unsigned long cur_block =
			pc_walk_chain(sb, start_cluster, first_ci);
		if (cur_block == 0 || cur_block >= eoc) {
			if (split)
				sb->ops->unlock_map(sb);
			else
				vfs_sb_unlock_io(sb);
			pc_page_free(new_pg);
			return 0;
		}
		for (unsigned long c = 0; c < blocks_per_page && c < 8; c++) {
			if (cur_block == 0 || cur_block >= eoc)
				break;
			lbas[nlba++] = vfs_sb_block_to_lba(sb, cur_block);
			if (c + 1 < blocks_per_page)
				cur_block = vfs_sb_next_block(sb, cur_block);
		}
		if (split)
			sb->ops->unlock_map(sb);

		unsigned long secs_per_block = bs / ss;
		unsigned offset = 0;
		for (unsigned long c = 0; c < nlba; c++) {
			/* LBA 0 marks a hole (see block_to_lba): zero-fill the
			 * block rather than reading the on-disk superblock. */
			if (lbas[c] == 0) {
				mm_memset(new_pg->data + offset, 0, bs);
				offset += bs;
				continue;
			}
			int st = pc_read_sectors(bdev, lbas[c], secs_per_block,
						 new_pg->data + offset);
			if (st != 0) {
				if (!split)
					vfs_sb_unlock_io(sb);
				pc_page_free(new_pg);
				return 0;
			}
			offset += bs;
		}
		if (!split)
			vfs_sb_unlock_io(sb);

		if (offset < PAGE_SIZE)
			mm_memset(new_pg->data + offset, 0, PAGE_SIZE - offset);

		unsigned long page_start_byte = page_index * PAGE_SIZE;
		if (page_start_byte + PAGE_SIZE > file_size) {
			unsigned long valid_bytes = file_size - page_start_byte;
			mm_memset(new_pg->data + valid_bytes, 0,
				  PAGE_SIZE - valid_bytes);
		}

		new_pg->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
		result = pc_insert(new_pg, hold);
		if (result != new_pg)
			pc_page_free(new_pg);
		return result;
	}
}

pc_page_t *pagecache_get(unsigned long cluster_id, unsigned long page_index,
			 unsigned long file_size, struct vfs_superblock *sb,
			 unsigned long start_cluster)
{
	return pc_get(cluster_id, page_index, file_size, sb, start_cluster, 0);
}

pc_page_t *pagecache_get_held(unsigned long cluster_id,
			      unsigned long page_index,
			      unsigned long file_size,
			      struct vfs_superblock *sb,
			      unsigned long start_cluster)
{
	return pc_get(cluster_id, page_index, file_size, sb, start_cluster, 1);
}

// ============================================================================
// Mark a page dirty
// ============================================================================

void pagecache_mark_dirty(pc_page_t *page)
{
	if (!page)
		return;
	/* The caller's data first, then the look: writeback clears the flag and
	 * then reads the page, with no lock the writer holds, so either it sees
	 * the data or this sees the flag gone.  Without the barrier the data
	 * can still be on its way out of this processor when the flag is read,
	 * and the page ends up clean with data that never reached the disk. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (pc_flags(page) & PC_PAGE_DIRTY)
		return; // already dirty

	/* Not a page detached from the cache meanwhile: the invalidation sets
	 * DEAD and takes it off the dirty list under this lock, so a page
	 * added after that would stay on the list once it is freed. */
	uint64_t flags;
	spin_lock_irqsave(&pc_dirty_lock, &flags);
	if (!(pc_flags(page) & PC_PAGE_DEAD)) {
		pc_set_flags(page, PC_PAGE_DIRTY);
		dirty_list_add(page);
	}
	spin_unlock_irqrestore(&pc_dirty_lock, flags);
}

// ============================================================================
// Flush dirty pages for a specific file
// ============================================================================

/* ---- Writeback: merge neighbouring pages into one device command ---------
 *
 * What a block device charges for is the command, not the bytes: a hundred
 * separate 4KB writes cost a hundred round trips, while the same hundred pages
 * written as one command cost one.  Dirty pages that sit next to each other on
 * the device are therefore gathered and written together.
 *
 * They have to be copied to do it.  Cache pages are individual frames scattered
 * through memory, and a transfer needs one buffer, so a run is assembled in
 * this staging buffer first.  A memory copy against a device round trip is not
 * a close contest.
 */
#define PC_WB_RUN_MAX 32 /* pages per command -- 128KB */
static uint8_t *pc_wb_bounce;
static unsigned long pc_wb_bounce_pages;
static int pc_wb_bounce_busy; /* a batch is staging in it */

static void pc_wb_bounce_init(void)
{
	if (pc_wb_bounce || pc_wb_bounce_pages)
		return;
	pc_wb_bounce = (uint8_t *)kalloc(PC_WB_RUN_MAX * PAGE_SIZE);
	/* Recorded even on failure so this is attempted once: without the
	 * buffer writeback still works, one page per command. */
	pc_wb_bounce_pages = pc_wb_bounce ? PC_WB_RUN_MAX : 0;
}

/* Retire one written-back page: no longer dirty, no longer held for I/O.
 * Freed here when it was detached while being written back. */
static void pc_wb_retire(pc_page_t *p)
{
	uint64_t flags;

	pc_clear_flags(p, PC_PAGE_DIRTY);
	__sync_fetch_and_add(&pc_stat_writebacks, 1);
	spin_lock_irqsave(&pc_dirty_lock, &flags);
	dirty_list_remove(p);
	spin_unlock_irqrestore(&pc_dirty_lock, flags);
	pc_wb_release(p);
}

/* A page cleaned for an unlocked transfer that failed: dirty again (unless
 * a write made it so meanwhile, or its file let go of it). */
static void pc_wb_redirty(pc_page_t *p)
{
	uint64_t flags;

	spin_lock_irqsave(&pc_dirty_lock, &flags);
	if (!(pc_flags(p) & (PC_PAGE_DIRTY | PC_PAGE_DEAD))) {
		pc_set_flags(p, PC_PAGE_DIRTY);
		dirty_list_add(p);
	}
	spin_unlock_irqrestore(&pc_dirty_lock, flags);
}

/* Delayed allocation for a sorted batch of one-block pages: each run of
 * consecutive pages of one file whose blocks have no location yet goes to the
 * filesystem in one alloc_blocks() call, so it can place them contiguously.
 * The pages of a run it could not place are released (still dirty) and
 * dropped from the batch; the rest stay, in order.  Returns the new count.
 * Caller holds lock_io(); only called when the hook exists. */
static int pc_wb_delalloc_batch(vfs_superblock_t *sb, pc_page_t **batch, int n)
{
	int out = 0;

	for (int i = 0; i < n;) {
		pc_page_t *p = batch[i];
		int j;

		/* Invalidated pages are the main loop's to let go of. */
		if ((pc_flags(p) & PC_PAGE_DEAD) ||
		    !pc_wb_block_unplaced(sb, p->cluster_id, p->page_index)) {
			batch[out++] = p;
			i++;
			continue;
		}
		for (j = i + 1; j < n; j++) {
			pc_page_t *q = batch[j];

			if (q->cluster_id != p->cluster_id ||
			    q->page_index != batch[j - 1]->page_index + 1 ||
			    (pc_flags(q) & PC_PAGE_DEAD) ||
			    !pc_wb_block_unplaced(sb, q->cluster_id,
						  q->page_index))
				break;
		}
		if (pc_wb_alloc(sb, p->cluster_id, p->page_index,
				(unsigned long)(j - i)) < 0) {
			for (int k = i; k < j; k++)
				pc_wb_release(batch[k]);
		} else {
			for (int k = i; k < j; k++)
				batch[out++] = batch[k];
		}
		i = j;
	}
	return out;
}

/*
 * Write a batch of locked, dirty pages, merging neighbours.
 *
 * Only for the case where a block is exactly a page, which is what this
 * filesystem uses; the caller keeps its own per-page path for the others.
 * Returns the number of pages written.  Anything it could not place -- a page
 * with no block behind it -- is left dirty and unlocked for a later attempt.
 *
 * Without `split' it must be called with the filesystem's I/O lock held: it
 * walks the block mapping, which the lock protects, and the transfers run
 * under it too.  With `split' (vfs_sb_ops_t.wb_unlocked) the caller holds no
 * filesystem lock: the pages are mapped under the shared mapping lock, which
 * is then dropped, and the transfers run with no filesystem lock held --
 * counted in pc_wb_xfer, which the filesystem waits for before it hands a
 * freed block out again.
 */
static int pc_writeback_batch(vfs_superblock_t *sb, pc_page_t **batch, int n,
			      int split)
{
	unsigned long plba[PC_WB_RUN_MAX];
	unsigned long lbas[PC_WB_RUN_MAX];
	pc_page_t *run[PC_WB_RUN_MAX];
	const block_device_t *bdev = vfs_sb_bdev(sb);
	unsigned long ss = vfs_sb_sector_size(sb);
	unsigned long eoc = vfs_sb_end_of_chain(sb);
	unsigned long reserved_meta = vfs_sb_reserved_meta_block(sb);
	unsigned long spp = PAGE_SIZE / ss; /* sectors per page */
	int wrote = 0;
	int nrun = 0;

	/* This issues device commands and takes buffers, so it must be reached
	 * from a context that may block -- never from one with interrupts off. */
	might_sleep();
	BUG_ON(sb == NULL);
	BUG_ON(batch == NULL);
	VM_BUG_ON(n > PC_WB_RUN_MAX);

	pc_wb_bounce_init();

	/* Address order, so that pages which are adjacent on the device end up
	 * adjacent here.  The dirty list is in the order pages were first
	 * written, which is not the same thing -- and out of order, no two
	 * pages ever look mergeable.  Insertion sort: a batch is small and
	 * usually close to sorted already. */
	for (int i = 1; i < n; i++) {
		pc_page_t *key = batch[i];
		int j = i - 1;

		while (j >= 0 &&
		       (batch[j]->cluster_id > key->cluster_id ||
			(batch[j]->cluster_id == key->cluster_id &&
			 batch[j]->page_index > key->page_index))) {
			batch[j + 1] = batch[j];
			j--;
		}
		batch[j + 1] = key;
	}

	/* Late allocation first, so the loop below finds every page it may
	 * store with a location -- and so a run of such pages is placed in
	 * one piece. */
	if (!split && sb->ops->alloc_blocks)
		n = pc_wb_delalloc_batch(sb, batch, n);

	/* 1. Where each page goes, under the mapping lock.  A page with
	 * nowhere to go is let go of here and dropped from the batch. */
	if (split)
		sb->ops->lock_map(sb);
	for (int i = 0; i < n; i++) {
		pc_page_t *p = batch[i];
		unsigned long lba = 0;

		/* A page that has been invalidated is not written back.
		 *
		 * PC_PAGE_DEAD means pagecache_invalidate_file() wanted this
		 * page gone and could not have it, because it was locked --
		 * held by this writeback, or by a writer -- so it marked it and
		 * left the freeing to whoever unlocks it.  What invalidates a
		 * file is truncate, unlink, O_TRUNC or a rename over it, and
		 * ext4 then releases the blocks: by the time the page gets
		 * here its contents belong to a length the file no longer has,
		 * or to no file at all.
		 *
		 * Storing it would be wrong -- the blocks are gone, and if the
		 * allocator has handed them to another file, writing there
		 * would corrupt it.  Asking where it goes is equally pointless
		 * and is what produced "dirty page ... has no block behind it"
		 * on every truncated file: a warning about the system working
		 * as intended.  The dirty flag is not a claim on the data once
		 * the file has disowned it.
		 *
		 * Releasing it is what frees it (pc_wb_release), which is the
		 * whole point of the deferral. */
		if (p && (pc_flags(p) & PC_PAGE_DEAD)) {
			pc_wb_release(p);
			p = 0;
		}

		if (p) {
			unsigned long blk =
				pc_walk_chain(sb, p->cluster_id, p->page_index);

			if (blk == 0) {
				/* The walk did not reach it.  Before treating
				 * that as "there is no block", ask the
				 * filesystem to map the page directly, if it
				 * can.
				 *
				 * The two are not the same question.  A walk
				 * has to know where the file ends and takes
				 * that from the recorded size, so it stops
				 * short whenever the size lags the allocation
				 * -- and it is reached through a cached chain,
				 * which is one more thing that can fail to
				 * describe a block that exists.  The map
				 * consults the allocation itself, which is
				 * what the write path checked before it let
				 * the page be dirtied.
				 *
				 * Trusting the weaker answer here is not a
				 * missed optimisation: the page is dirty, so
				 * the choice is between storing it and losing
				 * it while pinning its memory for ever. */
				blk = vfs_sb_map_block(sb, p->cluster_id,
						       p->page_index);
			}

			if (blk == 0 || blk >= eoc ||
			    (reserved_meta && blk == reserved_meta)) {
				/* Nothing to write it to.  Leave it dirty --
				 * dropping it would lose the data silently --
				 * but SAY SO.
				 *
				 * A dirty page with no block behind it can
				 * never be stored and never becomes
				 * reclaimable, so it is not one lost write: it
				 * is a page held forever, and enough of them
				 * exhaust memory.  Whoever dirtied it should
				 * have established that the block existed.
				 * Silence here turns that mistake into an
				 * out-of-memory failure somewhere unrelated. */
				/* The id in hex as well as decimal: filesystems
				 * encode fields into it (ext4 packs a tag, an
				 * inode number and a logical index), and the
				 * decimal form of a tagged id is unreadable. */
				WARN_RATELIMIT(
					1,
					"pagecache: dirty page (file %lu = 0x%lx, page %lu, blk %lu, flags 0x%x) has no block behind it, and the filesystem cannot map one either - cannot be stored",
					p->cluster_id, p->cluster_id,
					p->page_index, blk,
					(unsigned)p->flags);
				pc_wb_release(p);
				p = 0;
			} else {
				lba = vfs_sb_block_to_lba(sb, blk);
				/* LBA 0 is the boot block, used as the sentinel
				 * for a hole -- never file data. */
				if (lba == 0) {
					/* With late allocation the hook was
					 * asked to place it just now. */
					WARN_RATELIMIT(
						sb->ops->alloc_blocks != NULL,
						"pagecache: dirty page (file 0x%lx, page %lu) still has no location after delayed allocation - stays dirty",
						p->cluster_id, p->page_index);
					pc_wb_release(p);
					p = 0;
				}
			}
		}

		batch[i] = p;
		plba[i] = lba;
	}
	if (split) {
		/* Counted before the lock is dropped: a filesystem that frees
		 * a block holds its metadata lock exclusively, and so sees
		 * every transfer mapped before the free. */
		__atomic_add_fetch(&sb->pc_wb_xfer, 1, __ATOMIC_SEQ_CST);
		sb->ops->unlock_map(sb);

		/* Clean BEFORE the transfer.  No filesystem lock keeps a
		 * write() out of the page now, and a write landing during the
		 * transfer must leave it dirty -- to be stored again -- not
		 * be wiped out by a retire after it.  A failed transfer makes
		 * the page dirty again (pc_wb_redirty). */
		for (int i = 0; i < n; i++) {
			uint64_t df;

			if (!batch[i])
				continue;
			spin_lock_irqsave(&pc_dirty_lock, &df);
			pc_clear_flags(batch[i], PC_PAGE_DIRTY);
			dirty_list_remove(batch[i]);
			spin_unlock_irqrestore(&pc_dirty_lock, df);
		}
	}

	/* 2. The transfers, neighbours merged.  The staging buffer is shared:
	 * a batch that finds it busy writes page by page. */
	int bounce = pc_wb_bounce &&
		     !__atomic_exchange_n(&pc_wb_bounce_busy, 1,
					  __ATOMIC_ACQUIRE);

	for (int i = 0; i <= n; i++) {
		pc_page_t *p = (i < n) ? batch[i] : 0;
		unsigned long lba = (i < n) ? plba[i] : 0;
		int mergeable = 0;

		if (i < n && !p)
			continue;
		if (p && nrun > 0 && nrun < PC_WB_RUN_MAX &&
		    lba == lbas[nrun - 1] + spp)
			mergeable = 1;

		/* Flush the run whenever this page cannot extend it. */
		if (nrun > 0 && (!p || !mergeable)) {
			int ok;

			if (bounce && nrun > 1) {
				for (int k = 0; k < nrun; k++)
					mm_memcpy(pc_wb_bounce +
							  (unsigned long)k *
								  PAGE_SIZE,
						  run[k]->data, PAGE_SIZE);
				ok = (pc_write_sectors(bdev, lbas[0],
						       spp * (unsigned long)nrun,
						       pc_wb_bounce) == 0);
			} else {
				ok = 1;
				for (int k = 0; k < nrun; k++)
					if (pc_write_sectors(bdev, lbas[k], spp,
							     run[k]->data) != 0)
						ok = 0;
			}

			for (int k = 0; k < nrun; k++) {
				if (ok && split) {
					/* cleaned before the transfer */
					__sync_fetch_and_add(
						&pc_stat_writebacks, 1);
					pc_wb_release(run[k]);
					wrote++;
				} else if (ok) {
					pc_wb_retire(run[k]);
					wrote++;
				} else {
					/* Still dirty: it did not reach the
					 * device, and forgetting that loses it. */
					if (split)
						pc_wb_redirty(run[k]);
					pc_wb_release(run[k]);
				}
			}
			nrun = 0;
		}

		if (p) {
			run[nrun] = p;
			lbas[nrun] = lba;
			nrun++;
		}
	}
	if (bounce)
		__atomic_store_n(&pc_wb_bounce_busy, 0, __ATOMIC_RELEASE);
	if (split)
		__atomic_sub_fetch(&sb->pc_wb_xfer, 1, __ATOMIC_SEQ_CST);
	VM_BUG_ON(nrun != 0);
	return wrote;
}

/* Does writeback of this filesystem run its transfers unlocked? */
static int pc_wb_split(vfs_superblock_t *sb)
{
	return sb->ops->wb_unlocked && sb->ops->lock_map &&
	       sb->ops->unlock_map && !sb->ops->alloc_blocks;
}

/* pc_writeback_batch with the filesystem's locking: the I/O lock around the
 * whole of it, or (wb_unlocked) the mapping lock around the mapping only. */
static int pc_writeback_batch_io(vfs_superblock_t *sb, pc_page_t **batch,
				 int n)
{
	int wrote;

	if (pc_wb_split(sb))
		return pc_writeback_batch(sb, batch, n, 1);
	vfs_sb_lock_io(sb);
	wrote = pc_writeback_batch(sb, batch, n, 0);
	vfs_sb_unlock_io(sb);
	return wrote;
}

/* Wait until no writeback transfer that runs without the filesystem's locks
 * is in flight on `sb' (vfs_sb_ops_t.wb_unlocked).  The caller holds the
 * filesystem lock that mapping takes, so no new one can start. */
void pagecache_wait_wb_transfers(struct vfs_superblock *sb)
{
	if (!sb)
		return;
	while (__atomic_load_n(&sb->pc_wb_xfer, __ATOMIC_SEQ_CST) != 0)
		sched_yield_in_kernel();
}

/*
 * Obtain the page covering `page_index` so the caller can write into it.
 *
 * The counterpart of pagecache_get() for the write path, and it differs in two
 * ways that matter:
 *
 *  - A write covering the WHOLE page needs no read first.  Every byte is about
 *    to be replaced, so fetching the old contents off the device is pure cost.
 *    A write covering only part of one must read them, or the bytes outside the
 *    written range would come back as whatever the page frame last held.
 *
 *  - A write may extend the file, so a page past the current end is legitimate.
 *    There is nothing on the device for it yet, and it starts as zeros -- which
 *    is what the unwritten part of a file reads as.
 *
 * The page is returned dirty-able but NOT yet dirty: the caller copies its data
 * in and then calls pagecache_mark_dirty(), so a page is never advertised as
 * needing writeback before it holds what is to be written back.
 */
pc_page_t *pagecache_get_for_write(unsigned long cluster_id,
				   unsigned long page_index,
				   unsigned long file_size,
				   struct vfs_superblock *sb,
				   unsigned long start_cluster, int full_page)
{
	pc_page_t *pg;
	unsigned long file_pages;

	might_sleep();
	VM_BUG_ON(sb == NULL);
	VM_BUG_ON(start_cluster < 2);
	if (!pc_initialized || !sb || start_cluster < 2)
		return 0;

	/* Held under the bucket lock -- the lock reclaim needs to take the
	 * page -- whoever else holds it: writeback that took it keeps its own
	 * hold (and its PC_PAGE_LOCKED) through this write. */
	pg = pc_lookup(sb, cluster_id, page_index, 1);
	if (pg) {
		__sync_fetch_and_add(&pc_stat_hits, 1);
		return pg;
	}

	__sync_fetch_and_add(&pc_stat_misses, 1);
	file_pages = (file_size + PAGE_SIZE - 1) / PAGE_SIZE;

	if (full_page || page_index >= file_pages) {
		/* Nothing worth preserving: either the caller replaces every
		 * byte, or the page lies past anything the file has held. */
		pc_page_t *np;

		pagecache_reclaim_if_needed();
		np = pc_page_alloc();
		if (!np)
			return 0;
		np->cluster_id = cluster_id;
		np->sb = sb;
		np->page_index = page_index;
		/* Zeroed, not merely claimed.  A partial write beyond the end
		 * of the file must read back as zeros outside its own range,
		 * never as whatever the previous owner of the frame left. */
		mm_memset(np->data, 0, PAGE_SIZE);
		np->flags = PC_PAGE_VALID | PC_PAGE_REFERENCED;
		pg = pc_insert(np, 1);
		if (pg != np)
			pc_page_free(np);
		return pg;
	}

	/* Partial write inside the file: the existing contents are part of the
	 * result, so read them the ordinary way (held as well). */
	return pc_get(cluster_id, page_index, file_size, sb, start_cluster, 1);
}

/*
 * Finish a write into a page taken with pagecache_get_for_write().
 *
 * Publishes the data -- the page becomes dirty only now, never before it holds
 * what is to be stored -- and releases the hold taken at the start.
 *
 * That hold is not bookkeeping.  Between handing a page out for writing and the
 * caller finishing its copy, the page is a perfectly ordinary clean cache page,
 * and reclaim on another processor is entitled to take it: it is not dirty, so
 * nothing is lost by dropping it, and the frame goes back to the allocator.
 * The copy then lands in memory belonging to whoever was given that frame next.
 * The damage appears far from here and looks nothing like a filesystem problem
 * -- a corrupted network buffer, a program exiting without a word.
 */
void pagecache_write_end(pc_page_t *page)
{
	if (!page)
		return;
	/* A page detached while we held it -- its file was truncated or
	 * removed -- is not published (mark_dirty refuses it): there is nobody
	 * to publish it to.  Releasing our reference frees it when it was the
	 * last. */
	pagecache_mark_dirty(page);
	pagecache_put(page);
}

/* Release a page taken for writing WITHOUT publishing it: the write failed and
 * the page holds nothing worth storing. */
void pagecache_write_abort(pc_page_t *page)
{
	if (!page)
		return;
	pagecache_put(page);
}

/*
 * Flush passes.  A flush takes each dirty page at most once: it stamps every
 * page it collects with its pass number (kept in pc_page_t._pad) and passes
 * over pages already carrying it.  A page that cannot be stored stays dirty
 * and unlocked where it is; without the stamp the collection loops below,
 * which go on while a batch comes back full, would take the same 32 or more
 * such pages again and again and never return.  Pages dirtied again after
 * this pass stored them are left to the next flush.
 */
static uint32_t pc_wb_pass_gen;

static uint32_t pc_wb_pass_begin(void)
{
	uint32_t pass = __atomic_add_fetch(&pc_wb_pass_gen, 1, __ATOMIC_RELAXED);

	/* 0 is what a page never taken carries */
	if (pass == 0)
		pass = __atomic_add_fetch(&pc_wb_pass_gen, 1, __ATOMIC_RELAXED);
	return pass;
}

/*
 * Store the dirty pages of a SET of files, in one pass over the dirty list.
 *
 * The per-file entry point below walks the whole list to find one file's
 * pages.  Calling it once per file therefore costs a full walk per file --
 * including for files that have nothing dirty -- which is worse than the
 * flush-everything it was meant to improve on.  A commit knows the whole set
 * up front, so it should pay for one walk, not one per member.
 */
int pagecache_flush_fileset(struct vfs_superblock *sb,
			    const unsigned long *ids, unsigned nids)
{
	int wrote = 0;
	uint64_t flags;

	might_sleep();
	BUG_ON(nids > 0 && ids == NULL);
	if (!pc_initialized || nids == 0 || !sb)
		return 0;

#define FLUSH_SET_BATCH 32
	pc_page_t *batch[FLUSH_SET_BATCH];
	int batch_count;
	uint32_t pass = pc_wb_pass_begin();

	do {
		batch_count = 0;
		spin_lock_irqsave(&pc_dirty_lock, &flags);
		pc_page_t *pg = pc_dirty_sentinel.dirty_next;
		while (pg != &pc_dirty_sentinel &&
		       batch_count < FLUSH_SET_BATCH) {
			uint32_t fl = pc_flags(pg);

			if ((fl & PC_PAGE_DIRTY) && !(fl & PC_PAGE_LOCKED) &&
			    pg->_pad != pass && pg->sb == sb) {
				for (unsigned i = 0; i < nids; i++) {
					if (pg->cluster_id != ids[i])
						continue;
					/* Taken for writeback -- unless
					 * reclaim took it meanwhile -- and
					 * held: on the dirty list it has the
					 * cache's reference. */
					if (!pc_test_and_set_flags(
						    pg, PC_PAGE_LOCKED)) {
						pc_page_get(pg);
						pg->_pad = pass;
						batch[batch_count++] = pg;
					}
					break;
				}
			}
			pg = pg->dirty_next;
		}
		spin_unlock_irqrestore(&pc_dirty_lock, flags);

		if (batch_count == 0)
			break;

		if (vfs_sb_block_size(sb) == PAGE_SIZE) {
			wrote += pc_writeback_batch_io(sb, batch, batch_count);
		} else {
			/* Block sizes that do not match a page keep the
			 * per-file path; this set walk is for the common one. */
			for (int i = 0; i < batch_count; i++)
				pc_wb_release(batch[i]);
			for (unsigned i = 0; i < nids; i++)
				wrote += pagecache_flush_file(sb, ids[i]);
			break;
		}
	} while (batch_count == FLUSH_SET_BATCH);

#undef FLUSH_SET_BATCH
	return wrote;
}

int pagecache_flush_file(struct vfs_superblock *sb, unsigned long cluster_id)
{
	might_sleep();
	VM_BUG_ON(cluster_id < 2);
	if (!pc_initialized || cluster_id < 2 || !sb)
		return 0;

	// Collect dirty pages for this cluster_id from the dirty list.
	// We iterate the dirty list, pluck pages belonging to this file,
	// and write them back.
	uint64_t flags;
	int wrote = 0;

// We'll iterate the dirty list safely.  Since we need to do I/O,
// we collect pages first, then flush them.
// Use a small on-stack batch to avoid dynamic allocation.
#define FLUSH_BATCH 32
	pc_page_t *batch[FLUSH_BATCH];
	int batch_count;
	uint32_t pass = pc_wb_pass_begin();

	do {
		batch_count = 0;
		spin_lock_irqsave(&pc_dirty_lock, &flags);
		pc_page_t *pg = pc_dirty_sentinel.dirty_next;
		while (pg != &pc_dirty_sentinel && batch_count < FLUSH_BATCH) {
			uint32_t fl = pc_flags(pg);

			/* Taken for writeback (unless reclaim took it
			 * meanwhile) and held, as in pagecache_flush_fileset. */
			if (pg->cluster_id == cluster_id && pg->sb == sb &&
			    (fl & PC_PAGE_DIRTY) && !(fl & PC_PAGE_LOCKED) &&
			    pg->_pad != pass &&
			    !pc_test_and_set_flags(pg, PC_PAGE_LOCKED)) {
				pc_page_get(pg);
				pg->_pad = pass;
				batch[batch_count++] = pg;
			}
			pg = pg->dirty_next;
		}
		spin_unlock_irqrestore(&pc_dirty_lock, flags);

		if (batch_count == 0)
			break;

		// Flush the batch under the FS-wide I/O lock via sb ops.
		const block_device_t *bdev = vfs_sb_bdev(sb);
		unsigned long bs = vfs_sb_block_size(sb);
		unsigned long ss = vfs_sb_sector_size(sb);
		unsigned long secs_per_block = bs / ss;
		unsigned long eoc = vfs_sb_end_of_chain(sb);
		unsigned long reserved_meta = vfs_sb_reserved_meta_block(sb);

		/* The ordinary case here: one block per page, so neighbouring
		 * pages sit on consecutive sectors and can go to the device
		 * together.  The per-page path below still covers the block
		 * sizes that do not divide evenly. */
		if (bs == PAGE_SIZE) {
			wrote += pc_writeback_batch_io(sb, batch, batch_count);
			continue;
		}

		vfs_sb_lock_io(sb);

		for (int i = 0; i < batch_count; i++) {
			pc_page_t *p = batch[i];
			int failed = 0;

			/* Invalidated while taken (truncate, unlink, the
			 * stream's id reused): its blocks are no longer its
			 * own -- never stored, freed by this release.  Same
			 * rule as pc_writeback_batch(). */
			if (pc_flags(p) & PC_PAGE_DEAD) {
				pc_wb_release(p);
				continue;
			}

			/* Late allocation: nowhere to store it yet, so it
			 * stays dirty. */
			if (pc_wb_delalloc_page(sb, p) < 0) {
				pc_wb_release(p);
				continue;
			}

			if (bs >= PAGE_SIZE) {
				unsigned long ppb = bs / PAGE_SIZE;
				if (ppb == 0)
					ppb = 1;

				unsigned long block_index = p->page_index / ppb;
				unsigned long sub_page = p->page_index % ppb;

				unsigned long disk_block = pc_walk_chain(
					sb, p->cluster_id, block_index);
				if (disk_block == 0 || disk_block >= eoc) {
					pc_wb_release(p);
					continue;
				}
				/* Guard against the FS-reserved metadata block (FAT32 root
                 * cluster) — writing user-data here would corrupt the root
                 * directory. */
				if (reserved_meta &&
				    disk_block == reserved_meta) {
					kprintf("pagecache: BUG: flush_file to reserved meta block! "
						"inode_id=%lu page_idx=%lu bi=%lu\n",
						p->cluster_id, p->page_index,
						block_index);
					pc_wb_release(p);
					continue;
				}

				unsigned long lba =
					vfs_sb_block_to_lba(sb, disk_block);

				/* lba 0 marks a hole: never persist a dirty
				 * page there (it is the superblock, and a hole
				 * needs allocation we do not do); leave dirty. */
				if (lba == 0) {
					pc_wb_release(p);
					continue;
				}
				if (bs == PAGE_SIZE) {
					if (pc_write_sectors(bdev, lba,
							     secs_per_block,
							     p->data) != 0)
						failed = 1;
				} else {
					void *tmp = kalloc(bs);
					if (!tmp ||
					    pc_read_sectors(bdev, lba,
							    secs_per_block,
							    tmp) != 0) {
						failed = 1;
					} else {
						mm_memcpy(
							(uint8_t *)tmp +
								sub_page *
									PAGE_SIZE,
							p->data, PAGE_SIZE);
						if (pc_write_sectors(
							    bdev, lba,
							    secs_per_block,
							    tmp) != 0)
							failed = 1;
					}
					if (tmp)
						kfree(tmp);
				}
			} else {
				unsigned long bpp = PAGE_SIZE / bs;
				unsigned long first_block_offset =
					p->page_index * bpp;

				unsigned long cur_block = pc_walk_chain(
					sb, p->cluster_id, first_block_offset);
				unsigned offset = 0;
				for (unsigned long c = 0; c < bpp; c++) {
					if (cur_block == 0 || cur_block >= eoc)
						break;
					unsigned long lba = vfs_sb_block_to_lba(
						sb, cur_block);
					/* Skip holes (lba 0) — never write the
					 * superblock. */
					if (lba != 0 &&
					    pc_write_sectors(bdev, lba,
							     secs_per_block,
							     p->data + offset) != 0)
						failed = 1;
					offset += bs;
					if (c + 1 < bpp)
						cur_block = vfs_sb_next_block(
							sb, cur_block);
				}
			}

			/* A failed write leaves the page dirty (it did not
			 * reach the device, and forgetting that loses it) and
			 * uncounted; else clean, off the dirty list, and
			 * released: freed here when it was detached while we
			 * wrote it. */
			if (failed) {
				pc_wb_release(p);
				continue;
			}
			pc_wb_retire(p);
			wrote++;
		}
		vfs_sb_unlock_io(sb);

	} while (batch_count == FLUSH_BATCH); // loop if we filled the batch

#undef FLUSH_BATCH
	return wrote;
}

// ============================================================================
// Flush all dirty pages
// ============================================================================

static int pagecache_flush_all_batch(uint32_t pass, vfs_superblock_t *only);

/*
 * Store up to `max_pages` dirty pages and stop, whether or not any remain.
 *
 * The bound is the point.  A writer that is made to do writeback must be
 * charged a piece of work proportional to what it produced, not the whole
 * backlog: the thread paying it is an ordinary program in the middle of a
 * write(), and in a graphical program that same thread is also servicing its
 * display connection.  Handing it every dirty page in the system stalls it for
 * as long as that takes, which is not a slow write -- it is a program that
 * stops answering, and the far end eventually gives up on it.
 *
 * Returns the number of pages stored.
 */
/* The same, for the pages of one filesystem only (`only' NULL: any). */
static int pagecache_flush_bounded_sb(vfs_superblock_t *only,
				      unsigned long max_pages)
{
	unsigned long done = 0;

	might_sleep();
	if (!pc_initialized || max_pages == 0)
		return 0;

	uint32_t pass = pc_wb_pass_begin();

	while (done < max_pages) {
		int n = pagecache_flush_all_batch(pass, only);

		if (n <= 0)
			break;
		done += (unsigned long)n;
	}
	return (int)done;
}

int pagecache_flush_bounded(unsigned long max_pages)
{
	return pagecache_flush_bounded_sb(NULL, max_pages);
}

/*
 * Store ONE batch of dirty pages, wherever they belong, and return how many.
 *
 * Split out so that callers can choose how much work to take on: the periodic
 * writeback wants everything, a writer being throttled wants a bounded amount.
 * Pages pass `pass` has taken already are left alone (pc_wb_pass_begin).
 * Returns 0 when there is nothing left to store.
 */
static int pagecache_flush_all_batch(uint32_t pass, vfs_superblock_t *only)
{
	might_sleep();
	if (!pc_initialized)
		return 0;

	int wrote = 0;
#define FLUSH_ALL_BATCH 32
	pc_page_t *batch[FLUSH_ALL_BATCH];
	int batch_count;

	/* Runs once.  Kept as a loop so that the `break` and `continue` inside
	 * still mean "this batch is finished", which is what they meant when
	 * this was the body of the flush-everything loop. */
	do {
		batch_count = 0;
		uint64_t flags;
		/* One filesystem per batch: the pages are written under that
		 * filesystem's I/O lock, through its block mapping.  The first
		 * page the walk can take decides which; pages of any other
		 * filesystem are left for the next batch.  An unmounting
		 * filesystem's pages are its own business (pc_dying). */
		vfs_superblock_t *sb = only;
		spin_lock_irqsave(&pc_dirty_lock, &flags);
		pc_page_t *pg = pc_dirty_sentinel.dirty_next;
		while (pg != &pc_dirty_sentinel &&
		       batch_count < FLUSH_ALL_BATCH) {
			uint32_t fl = pc_flags(pg);

			/* Taken for writeback (unless reclaim took it
			 * meanwhile) and held, as in pagecache_flush_fileset. */
			if ((fl & PC_PAGE_DIRTY) && !(fl & PC_PAGE_LOCKED) &&
			    pg->_pad != pass && pg->sb && !pg->sb->pc_dying &&
			    (!sb || pg->sb == sb) &&
			    !pc_test_and_set_flags(pg, PC_PAGE_LOCKED)) {
				pc_page_get(pg);
				pg->_pad = pass;
				batch[batch_count++] = pg;
				sb = pg->sb;
			}
			pg = pg->dirty_next;
		}
		if (batch_count)
			__atomic_add_fetch(&sb->pc_wb_active, 1,
					   __ATOMIC_ACQ_REL);
		spin_unlock_irqrestore(&pc_dirty_lock, flags);

		if (batch_count == 0)
			break;

		const block_device_t *bdev = vfs_sb_bdev(sb);
		unsigned long bs = vfs_sb_block_size(sb);
		unsigned long ss = vfs_sb_sector_size(sb);
		unsigned long secs_per_block = bs / ss;
		unsigned long eoc = vfs_sb_end_of_chain(sb);
		unsigned long reserved_meta = vfs_sb_reserved_meta_block(sb);

		/* The ordinary case here: one block per page, so neighbouring
		 * pages sit on consecutive sectors and can go to the device
		 * together.  The per-page path below still covers the block
		 * sizes that do not divide evenly. */
		if (bs == PAGE_SIZE) {
			wrote += pc_writeback_batch_io(sb, batch, batch_count);
			__atomic_sub_fetch(&sb->pc_wb_active, 1,
					   __ATOMIC_ACQ_REL);
			continue;
		}

		vfs_sb_lock_io(sb);

		for (int i = 0; i < batch_count; i++) {
			pc_page_t *p = batch[i];
			int failed = 0;

			/* Invalidated while taken (truncate, unlink, the
			 * stream's id reused): its blocks are no longer its
			 * own -- never stored, freed by this release.  Same
			 * rule as pc_writeback_batch(). */
			if (pc_flags(p) & PC_PAGE_DEAD) {
				pc_wb_release(p);
				continue;
			}

			/* Late allocation: nowhere to store it yet, so it
			 * stays dirty. */
			if (pc_wb_delalloc_page(sb, p) < 0) {
				pc_wb_release(p);
				continue;
			}

			if (bs >= PAGE_SIZE) {
				unsigned long ppb = bs / PAGE_SIZE;
				if (ppb == 0)
					ppb = 1;

				unsigned long block_index = p->page_index / ppb;
				unsigned long sub_page = p->page_index % ppb;

				unsigned long disk_block = pc_walk_chain(
					sb, p->cluster_id, block_index);
				if (disk_block == 0 || disk_block >= eoc) {
					pc_wb_release(p);
					continue;
				}
				if (reserved_meta &&
				    disk_block == reserved_meta) {
					kprintf("pagecache: BUG: flush_all to reserved meta block! "
						"inode_id=%lu page_idx=%lu bi=%lu\n",
						p->cluster_id, p->page_index,
						block_index);
					pc_wb_release(p);
					continue;
				}

				unsigned long lba =
					vfs_sb_block_to_lba(sb, disk_block);
				/* lba 0 marks a hole: never persist a dirty page
				 * there (superblock; needs allocation). */
				if (lba == 0) {
					pc_wb_release(p);
					continue;
				}
				if (bs == PAGE_SIZE) {
					if (pc_write_sectors(bdev, lba,
							     secs_per_block,
							     p->data) != 0)
						failed = 1;
				} else {
					void *tmp = kalloc(bs);
					if (!tmp ||
					    pc_read_sectors(bdev, lba,
							    secs_per_block,
							    tmp) != 0) {
						failed = 1;
					} else {
						mm_memcpy(
							(uint8_t *)tmp +
								sub_page *
									PAGE_SIZE,
							p->data, PAGE_SIZE);
						if (pc_write_sectors(
							    bdev, lba,
							    secs_per_block,
							    tmp) != 0)
							failed = 1;
					}
					if (tmp)
						kfree(tmp);
				}
			} else {
				unsigned long bpp = PAGE_SIZE / bs;
				unsigned long first_block_offset =
					p->page_index * bpp;

				unsigned long cur_block = pc_walk_chain(
					sb, p->cluster_id, first_block_offset);
				unsigned offset = 0;
				for (unsigned long c = 0; c < bpp; c++) {
					if (cur_block == 0 || cur_block >= eoc)
						break;
					unsigned long lba = vfs_sb_block_to_lba(
						sb, cur_block);
					/* Skip holes (lba 0) — never write the
					 * superblock. */
					if (lba != 0 &&
					    pc_write_sectors(bdev, lba,
							     secs_per_block,
							     p->data + offset) != 0)
						failed = 1;
					offset += bs;
					if (c + 1 < bpp)
						cur_block = vfs_sb_next_block(
							sb, cur_block);
				}
			}

			/* A failed write leaves the page dirty (it did not
			 * reach the device, and forgetting that loses it) and
			 * uncounted; else clean, off the dirty list, and
			 * released: freed here when it was detached while we
			 * wrote it. */
			if (failed) {
				pc_wb_release(p);
				continue;
			}
			pc_wb_retire(p);
			wrote++;
		}
		vfs_sb_unlock_io(sb);
		__atomic_sub_fetch(&sb->pc_wb_active, 1, __ATOMIC_ACQ_REL);
	} while (0);

#undef FLUSH_ALL_BATCH
	return wrote;
}

int pagecache_flush_all(void)
{
	int wrote = 0;
	uint32_t pass = pc_wb_pass_begin();

	might_sleep();
	for (;;) {
		int n = pagecache_flush_all_batch(pass, NULL);

		if (n <= 0)
			break;
		wrote += n;
	}
	return wrote;
}

// ============================================================================
// Sync (flush all + block device sync)
// ============================================================================

int pagecache_sync(void)
{
	int wrote = pagecache_flush_all();

	// Flush dirty inode metadata (sizes, attributes, etc.)
	extern int icache_flush_all(void);
	wrote += icache_flush_all();

	// Call block device sync if available, via the generic superblock.
	if (g_root_sb) {
		const block_device_t *bdev = vfs_sb_bdev(g_root_sb);
		if (bdev && bdev->sync) {
			vfs_sb_lock_io(g_root_sb);
			bdev->sync((block_device_t *)bdev);
			vfs_sb_unlock_io(g_root_sb);
		}
	}
	return wrote;
}

// ============================================================================
// Invalidation
// ============================================================================

/* The rest of taking a page out of the cache, once it is out of the hash:
 * off the LRU and the dirty list, marked DEAD -- under the dirty-list lock,
 * so a writer's pagecache_mark_dirty either comes before and is undone here
 * or comes after and sees DEAD -- and the cache's reference dropped.  Freed
 * now when nobody else holds it; a reader, writer or writeback holding it
 * frees it when it lets go, so a copy in flight never lands in a frame
 * somebody else owns by then. */
static void pc_detach(pc_page_t *pg)
{
	uint64_t lru_flags, df;

	spin_lock_irqsave(&pc_lru_lock, &lru_flags);
	// Fix clock hand if it points to this page
	if (pc_clock_hand == pg)
		pc_clock_hand = pg->lru_prev;
	lru_remove(pg);
	spin_unlock_irqrestore(&pc_lru_lock, lru_flags);

	spin_lock_irqsave(&pc_dirty_lock, &df);
	pc_set_flags(pg, PC_PAGE_DEAD);
	dirty_list_remove(pg);
	spin_unlock_irqrestore(&pc_dirty_lock, df);

	__sync_fetch_and_sub(&pc_stat_total_pages, 1);
	pagecache_put(pg);
}

/* Take out of the cache the pages of one file from page `first' on.  Only
 * the file's own pages are visited (its list in the per-file index), a
 * batch at a time: each is held (so it cannot be freed meanwhile) under the
 * file bucket's lock, then taken out of the hash under its own bucket's
 * lock -- unless something else took it out first -- and detached.  The
 * page after a full batch is held too, and the next batch starts there
 * while it is still on the list, so pages kept (below `first') are passed
 * once, not once a batch. */
static void pc_invalidate_pages(struct vfs_superblock *sb,
				unsigned long cluster_id, unsigned long first)
{
	unsigned long fb = pc_fkey(sb, cluster_id);
	pc_page_t *resume = 0;
	int busy = 0;

	for (;;) {
#define PC_INVAL_BATCH 32
		pc_page_t *batch[PC_INVAL_BATCH];
		pc_page_t *from = resume, *pg;
		int n = 0;
		uint64_t flags;

		resume = 0;
		spin_lock_irqsave(&pc_fhash[fb].lock, &flags);
		pc_file_t *f = pc_file_find_locked(fb, sb, cluster_id);

		pg = !f ? 0 : (from && from->file == f) ? from : f->pages;
		for (; pg && n < PC_INVAL_BATCH; pg = pg->f_next) {
			if (pg->page_index < first)
				continue;
			/* None left: reclaim is evicting it under its hash
			 * bucket's lock, and unlinks it in a moment. */
			if (refcount_inc_not_zero(&pg->refs))
				batch[n++] = pg;
			else
				busy = 1;
		}
		if (pg && refcount_inc_not_zero(&pg->refs))
			resume = pg;
		else if (pg)
			busy = 1; /* passed over: met again from the head */
		spin_unlock_irqrestore(&pc_fhash[fb].lock, flags);
#undef PC_INVAL_BATCH
		if (from)
			pagecache_put(from);
		if (n == 0 && !resume) {
			/* The end of the list: done, unless a page was busy
			 * on the way -- then once more from the head. */
			if (!busy || !f)
				return;
			busy = 0;
			__asm__ volatile("pause" ::: "memory");
			continue;
		}
		for (int i = 0; i < n; i++) {
			pc_page_t *bp = batch[i];
			unsigned long b =
				pc_hash_key(bp->cluster_id, bp->page_index);
			pc_file_t *dead = 0;
			int removed;

			spin_lock_irqsave(&pc_hash[b].lock, &flags);
			removed = hash_remove_locked(bp, b, &dead);
			spin_unlock_irqrestore(&pc_hash[b].lock, flags);
			if (dead)
				kfree(dead);
			if (removed)
				pc_detach(bp); /* the cache's reference */
			pagecache_put(bp); /* ours */
		}
	}
}

void pagecache_invalidate_file(struct vfs_superblock *sb,
			       unsigned long cluster_id)
{
	VM_BUG_ON(cluster_id < 2);
	if (!pc_initialized || cluster_id < 2)
		return;
	pc_invalidate_pages(sb, cluster_id, 0);
}

void pagecache_invalidate_range(struct vfs_superblock *sb,
				unsigned long cluster_id,
				unsigned long new_size)
{
	if (!pc_initialized || cluster_id < 2)
		return;
	// Invalidate pages with page_index >= ceil(new_size / PAGE_SIZE)
	pc_invalidate_pages(sb, cluster_id,
			    (new_size + PAGE_SIZE - 1) / PAGE_SIZE);
}

void pagecache_invalidate_all(void)
{
	if (!pc_initialized)
		return;

	for (unsigned long b = 0; b < pc_hash_n; b++) {
		for (;;) {
			uint64_t flags;
			pc_file_t *dead = 0;

			spin_lock_irqsave(&pc_hash[b].lock, &flags);
			pc_page_t *pg = pc_hash[b].head;
			if (pg) {
				pc_hash[b].head = pg->hash_next;
				pg->hash_next = 0;
				dead = pc_file_unlink(pg);
			}
			spin_unlock_irqrestore(&pc_hash[b].lock, flags);
			if (!pg)
				break;
			if (dead)
				kfree(dead);
			/* Same rule as the other invalidations: a held page
			 * is detached now and freed by whoever releases it. */
			pc_detach(pg);
		}
	}
}

/* Store every dirty page of one filesystem (syncfs, unmount).  The caller
 * keeps the filesystem alive for the duration.  Returns the pages stored. */
int pagecache_flush_sb(struct vfs_superblock *sb)
{
	int wrote = 0;

	might_sleep();
	if (!pc_initialized || !sb)
		return 0;
	uint32_t pass = pc_wb_pass_begin();
	for (;;) {
#define FLUSH_SB_BATCH 32
		unsigned long ids[FLUSH_SB_BATCH];
		unsigned n = 0;
		uint64_t flags;
		/* Every pass begun since this one, the flushes this loop
		 * runs included, has a number in [pass, newest]. */
		uint32_t window = __atomic_load_n(&pc_wb_pass_gen,
						  __ATOMIC_RELAXED) - pass;

		/* The files with dirty pages, a batch of distinct ids at a
		 * time; pagecache_flush_fileset() then takes their pages in one
		 * walk.  A page this pass met already, or one a flush begun
		 * since has taken, is passed over: one that flush could not
		 * store stays dirty, and taking it again would loop for as
		 * long as the device keeps failing (and a page dirtied again
		 * after it was stored is the next flush's, as everywhere). */
		spin_lock_irqsave(&pc_dirty_lock, &flags);
		for (pc_page_t *pg = pc_dirty_sentinel.dirty_next;
		     pg != &pc_dirty_sentinel && n < FLUSH_SB_BATCH;
		     pg = pg->dirty_next) {
			if (pg->sb != sb ||
			    (uint32_t)(pg->_pad - pass) <= window ||
			    !(pc_flags(pg) & PC_PAGE_DIRTY))
				continue;
			pg->_pad = pass;
			unsigned i;
			for (i = 0; i < n; i++)
				if (ids[i] == pg->cluster_id)
					break;
			if (i == n)
				ids[n++] = pg->cluster_id;
		}
		spin_unlock_irqrestore(&pc_dirty_lock, flags);
#undef FLUSH_SB_BATCH
		if (n == 0)
			break;
		wrote += pagecache_flush_fileset(sb, ids, n);
	}
	return wrote;
}

/* Take every page of one filesystem out of the cache, for good: the last step
 * of unmounting it, after its dirty pages were stored.  From here on no
 * writeback starts on the filesystem's pages, and the call returns only once
 * the writeback passes already running on them have finished -- after that
 * nothing in the cache refers to the superblock any more. */
void pagecache_invalidate_sb(struct vfs_superblock *sb)
{
	uint64_t lru_flags, dflags;

	if (!pc_initialized || !sb)
		return;
	/* Under both locks the writeback takers decide under. */
	spin_lock_irqsave(&pc_lru_lock, &lru_flags);
	spin_lock_irqsave(&pc_dirty_lock, &dflags);
	__atomic_store_n(&sb->pc_dying, 1, __ATOMIC_SEQ_CST);
	spin_unlock_irqrestore(&pc_dirty_lock, dflags);
	spin_unlock_irqrestore(&pc_lru_lock, lru_flags);

	while (__atomic_load_n(&sb->pc_wb_active, __ATOMIC_SEQ_CST) != 0)
		sched_yield_in_kernel();

	for (unsigned long b = 0; b < pc_hash_n; b++) {
		uint64_t flags;
		spin_lock_irqsave(&pc_hash[b].lock, &flags);

		pc_page_t **pp = &pc_hash[b].head;
		while (*pp) {
			pc_page_t *pg = *pp;
			if (pg->sb == sb) {
				*pp = pg->hash_next;
				pg->hash_next = 0;
				pc_file_t *dead = pc_file_unlink(pg);

				spin_unlock_irqrestore(&pc_hash[b].lock, flags);
				if (dead)
					kfree(dead);
				pc_detach(pg);
				spin_lock_irqsave(&pc_hash[b].lock, &flags);
				pp = &pc_hash[b].head;
				continue;
			}
			pp = &(*pp)->hash_next;
		}
		spin_unlock_irqrestore(&pc_hash[b].lock, flags);
	}
}

// ============================================================================
// Read-ahead
// ============================================================================

/* Bring [first, first+n) into the cache, clipped to the file.  Pages already
 * there cost one lookup; a missing one is read together with the missing
 * pages after it in one transfer where they are contiguous on disk (pc_get
 * coalesces). */
static void pc_readahead_window(unsigned long cluster_id, unsigned long first,
				unsigned long n, unsigned long file_size,
				struct vfs_superblock *sb,
				unsigned long start_cluster)
{
	unsigned long file_pages = (file_size + PAGE_SIZE - 1) / PAGE_SIZE;

	for (unsigned long p = first; p < first + n && p < file_pages; p++) {
		if (pc_cached(sb, cluster_id, p))
			continue;
		pc_page_t *pg = pc_get(cluster_id, p, file_size, sb,
				       start_cluster, 1);
		if (!pg)
			break; /* out of memory or an I/O error: the read
				* itself will meet it, not the read-ahead */
		pc_set_flags(pg, PC_PAGE_READAHEAD);
		pc_clear_flags(pg, PC_PAGE_REFERENCED); /* not used yet */
		__sync_fetch_and_add(&pc_stat_readahead, 1);
		pagecache_put(pg);
	}
}

/* Called for every page a read takes, after taking it.
 *
 * Sequential reading -- the page after the last one, or the first page of
 * the file -- opens a window of PC_READAHEAD_INIT pages after it.  The
 * reader stepping into the window's trigger pages opens the next window,
 * right after the current one and twice its size (up to PC_READAHEAD_MAX),
 * so the reads stay ahead of it and grow while it keeps going.  Anything
 * else is random access: the window is dropped, and nothing is read ahead
 * until reading turns sequential again.
 *
 * Between triggers a read costs no lookups at all -- the window is not
 * re-examined for every page, only fetched when it opens. */
void pagecache_readahead(pc_readahead_t *ra, unsigned long cluster_id,
			 unsigned long current_page, unsigned long file_size,
			 struct vfs_superblock *sb, unsigned long start_cluster)
{
	int seq;

	if (!ra || !pc_initialized)
		return;

	/* The start of the file counts as sequential while nothing else has
	 * been read -- from zeroed state as well as from pc_readahead_init(). */
	seq = current_page == ra->last_page_index + 1 ||
	      (current_page == 0 && ra->sequential_count == 0 &&
	       ra->ra_pages == 0);
	if (current_page == ra->last_page_index && ra->sequential_count > 0)
		return; /* the same page again: nothing new */
	ra->last_page_index = current_page;

	if (!seq) {
		ra->sequential_count = 0;
		ra->ra_pages = 0;
		ra->ra_async = 0;
		return;
	}
	ra->sequential_count++;

	/* The window lies ahead of the reader: pages before it were read
	 * ahead by the window before (or are the reader's own), so a reader
	 * there just keeps going. */
	if (ra->ra_pages <= 0 ||
	    current_page >= ra->ra_start + (unsigned long)ra->ra_pages) {
		/* No window, or the reader is past it: a fresh one. */
		ra->ra_start = current_page + 1;
		ra->ra_pages = PC_READAHEAD_INIT;
		ra->ra_async = PC_READAHEAD_INIT;
	} else if (current_page + (unsigned long)ra->ra_async >=
		   ra->ra_start + (unsigned long)ra->ra_pages) {
		/* Into the trigger: the next window, doubled. */
		int size = ra->ra_pages * 2;

		if (size > PC_READAHEAD_MAX)
			size = PC_READAHEAD_MAX;
		ra->ra_start += (unsigned long)ra->ra_pages;
		ra->ra_pages = size;
		ra->ra_async = size;
	} else {
		return; /* inside the window, before its trigger */
	}
	pc_readahead_window(cluster_id, ra->ra_start, (unsigned long)ra->ra_pages,
			    file_size, sb, start_cluster);
}

// ============================================================================
// Statistics
// ============================================================================

void pagecache_get_stats(pc_stats_t *stats)
{
	if (!stats)
		return;
	stats->hits = pc_stat_hits;
	stats->misses = pc_stat_misses;
	stats->readahead_pages = pc_stat_readahead;
	stats->evictions = pc_stat_evictions;
	stats->dirty_writebacks = pc_stat_writebacks;
	stats->total_pages = pc_stat_total_pages;
}

// ============================================================================
// Timer callback
// ============================================================================

/*
 * Keep the amount of written-but-not-yet-stored data bounded.
 *
 * A cached write returns without touching the device, which is the point of it
 * -- but it also means a program can dirty pages faster than they are written
 * back, and every dirty page is a page that cannot be reclaimed until it has
 * been.  Left alone, a program writing steadily consumes all of memory: not as
 * cache, which would be given back, but as data that MUST be kept.  What
 * follows is allocation failures in whichever program asks next.
 *
 * So past a limit the writer is made to do the writing.  Charging it to the
 * program producing the data is the point -- it is what makes a fast writer
 * slow down instead of the machine running out.
 *
 * Callers must be able to block, and must not be holding a lock that writeback
 * needs from the outside; the write path qualifies, holding the filesystem's
 * I/O lock (which is recursive) for writing.
 */
int pagecache_balance_dirty(vfs_superblock_t *sb)
{
	unsigned long dirty;
	uint64_t flags;

	if (!pc_initialized)
		return 0;

	spin_lock_irqsave(&pc_dirty_lock, &flags);
	dirty = pc_dirty_pages;
	spin_unlock_irqrestore(&pc_dirty_lock, flags);

	if (dirty < PC_DIRTY_LIMIT_PAGES)
		return 0;

	/* Enough to make progress against the limit, not enough to become a
	 * stall.  Whatever is still outstanding is the writeback thread's to
	 * finish; the next write() that is still over the limit takes another
	 * turn. */
	might_sleep();
	/* Only the writer's own filesystem: the writer holds that one's I/O
	 * lock, and taking another filesystem's from here would nest two
	 * filesystems' locks in an order a writer on the other one reverses. */
	return pagecache_flush_bounded_sb(sb, PC_DIRTY_WRITEBACK_BATCH);
}

/*
 * Do the periodic writeback the timer asked for, if it is due.
 *
 * Split from the timer (which cannot block) and from the cache lookups (which
 * run holding filesystem locks, where taking the I/O lock exclusively would
 * deadlock).  The caller must hold no filesystem lock -- a thread whose whole
 * job is this, rather than one that happened to touch a file.
 */
int pagecache_writeback_if_due(void)
{
	if (!pc_initialized)
		return 0;
	if (!pc_writeback_pending)
		return 0;
	might_sleep();
	pc_writeback_pending = 0;
	return pagecache_flush_all();
}

void pagecache_timer_tick(uint64_t ticks)
{
	if (!pc_initialized)
		return;
	// Set the writeback pending flag; actual flush happens on next cache
	// access (we can't do blocking I/O in an IRQ handler).
	if ((ticks % PC_WRITEBACK_INTERVAL) == 0) {
		pc_writeback_pending = 1;
	}
}
