// LikeOS Inode Cache
//
// Caches per-file metadata indexed by the FS-native inode identifier (FAT32
// start cluster, EXT4 inode number).  Reference counted: open handles hold
// refs; inodes stay cached after close.  Per-inode I/O locks enable
// concurrent cached reads without the FS-wide I/O lock.
//
// Hash table with per-bucket spinlocks.  LRU list for evicting
// zero-refcount inodes when the cache is full.
//
// All FS-specific I/O dispatches through vfs_superblock_t->ops, so this file
// references no FAT32 (or EXT4) symbols directly.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/icache.h>
#include <kernel/fs/vfs_sb.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/ke/sched.h>
#include <kernel/uapi/bug.h>
#include <kernel/fs/dcache.h>
#include <kernel/mm/vmscan.h>

// ============================================================================
// Hash table bucket
// ============================================================================

typedef struct {
	ic_inode_t *head;
	spinlock_t lock;
} ic_bucket_t;

static ic_bucket_t ic_hash[IC_HASH_BUCKETS];

// ============================================================================
// Global LRU list (doubly-linked circular with sentinel)
// Only zero-refcount inodes are on the LRU list.
// ============================================================================

static ic_inode_t ic_lru_sentinel;
static spinlock_t ic_lru_lock;
static volatile uint64_t ic_entry_count;
static volatile uint64_t ic_lru_count; /* unused inodes: what reclaim can free */
/* Bytes currently held in block-chain arrays (inode->chain), for the
 * reclaimable-cache figure icache_mem_bytes() reports.  Updated at every
 * chain kalloc/kfree; entry structs themselves are counted via
 * ic_entry_count * sizeof(ic_inode_t). */
static volatile uint64_t ic_chain_bytes;

static inline void ic_chain_account_free(const ic_inode_t *inode)
{
	if (inode->chain)
		__sync_fetch_and_sub(&ic_chain_bytes,
				     inode->chain_cap * sizeof(unsigned long));
}

// ============================================================================
// Statistics
// ============================================================================

static volatile uint64_t ic_stat_hits;
static volatile uint64_t ic_stat_misses;
static volatile uint64_t ic_stat_evictions;

// ============================================================================
// Initialization
// ============================================================================

static int ic_initialized = 0;
static int ic_shrinker_registered;
static struct vm_shrinker ic_shrinker;

void icache_init(void)
{
	BUILD_BUG_ON(IC_HASH_BUCKETS == 0);
	for (int i = 0; i < IC_HASH_BUCKETS; i++) {
		ic_hash[i].head = 0;
		spinlock_init(&ic_hash[i].lock, "icache");
	}
	ic_lru_sentinel.lru_prev = &ic_lru_sentinel;
	ic_lru_sentinel.lru_next = &ic_lru_sentinel;
	spinlock_init(&ic_lru_lock, "ic_lru");
	ic_entry_count = 0;
	ic_stat_hits = 0;
	ic_stat_misses = 0;
	ic_stat_evictions = 0;
	ic_lru_count = 0;
	ic_initialized = 1;
	if (!ic_shrinker_registered) {
		ic_shrinker_registered = 1;
		vm_register_shrinker(&ic_shrinker);
	}
}

// ============================================================================
// Hash function
// ============================================================================

/* A full 64-bit mix: every bit of the id reaches the bucket.  The multiply-
 * and-mask this replaces saw only the id's low bits, and an ext4 id keeps
 * the inode number in bits 32-62 with zeros below -- every ext4 inode went
 * to bucket 0, one chain walked by every lookup. */
static inline unsigned long ic_bucket_index(unsigned long start_cluster)
{
	unsigned long x = start_cluster;

	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdUL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53UL;
	x ^= x >> 33;
	return x & IC_HASH_MASK;
}

// ============================================================================
// LRU helpers (caller must hold ic_lru_lock)
// ============================================================================

