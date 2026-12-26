// LikeOS Unified Page Cache
//
// Caches file data pages indexed by (inode_id, page_index).  `inode_id` is the
// filesystem's native inode identifier (FAT32 start cluster, EXT4 inode no.);
// the cache treats it as an opaque key.  All disk translation (block_to_lba,
// block-chain walking, dirty writeback) goes through vfs_superblock_t->ops,
// so this file has no FS-specific knowledge.
//
// CLOCK eviction on a global LRU ring.  Write-back dirty tracking.
// Sequential read-ahead.  SMP-safe with per-bucket spinlocks.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_PAGECACHE_H_
#define _KERNEL_PAGECACHE_H_

#include <kernel/uapi/types.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/sched.h>

struct vfs_superblock; /* forward — see vfs_sb.h                    */

// ============================================================================
// Configuration
// ============================================================================

/* Hash table size -- a power of 2.  This many at boot; pagecache_init sizes
 * the table to the machine's memory (a bucket per 4 pages of RAM, up to
 * PC_HASH_BUCKETS_MAX), so the chains stay short however much is cached. */
#define PC_HASH_BUCKETS 4096
#define PC_HASH_BUCKETS_MAX (1UL << 25) /* reached at 512 GB */

/* Buckets of the per-file index (see struct pc_file). */
#define PC_FILE_BUCKETS 16384

// Memory pressure thresholds (in free pages).
// Below LOW_WATERMARK: aggressive eviction, block new allocations.
// Below HIGH_WATERMARK: background eviction tries to reclaim.
#define PC_LOW_WATERMARK_PAGES 512 // ~2MB — critical, must evict now
#define PC_HIGH_WATERMARK_PAGES 2048 // ~8MB — start gentle background eviction

/* Read-ahead on sequential reads: the first window is PC_READAHEAD_INIT
 * pages past the page being read, each following one twice the size of the
 * one before, up to PC_READAHEAD_MAX (128 KB). */
#define PC_READAHEAD_INIT 4
#define PC_READAHEAD_MAX 32

// Dirty writeback interval in timer ticks (~100 Hz, so 500 = ~5 seconds)
#define PC_WRITEBACK_INTERVAL 500

/* Most pages that may be waiting to be written before a writer is made to do
 * the writing itself.  8MB: enough that ordinary bursts never touch it, small
 * enough that un-reclaimable data cannot crowd out the rest of the system. */
#define PC_DIRTY_LIMIT_PAGES 2048

/* Pages a throttled writer stores before it is let go, even if more remain.
 * 256 (1MB) is a few times a typical write, so the limit is pushed back
 * without the writer disappearing for as long as the whole backlog takes --
 * in a graphical program the stalled thread is also answering the display. */
#define PC_DIRTY_WRITEBACK_BATCH 256

// ============================================================================
// Page flags
// ============================================================================

#define PC_PAGE_VALID 0x01 // Page contains valid data
#define PC_PAGE_DIRTY 0x02 // Page modified, needs writeback
#define PC_PAGE_REFERENCED 0x04 // Accessed since last CLOCK sweep
/* Taken for writeback (a flush pass or reclaim storing it): one taker at a
 * time, set and cleared only by writeback.  Keeping the frame alive is the
 * reference count's job (pc_page_t.refs), not this bit's. */
#define PC_PAGE_LOCKED 0x08
#define PC_PAGE_READAHEAD 0x10 // Page was fetched by read-ahead
/* Detached from the cache while somebody still held it.
 *
 * Invalidation (unlink, truncate, an open that truncates) must make a page
 * unreachable at once, but it must not release the frame while another
 * processor is still copying into or out of it -- that hands the frame to a new
 * owner with a write already in flight against it, and the damage surfaces far
 * away as corrupted data in an unrelated program.  Such a page is taken off
 * every list, marked with this, and freed by whoever releases it. */
#define PC_PAGE_DEAD 0x20
/* Used again after its first use.  A page used once -- every page of a file
 * read or written from end to end -- is the first to go when memory is
 * wanted, however recent; one in repeated use gets another round. */
#define PC_PAGE_ACTIVE 0x40

// ============================================================================
// Structures
// ============================================================================