static void ic_lru_add(ic_inode_t *n)
{
	ic_lru_count++;
	n->lru_next = ic_lru_sentinel.lru_next;
	n->lru_prev = &ic_lru_sentinel;
	ic_lru_sentinel.lru_next->lru_prev = n;
	ic_lru_sentinel.lru_next = n;
}

static void ic_lru_remove(ic_inode_t *n)
{
	if (n->lru_prev || n->lru_next)
		ic_lru_count--;
	if (n->lru_prev)
		n->lru_prev->lru_next = n->lru_next;
	if (n->lru_next)
		n->lru_next->lru_prev = n->lru_prev;
	n->lru_prev = 0;
	n->lru_next = 0;
}

/* Take a reference, and the inode off the LRU if it was unused.  The count
 * and the list change together, under the lock icache_unref() decides under:
 * taken apart, an inode being let go of by one task and opened by another at
 * the same moment ended up on the list while in use, and was added a second
 * time when it was closed -- a list that leads back to itself.  Returns the
 * count before. */
static int ic_ref_locked(ic_inode_t *n)
{
	uint64_t flags;
	int old;

	spin_lock_irqsave(&ic_lru_lock, &flags);
	old = n->refcount++;
	if (n->lru_prev || n->lru_next)
		ic_lru_remove(n);
	spin_unlock_irqrestore(&ic_lru_lock, flags);
	return old;
}

// ============================================================================
// Eviction — evict one zero-refcount inode from LRU tail
// ============================================================================

/* 1 when an inode was freed, 0 when every cached inode is in use. */
static int ic_evict_one(void)
{
	uint64_t lru_flags;
	spin_lock_irqsave(&ic_lru_lock, &lru_flags);

	ic_inode_t *victim = ic_lru_sentinel.lru_prev;
	if (victim == &ic_lru_sentinel) {
		spin_unlock_irqrestore(&ic_lru_lock, lru_flags);
		return 0; // empty
	}
	// Only evict zero-refcount inodes
	if (victim->refcount > 0) {
		// Walk backwards to find a zero-refcount candidate
		while (victim != &ic_lru_sentinel && victim->refcount > 0)
			victim = victim->lru_prev;
		if (victim == &ic_lru_sentinel) {
			spin_unlock_irqrestore(&ic_lru_lock, lru_flags);
			return 0; // all inodes are in use, can't evict
		}
	}
	ic_lru_remove(victim);
	spin_unlock_irqrestore(&ic_lru_lock, lru_flags);


	// Remove from hash bucket
	unsigned long bucket = ic_bucket_index(victim->start_cluster);
	uint64_t bucket_flags;
	spin_lock_irqsave(&ic_hash[bucket].lock, &bucket_flags);
	/* Taken again between the two locks?  icache_get() finds inodes in
	 * the hash and takes its reference under this bucket lock, so an
	 * inode it got hold of meanwhile is in use now -- or was, and its
	 * last put has parked it on the LRU again.  Either way it stays, and
	 * nothing is freed.  Checked under the LRU lock too (the order
	 * icache_get() takes them in): a put changes both under it. */
	{
		uint64_t lf;
		int keep;

		spin_lock_irqsave(&ic_lru_lock, &lf);
		keep = victim->refcount > 0 || victim->lru_prev ||
		       victim->lru_next;
		spin_unlock_irqrestore(&ic_lru_lock, lf);
		if (keep) {
			spin_unlock_irqrestore(&ic_hash[bucket].lock,
					       bucket_flags);
			return 1;
		}
	}
	ic_inode_t **pp = &ic_hash[bucket].head;
	while (*pp) {
		if (*pp == victim) {
			*pp = victim->hash_next;
			break;
		}
		pp = &(*pp)->hash_next;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, bucket_flags);

	ic_chain_account_free(victim);
	if (victim->chain)
		kfree(victim->chain);
	kfree(victim);
	__sync_fetch_and_sub(&ic_entry_count, 1);
	__sync_fetch_and_add(&ic_stat_evictions, 1);
	return 1;
}

/* ---- giving memory back ---------------------------------------------- */

static unsigned long ic_shrink_count(void *arg)
{
	(void)arg;
	return ic_lru_count;
}

static unsigned long ic_shrink_scan(void *arg, unsigned long nr)
{
	unsigned long freed = 0;

	(void)arg;
	while (freed < nr && ic_evict_one())
		freed++;
	return freed;
}

static struct vm_shrinker ic_shrinker = {
	.name = "icache",
	.count = ic_shrink_count,
	.scan = ic_shrink_scan,
};

// ============================================================================
// Lookup
// ============================================================================

ic_inode_t *icache_lookup(struct vfs_superblock *sb, unsigned long start_cluster)
{
	if (!ic_initialized || start_cluster < 2)
		return 0;

	unsigned long bucket = ic_bucket_index(start_cluster);
	uint64_t flags;
	spin_lock_irqsave(&ic_hash[bucket].lock, &flags);

	ic_inode_t *n = ic_hash[bucket].head;
	while (n) {
		if (n->start_cluster == start_cluster && n->sb == sb) {
			spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);
			__sync_fetch_and_add(&ic_stat_hits, 1);
			return n;
		}
		n = n->hash_next;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);
	__sync_fetch_and_add(&ic_stat_misses, 1);
	return 0;
}

/* Clear `flags' on a cached inode, if there is one.  Under the bucket
 * lock: an inode nobody holds can be freed by reclaim at any moment, so a
 * pointer from icache_lookup() must not be written through afterwards. */
void icache_clear_flags(struct vfs_superblock *sb, unsigned long start_cluster,
			uint32_t flags)
{
	if (!ic_initialized || start_cluster < 2)
		return;

	unsigned long bucket = ic_bucket_index(start_cluster);
	uint64_t bf;
	spin_lock_irqsave(&ic_hash[bucket].lock, &bf);
	for (ic_inode_t *n = ic_hash[bucket].head; n; n = n->hash_next) {
		if (n->start_cluster == start_cluster && n->sb == sb) {
			n->flags &= ~flags;
			break;
		}
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, bf);
}

// ============================================================================
// Get or create
// ============================================================================

ic_inode_t *icache_get(struct vfs_superblock *sb, unsigned long start_cluster,
		       unsigned long size,
		       unsigned int attr, unsigned long parent_cluster,
		       unsigned long dirent_cluster, unsigned int dirent_index,
		       uint16_t wrt_time, uint16_t wrt_date)
{
	might_sleep();
	VM_BUG_ON(start_cluster < 2);
	WARN_ON(start_cluster ==
		1); /* block-id 1 is reserved in FAT32; treated as invalid generically */
	if (!ic_initialized || start_cluster < 2)
		return 0;

	// Try lookup first
	unsigned long bucket = ic_bucket_index(start_cluster);
	uint64_t flags;
	spin_lock_irqsave(&ic_hash[bucket].lock, &flags);

	ic_inode_t *n = ic_hash[bucket].head;
	while (n) {
		if (n->start_cluster == start_cluster && n->sb == sb) {
			// Found — update metadata and bump refcount
			n->size = size;
			n->attr = attr;
			n->parent_cluster = parent_cluster;
			n->dirent_cluster = dirent_cluster;
			n->dirent_index = dirent_index;
			n->wrt_time = wrt_time;
			n->wrt_date = wrt_date;
			n->flags |= IC_VALID;
			WARN_ON_ONCE(
				n->refcount <
				0); /* negative refcount before icache_get bump: use-after-free or icache_unref overcounted */
			ic_ref_locked(n);
			spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);
			__sync_fetch_and_add(&ic_stat_hits, 1);
			return n;
		}
		n = n->hash_next;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);

	// Not found — allocate new inode (past the ceiling, an old one goes)
	while (ic_entry_count >= IC_MAX_ENTRIES && ic_evict_one())
		;

	ic_inode_t *inode = (ic_inode_t *)kalloc(sizeof(ic_inode_t));
	if (!inode)
		return 0;
	mm_memset(inode, 0, sizeof(ic_inode_t));
	inode->start_cluster = start_cluster;
	inode->sb = sb;
	WARN_ON(start_cluster < 2); /* inode start_cluster must be >= 2 */
	inode->size = size;
	inode->attr = attr;
	inode->parent_cluster = parent_cluster;
	inode->dirent_cluster = dirent_cluster;
	inode->dirent_index = dirent_index;
	inode->wrt_time = wrt_time;
	inode->wrt_date = wrt_date;
	inode->refcount = 1;
	inode->flags = IC_VALID;
	inode->io_locked = 0;
	spinlock_init(&inode->io_wait_lock, "inode_io");
	inode->chain = 0;
	inode->chain_len = 0;
	inode->chain_cap = 0;

	// Insert into hash bucket
	spin_lock_irqsave(&ic_hash[bucket].lock, &flags);
	inode->hash_next = ic_hash[bucket].head;
	ic_hash[bucket].head = inode;
	spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);

	__sync_fetch_and_add(&ic_entry_count, 1);
	__sync_fetch_and_add(&ic_stat_misses, 1);
	return inode;
}