// Forward declaration
struct pc_page;

// A cached page of file data.
// Key: (cluster_id, page_index)
// cluster_id is the file's start_cluster (FAT32's de-facto inode number).
// page_index = file_offset / PAGE_SIZE.
typedef struct pc_page {
	// Cache key
	unsigned long cluster_id; // File identity (start_cluster)
	unsigned long page_index; // Page offset within file
	/* The filesystem the page belongs to: file ids are only unique within
	 * one filesystem, so two mounted filesystems can have the same ones.
	 * Also what writeback stores the page through. */
	struct vfs_superblock *sb;

	// Data
	uint64_t phys_addr; // Physical address of the 4KB data page
	uint8_t *data; // Virtual pointer (phys_to_virt of phys_addr)

	// State
	uint32_t flags; // PC_PAGE_* flags, changed atomically
	uint32_t _pad;
	/* References.  The cache holds one while the page can be found;
	 * everybody using the page outside the cache's locks (a copy into or
	 * out of it, writeback) holds one more.  The last one frees the
	 * frame. */
	refcount_t refs;

	// Hash chain (per-bucket singly-linked list)
	struct pc_page *hash_next;

	// Global LRU doubly-linked list (for CLOCK eviction)
	struct pc_page *lru_prev;
	struct pc_page *lru_next;

	// Dirty list (doubly-linked, only if PC_PAGE_DIRTY is set)
	struct pc_page *dirty_prev;
	struct pc_page *dirty_next;

	/* The file's own list of its cached pages (while in the hash), so
	 * that dropping a file's pages visits those pages only. */
	struct pc_page *f_prev;
	struct pc_page *f_next;
	struct pc_file *file;
} pc_page_t;

/* Per-file read-ahead state (one per open file, or per positioned read).
 *
 * A sequential reader has a window: the pages [ra_start, ra_start+ra_pages)
 * already read ahead.  Its last ra_async pages are the trigger: the reader
 * reaching the first of them starts the next window, so the reads stay a
 * window ahead of the reader instead of starting when it runs out.  Zeroed
 * (or pc_readahead_init()) is the state of a file nothing has been read
 * from. */
typedef struct pc_readahead {
	unsigned long last_page_index; // Last page accessed
	int sequential_count; // Consecutive sequential accesses
	int ra_pages; // Size of the current window, 0 for none
	unsigned long ra_start; // First page of the current window
	int ra_async; // Pages at the window's end that trigger the next one
} pc_readahead_t;

static inline void pc_readahead_init(pc_readahead_t *ra)
{
	ra->last_page_index = (unsigned long)-1;
	ra->sequential_count = 0;
	ra->ra_pages = 0;
	ra->ra_start = 0;
	ra->ra_async = 0;
}

// ============================================================================
// API
// ============================================================================

// Initialization (call during kernel init after mm is ready)
void pagecache_init(void);

// --- Core lookup / insert ---

// Look up a cached page.  Returns NULL if not cached.
// Sets PC_PAGE_REFERENCED on hit.  The page is NOT held: reclaim or an
// invalidation may free it once the lookup has returned.
pc_page_t *pagecache_lookup(struct vfs_superblock *sb, unsigned long cluster_id,
			    unsigned long page_index);

/* pagecache_lookup(), but the page returned is HELD (a reference), taken
 * under the hash-bucket lock, so reclaim cannot free it while the caller
 * uses it.  NULL when not cached (no I/O is ever done).  Release with
 * pagecache_put(). */
pc_page_t *pagecache_lookup_held(struct vfs_superblock *sb,
				 unsigned long cluster_id,
				 unsigned long page_index);

/* Put a page the FILESYSTEM filled into the cache, for data that does not
 * come straight off the device (decompressed, inline in a metadata record,
 * a partial block): a fresh page receives `len' bytes of `src' (len <=
 * PAGE_SIZE; src may be NULL when len is 0) and zeros after them, is marked
 * valid and clean, and only then becomes visible -- nobody can find it half
 * filled.  When the key (sb, cluster_id, page_index) is cached already the
 * cached page wins (it may be newer, even dirty): the new one is freed and
 * the cached one returned.  With `hold' the page returned is held (as
 * pagecache_get_held(); release with pagecache_put()), without it it is not
 * (as pagecache_get()).  NULL when out of memory or len > PAGE_SIZE.
 * May sleep (allocation); takes no filesystem lock and does no I/O, so it
 * is callable under any filesystem lock a read may hold, never under a
 * spinlock. */