// ============================================================================
// Reference counting
// ============================================================================

void icache_ref(ic_inode_t *inode)
{
	BUG_ON(inode == NULL);
	if (!inode)
		return;
	int old = ic_ref_locked(inode);
	WARN_ON(old <
		0); /* refcount was negative - use-after-free or corruption */
}

int icache_flag_if_referenced(struct vfs_superblock *sb,
			      unsigned long start_cluster, uint32_t flag)
{
	uint64_t bf, flags;
	int held = 0;

	if (!ic_initialized || start_cluster < 2)
		return 0;
	/* Found and used under the bucket lock: an unused inode can be freed
	 * by reclaim the moment that lock is dropped (ic_evict_one unhashes
	 * under it before freeing). */
	unsigned long bucket = ic_bucket_index(start_cluster);
	spin_lock_irqsave(&ic_hash[bucket].lock, &bf);
	for (ic_inode_t *n = ic_hash[bucket].head; n; n = n->hash_next) {
		if (n->start_cluster != start_cluster || n->sb != sb)
			continue;
		spin_lock_irqsave(&ic_lru_lock, &flags);
		if (n->refcount > 0) {
			n->flags |= flag;
			held = 1;
		}
		spin_unlock_irqrestore(&ic_lru_lock, flags);
		break;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, bf);
	return held;
}

int icache_unref_flagged(ic_inode_t *inode, uint32_t flag)
{
	uint64_t flags;
	int last = 0;

	if (!inode)
		return 0;
	spin_lock_irqsave(&ic_lru_lock, &flags);
	if (inode->refcount == 1 && (inode->flags & flag)) {
		/* The caller takes over: the reference is dropped here so
		 * nobody else can become the last one, and the flag with it
		 * so the answer is given exactly once. */
		inode->refcount = 0;
		inode->flags &= ~flag;
		last = 1;
		if (!(inode->flags & IC_DEAD))
			ic_lru_add(inode);
		spin_unlock_irqrestore(&ic_lru_lock, flags);
		if (inode->flags & IC_DEAD) {
			ic_chain_account_free(inode);
			if (inode->chain)
				kfree(inode->chain);
			kfree(inode);
		}
		return last;
	}
	spin_unlock_irqrestore(&ic_lru_lock, flags);
	icache_unref(inode);
	return 0;
}

void icache_unref(ic_inode_t *inode)
{
	if (!inode)
		return;
	/* Decrement and decide the inode's fate under the LRU lock so the free
     * decision is serialised with icache_remove(), which may have detached
     * this inode (IC_DEAD) while it was still referenced. */
	uint64_t flags;
	spin_lock_irqsave(&ic_lru_lock, &flags);
	int new_rc = --inode->refcount;
	if (new_rc < 0) {
		WARN(1, "icache_unref: refcount underflow on start_cluster=%lu",
		     inode->start_cluster);
		inode->refcount = 0;
		new_rc = 0;
	}
	if (new_rc == 0) {
		if (inode->flags & IC_DEAD) {
			/* Detached earlier (e.g. unlink of an open file); this was the
             * last reference, so free it now. */
			spin_unlock_irqrestore(&ic_lru_lock, flags);
			ic_chain_account_free(inode);
			if (inode->chain)
				kfree(inode->chain);
			kfree(inode);
			return;
		}
		/* Stays cached at refcount 0 for quick reopen; track in the LRU. */
		ic_lru_add(inode);
	}
	spin_unlock_irqrestore(&ic_lru_lock, flags);
}

// ============================================================================
// Metadata update
// ============================================================================

void icache_update_size(ic_inode_t *inode, unsigned long new_size)
{
	if (!inode)
		return;
	inode->size = new_size;
	inode->flags |= IC_DIRTY;
}

void icache_mark_dirty(ic_inode_t *inode)
{
	if (!inode)
		return;
	inode->flags |= IC_DIRTY;
}

// ============================================================================
// Flush dirty inode metadata to disk
// Write back the dirent entry in the parent directory.
// ============================================================================

int icache_flush(ic_inode_t *inode)
{
	if (!inode || !(inode->flags & IC_DIRTY))
		return 0;
	if (!inode->sb)
		return -1;

	/* Dispatch through the generic superblock op; the FS driver knows how
     * its inode metadata is laid out on disk.  Returns 0 on success. */
	int rc = vfs_sb_write_inode(inode->sb, inode);
	if (rc != 0)
		return rc;

	inode->flags &= ~IC_DIRTY;
	/* The dcache caches size from the on-disk dirent at lookup time.
     * After mutating that dirent the dcache must be invalidated or
     * subsequent stat() lookups will return the stale pre-flush size. */
	if (inode->parent_cluster)
		dcache_invalidate_dir(inode->sb, inode->parent_cluster);
	return 0;
}

int icache_flush_all(void)
{
	if (!ic_initialized)
		return 0;

	int flushed = 0;
	for (int b = 0; b < IC_HASH_BUCKETS; b++) {
		uint64_t flags;
		spin_lock_irqsave(&ic_hash[b].lock, &flags);
		ic_inode_t *n = ic_hash[b].head;
		while (n) {
			if (n->flags & IC_DIRTY) {
				/* Its filesystem stays while the flush runs:
				 * an unmount waits for this count to drain
				 * before it frees anything, and one that has
				 * begun stores its own inodes. */
				struct vfs_superblock *sb = n->sb;
				if (!sb || !vfs_sb_teardown_enter(sb)) {
					n = n->hash_next;
					continue;
				}
				spin_unlock_irqrestore(&ic_hash[b].lock, flags);
				icache_flush(n);
				vfs_sb_teardown_exit(sb);
				flushed++;
				spin_lock_irqsave(&ic_hash[b].lock, &flags);
				// Restart from head since list may have changed
				n = ic_hash[b].head;
				continue;
			}
			n = n->hash_next;
		}
		spin_unlock_irqrestore(&ic_hash[b].lock, flags);
	}
	return flushed;
}

// ============================================================================
// Removal (on unlink)
// ============================================================================

void icache_remove(struct vfs_superblock *sb, unsigned long start_cluster)
{
	if (!ic_initialized || start_cluster < 2)
		return;

	unsigned long bucket = ic_bucket_index(start_cluster);
	uint64_t flags;
	spin_lock_irqsave(&ic_hash[bucket].lock, &flags);

	ic_inode_t **pp = &ic_hash[bucket].head;
	while (*pp) {
		ic_inode_t *n = *pp;
		if (n->start_cluster == start_cluster && n->sb == sb) {
			/* Detach from the hash so no new lookup/ref can find it (the key
             * may be reused for a freshly allocated inode). */
			*pp = n->hash_next;
			spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);
			__sync_fetch_and_sub(&ic_entry_count, 1);

			uint64_t lru_flags;
			spin_lock_irqsave(&ic_lru_lock, &lru_flags);
			ic_lru_remove(n);
			n->flags |= IC_DEAD;
			/* Only the hash was holding the inode if no handle references it
             * (refcount 0); otherwise the last icache_unref() frees it. */
			int rc = n->refcount;
			spin_unlock_irqrestore(&ic_lru_lock, lru_flags);

			if (rc <= 0) {
				ic_chain_account_free(n);
				if (n->chain)
					kfree(n->chain);
				kfree(n);
			}
			return;
		}
		pp = &(*pp)->hash_next;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, flags);
}