pc_page_t *pagecache_install(struct vfs_superblock *sb,
			     unsigned long cluster_id, unsigned long page_index,
			     const void *src, unsigned long len, int hold);

// Fetch a page: lookup + read-from-disk on miss.
// Caller provides the filesystem superblock (for block translation +
// chain walking) and the file's first block_id (`start_cluster`).
// `file_size` is the file size in bytes (to avoid reading past EOF).
// Returns page with data, or NULL on error.
// This is the primary entry point for cached reads.
// The page is NOT held (as pagecache_lookup()); to copy out of it with
// reclaim unable to free it meanwhile, take it with pagecache_get_held().
pc_page_t *pagecache_get(unsigned long cluster_id, unsigned long page_index,
			 unsigned long file_size, struct vfs_superblock *sb,
			 unsigned long start_cluster);

// pagecache_get(), but the page returned is HELD (a reference): reclaim
// cannot free it while the caller copies out of it, and an invalidation
// leaves the frame to the last holder.  Release it with pagecache_put().
pc_page_t *pagecache_get_held(unsigned long cluster_id,
			      unsigned long page_index,
			      unsigned long file_size,
			      struct vfs_superblock *sb,
			      unsigned long start_cluster);

// Release a page taken with pagecache_get_held() (or a writer's hold, through
// pagecache_write_end/abort).  Frees it when it was the last reference.
void pagecache_put(pc_page_t *page);

// Insert a page into the cache (used internally and by write path).
// The caller provides a page with data already filled in.
// If a page with the same key exists, returns the existing one.
// The returned page is not held.
pc_page_t *pagecache_insert(pc_page_t *page);

// --- Write-back ---

// Mark a page dirty (adds to dirty list if not already there).
void pagecache_mark_dirty(pc_page_t *page);

// Flush all dirty pages for a specific file (cluster_id) to disk.
// Called on close, fsync.  Acquires the FS-wide I/O lock through the
// globally-registered superblock (g_root_sb) internally.
/* Obtain a page in order to WRITE into it.
 *
 * `full_page` says the caller will replace every byte, which lets the read of
 * the old contents be skipped.  A page past the current end of file is allowed
 * -- a write may extend it -- and starts as zeros.
 *
 * The caller copies its data in and then calls pagecache_mark_dirty(): the page
 * must not be advertised for writeback before it holds what is to be written. */
/* The returned page is HELD (a reference): it cannot be reclaimed or freed
 * until the caller releases it.  Without that, reclaim on another processor
 * is free to take the frame -- the page is clean until the copy finishes --
 * and the copy lands in memory belonging to somebody else.  Holds nest: a
 * page writeback has taken keeps writeback's hold through the write.
 * Release with exactly one of pagecache_write_end() (published) or
 * pagecache_write_abort() (discarded). */
pc_page_t *pagecache_get_for_write(unsigned long cluster_id,
				   unsigned long page_index,
				   unsigned long file_size,
				   struct vfs_superblock *sb,
				   unsigned long start_cluster, int full_page);

/* Publish the write and release the hold. */
void pagecache_write_end(pc_page_t *page);
/* Release the hold without publishing: the write failed. */
void pagecache_write_abort(pc_page_t *page);

/* Store the dirty pages of a set of files in ONE pass over the dirty list.
 * Flushing a set one file at a time costs a full walk per file, including for
 * files with nothing dirty -- worse than flushing everything. */
int pagecache_flush_fileset(struct vfs_superblock *sb,
			    const unsigned long *ids, unsigned nids);

int pagecache_flush_file(struct vfs_superblock *sb, unsigned long cluster_id);

/* Every dirty page of one filesystem (syncfs, unmount). */
int pagecache_flush_sb(struct vfs_superblock *sb);

// Flush all dirty pages globally. Called by periodic writeback timer.
int pagecache_flush_all(void);

// Sync: flush all + block sync. Called by sync() syscall.
int pagecache_sync(void);

// --- Eviction ---

// Try to reclaim `nr_pages` pages. Returns number actually reclaimed.
// Skips dirty pages (flushes them first if `flush_dirty` is true).
unsigned long pagecache_shrink(unsigned long nr_pages, int flush_dirty);

/* Free up to `nr_pages' clean pages, looking at up to `nr_scan' of them (0:
 * the whole cache, twice, so that a page in repeated use at the first look
 * can go at the second).  Works in short steps, so interrupts are never off
 * for long; never sleeps, never writes.  Returns how many it freed: less
 * than asked for with nr_scan 0 means there are no more to free now. */
unsigned long pagecache_reclaim(unsigned long nr_pages, unsigned long nr_scan);

// Check memory pressure and evict if necessary.
// Called from the page allocator when free pages are low.
void pagecache_reclaim_if_needed(void);
/* Ask the writeback thread to run, so dirty pages become reclaimable. */
void pagecache_request_writeback(void);

// --- Invalidation ---

// Invalidate all cached pages for a file. Used on unlink, truncate-to-0.
void pagecache_invalidate_file(struct vfs_superblock *sb,
			       unsigned long cluster_id);

// Invalidate pages beyond `new_size` bytes for a file. Used on truncate.
void pagecache_invalidate_range(struct vfs_superblock *sb,
				unsigned long cluster_id,
				unsigned long new_size);

// Invalidate the entire cache (e.g., filesystem unmount).
void pagecache_invalidate_all(void);

/* Drop every page of one filesystem and wait out writeback running on them:
 * the last cache step of an unmount, after pagecache_flush_sb(). */
void pagecache_invalidate_sb(struct vfs_superblock *sb);

// --- Read-ahead ---

// Trigger read-ahead based on file access pattern.
// `ra` is the per-file-handle read-ahead state.
// `current_page` is the page just accessed.
void pagecache_readahead(pc_readahead_t *ra, unsigned long cluster_id,
			 unsigned long current_page, unsigned long file_size,
			 struct vfs_superblock *sb,
			 unsigned long start_cluster);

// --- Statistics ---

typedef struct pc_stats {
	uint64_t hits; // Cache hits
	uint64_t misses; // Cache misses (disk reads)
	uint64_t readahead_pages; // Pages fetched by read-ahead
	uint64_t evictions; // Pages evicted
	uint64_t dirty_writebacks; // Dirty pages written back
	uint64_t total_pages; // Current number of cached pages
} pc_stats_t;

void pagecache_get_stats(pc_stats_t *stats);

// --- Timer callback ---

// Called from timer IRQ handler every PC_WRITEBACK_INTERVAL ticks.
// Schedules dirty writeback (deferred to a non-IRQ context).
void pagecache_timer_tick(uint64_t ticks);

/* Perform the periodic writeback the timer flagged, if one is due.
 *
 * Call only from a context holding NO filesystem lock: writing back takes the
 * I/O lock exclusively, and doing that while holding the metadata lock shared
 * -- which every read does -- deadlocks. */
int pagecache_writeback_if_due(void);

/* Bound the amount of written-but-not-yet-stored data: past PC_DIRTY_LIMIT_PAGES
 * the caller writes it back itself.  Every dirty page is un-reclaimable until
 * stored, so without this a steady writer consumes memory the system cannot get
 * back and later allocations fail.  Call from the write path, which can block. */
/* `sb' is the writer's filesystem: only its pages are stored here. */
int pagecache_balance_dirty(struct vfs_superblock *sb);

/* Wait for the writeback transfers running on `sb' with no filesystem lock
 * held (vfs_sb_ops_t.wb_unlocked) to finish.  The caller holds the lock the
 * mapping takes, so no new one starts meanwhile. */
void pagecache_wait_wb_transfers(struct vfs_superblock *sb);

/* Store at most `max_pages` dirty pages and return, whether or not more
 * remain.  For callers that must not be held up by the size of the backlog. */
int pagecache_flush_bounded(unsigned long max_pages);

#endif // _KERNEL_PAGECACHE_H_