/* Store the dirty inodes of one filesystem (syncfs, unmount).  The caller
 * keeps the filesystem alive.  Returns how many were written. */
int icache_flush_sb(struct vfs_superblock *sb)
{
	int flushed = 0;

	if (!ic_initialized || !sb)
		return 0;
	for (int b = 0; b < IC_HASH_BUCKETS; b++) {
		uint64_t flags;
		/* An inode whose store fails stays dirty; the walk resumes
		 * past it instead of meeting it again for ever. */
		unsigned skip = 0;
	again:
		spin_lock_irqsave(&ic_hash[b].lock, &flags);
		ic_inode_t *n = ic_hash[b].head;
		unsigned pos = 0;
		while (n) {
			if (pos >= skip && n->sb == sb && (n->flags & IC_DIRTY)) {
				spin_unlock_irqrestore(&ic_hash[b].lock, flags);
				if (icache_flush(n) != 0)
					skip = pos + 1;
				else
					flushed++;
				goto again;
			}
			n = n->hash_next;
			pos++;
		}
		spin_unlock_irqrestore(&ic_hash[b].lock, flags);
	}
	return flushed;
}

/* Forget every cached inode of one filesystem: unmount, after its inodes
 * were stored.  An entry still in use (there should be none
 * once nothing is open) is detached and left to its last icache_unref(). */
void icache_invalidate_sb(struct vfs_superblock *sb)
{
	if (!ic_initialized || !sb)
		return;
	for (int b = 0; b < IC_HASH_BUCKETS; b++) {
		uint64_t flags;
		spin_lock_irqsave(&ic_hash[b].lock, &flags);
		ic_inode_t **pp = &ic_hash[b].head;
		while (*pp) {
			ic_inode_t *n = *pp;
			if (n->sb != sb) {
				pp = &n->hash_next;
				continue;
			}
			*pp = n->hash_next;
			spin_unlock_irqrestore(&ic_hash[b].lock, flags);
			__sync_fetch_and_sub(&ic_entry_count, 1);

			uint64_t lru_flags;
			spin_lock_irqsave(&ic_lru_lock, &lru_flags);
			ic_lru_remove(n);
			n->flags |= IC_DEAD;
			int rc = n->refcount;
			spin_unlock_irqrestore(&ic_lru_lock, lru_flags);
			WARN_ON(rc > 0); /* an inode in use on an unmounted fs */
			if (rc <= 0) {
				ic_chain_account_free(n);
				if (n->chain)
					kfree(n->chain);
				kfree(n);
			}
			spin_lock_irqsave(&ic_hash[b].lock, &flags);
			pp = &ic_hash[b].head;
		}
		spin_unlock_irqrestore(&ic_hash[b].lock, flags);
	}
}

void icache_invalidate_all(void)
{
	if (!ic_initialized)
		return;

	for (int b = 0; b < IC_HASH_BUCKETS; b++) {
		uint64_t flags;
		spin_lock_irqsave(&ic_hash[b].lock, &flags);

		ic_inode_t *n = ic_hash[b].head;
		while (n) {
			ic_inode_t *next = n->hash_next;
			ic_chain_account_free(n);
			if (n->chain)
				kfree(n->chain);
			kfree(n);
			n = next;
		}
		ic_hash[b].head = 0;
		spin_unlock_irqrestore(&ic_hash[b].lock, flags);
	}

	uint64_t lru_flags;
	spin_lock_irqsave(&ic_lru_lock, &lru_flags);
	ic_lru_sentinel.lru_prev = &ic_lru_sentinel;
	ic_lru_sentinel.lru_next = &ic_lru_sentinel;
	spin_unlock_irqrestore(&ic_lru_lock, lru_flags);

	ic_entry_count = 0;
}

// ============================================================================
// Cluster chain cache
// ============================================================================

// Initial and growth factor for chain array.
#define CC_INIT_CAP 64
#define CC_MAX_CAP (1024 * 1024) // 1M entries ~ 8MB (generous)

// Extend chain_map from chain_len up to (and including) index `target_idx`.
// Caller must hold the FS-wide I/O lock (sb->ops->lock_io()) because
// sb->ops->next_block() touches the on-disk allocator state.
// Returns 1 on success, 0 on failure (past end of chain or alloc failure).
static int ic_chain_extend(ic_inode_t *inode, unsigned long target_idx,
			   vfs_superblock_t *sb)
{
	// Seed with start_cluster if empty
	if (inode->chain_len == 0) {
		if (!inode->chain) {
			unsigned long cap = CC_INIT_CAP;
			inode->chain = (unsigned long *)kalloc(
				cap * sizeof(unsigned long));
			if (!inode->chain)
				return 0;
			inode->chain_cap = cap;
			__sync_fetch_and_add(&ic_chain_bytes,
					     cap * sizeof(unsigned long));
		}
		inode->chain[0] = inode->start_cluster;
		inode->chain_len = 1;
	}

	unsigned long eoc = vfs_sb_end_of_chain(sb);
	while (inode->chain_len <= target_idx) {
		unsigned long last = inode->chain[inode->chain_len - 1];
		unsigned long next = vfs_sb_next_block(sb, last);
		if (next == 0 || next >= eoc)
			return 0; // end of chain

		// Grow array if needed
		if (inode->chain_len >= inode->chain_cap) {
			unsigned long new_cap = inode->chain_cap * 2;
			if (new_cap > CC_MAX_CAP)
				new_cap = CC_MAX_CAP;
			if (new_cap <= inode->chain_cap)
				return 0; // can't grow
			unsigned long *new_arr = (unsigned long *)kalloc(
				new_cap * sizeof(unsigned long));
			if (!new_arr)
				return 0;
			for (unsigned long i = 0; i < inode->chain_len; i++)
				new_arr[i] = inode->chain[i];
			kfree(inode->chain);
			__sync_fetch_and_add(&ic_chain_bytes,
					     (new_cap - inode->chain_cap) *
						     sizeof(unsigned long));
			inode->chain = new_arr;
			inode->chain_cap = new_cap;
		}

		inode->chain[inode->chain_len] = next;
		inode->chain_len++;
	}
	return 1;
}

/* Find a cached inode and take a reference on it, under the bucket lock --
 * the same rule icache_get() follows -- so reclaim, which frees only unused
 * inodes and only after unhashing them under that lock, cannot free it
 * while it is being used.  Put with icache_unref().  NULL when not cached. */
static ic_inode_t *ic_lookup_ref(struct vfs_superblock *sb,
				 unsigned long start_cluster)
{
	unsigned long bucket = ic_bucket_index(start_cluster);
	ic_inode_t *found = NULL;
	uint64_t bf;

	spin_lock_irqsave(&ic_hash[bucket].lock, &bf);
	for (ic_inode_t *n = ic_hash[bucket].head; n; n = n->hash_next) {
		if (n->start_cluster != start_cluster || n->sb != sb)
			continue;
		ic_ref_locked(n);
		found = n;
		break;
	}
	spin_unlock_irqrestore(&ic_hash[bucket].lock, bf);
	return found;
}

unsigned long icache_chain_get(unsigned long start_cluster, unsigned long idx,
			       struct vfs_superblock *sb)
{
	if (!ic_initialized || start_cluster < 2 || !sb)
		return 0;

	unsigned long eoc = vfs_sb_end_of_chain(sb);

	// Look up the inode (held: see ic_lookup_ref)
	ic_inode_t *inode = ic_lookup_ref(sb, start_cluster);
	if (!inode) {
		// No cached inode — fall back to linear walk via sb ops.
		unsigned long cur = start_cluster;
		for (unsigned long i = 0; i < idx; i++) {
			unsigned long next = vfs_sb_next_block(sb, cur);
			if (next == 0 || next >= eoc)
				return 0;
			cur = next;
		}
		return cur;
	}

	// The fast path (array read) and the slow path (ic_chain_extend, which
	// reallocs and kfree()s the old array) both touch inode->chain /
	// chain_len / chain_cap.  The pagecache read path reaches here holding the
	// filesystem metadata lock only SHARED (sb->ops->lock_map), so two
	// concurrent readers of the SAME inode race the array: a use-after-free of
	// the reallocated array, or two interleaved appends that skip/duplicate an
	// entry — either way a corrupt block map that later misdirects a
	// write-back to the wrong LBA.  (This became reachable when the mapping
	// phase moved from the exclusive I/O lock to the shared map lock.)
	//
	// Serialize per-inode with the sleeping per-inode I/O mutex: it is safe to
	// hold across ic_chain_extend's sleeping next_block()/kfree(), and readers
	// of DIFFERENT inodes never contend.  Chain teardown (icache_chain_invalidate,
	// eviction) runs only under the metadata lock held EXCLUSIVE, which excludes
	// every shared reader, so it needs no additional guard.  Reclaim frees
	// only inodes nobody holds, and this one is held until the end.
	icache_io_lock(inode);
	unsigned long result;
	if (idx < inode->chain_len)
		result = inode->chain[idx]; // fast path: already populated
	else if (ic_chain_extend(inode, idx, sb))
		result = inode->chain[idx];
	else
		result = 0;
	icache_io_unlock(inode);
	icache_unref(inode);
	return result;
}

void icache_chain_invalidate(struct vfs_superblock *sb,
			     unsigned long start_cluster)
{
	if (!ic_initialized || start_cluster < 2)
		return;

	ic_inode_t *inode = ic_lookup_ref(sb, start_cluster);
	if (!inode)
		return;

	if (inode->chain) {
		ic_chain_account_free(inode);
		kfree(inode->chain);
		inode->chain = 0;
		inode->chain_len = 0;
		inode->chain_cap = 0;
	}
	icache_unref(inode);
}

// ============================================================================
// Per-inode I/O lock
// ============================================================================

void icache_io_lock(ic_inode_t *inode)
{
	if (!inode)
		return;
	while (1) {
		uint64_t flags;
		spin_lock_irqsave(&inode->io_wait_lock, &flags);
		if (!inode->io_locked) {
			inode->io_locked = 1;
			task_sleep_lock_taken();
			spin_unlock_irqrestore(&inode->io_wait_lock, flags);
			return;
		}
		task_t *cur = sched_current();
		if (cur) {
			cur->wait_channel = (void *)&inode->io_locked;
			task_set_blocked(cur);
		}
		spin_unlock_irqrestore(&inode->io_wait_lock, flags);
		sched_schedule();
	}
}

void icache_io_unlock(ic_inode_t *inode)
{
	if (!inode)
		return;
	uint64_t flags;
	spin_lock_irqsave(&inode->io_wait_lock, &flags);
	if (inode->io_locked)
		task_sleep_lock_dropped();
	inode->io_locked = 0;
	spin_unlock_irqrestore(&inode->io_wait_lock, flags);
	sched_wake_channel((void *)&inode->io_locked);
}

// ============================================================================
// Statistics
// ============================================================================

void icache_get_stats(ic_stats_t *stats)
{
	if (!stats)
		return;
	stats->hits = ic_stat_hits;
	stats->misses = ic_stat_misses;
	stats->evictions = ic_stat_evictions;
	stats->total_entries = ic_entry_count;
}

uint64_t icache_mem_bytes(void)
{
	return ic_entry_count * sizeof(ic_inode_t) + ic_chain_bytes;
}
