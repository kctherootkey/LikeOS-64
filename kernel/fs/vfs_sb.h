/* LikeOS — VFS superblock interface.
 *
 * Filesystem-independent abstraction between the cache layers
 * (dcache / icache / pagecache) and a concrete filesystem driver
 * (FAT32 today, EXT4 later).  Caches dispatch all FS-specific I/O
 * through `vfs_sb_ops_t`, so they never reference fat32_fs_t,
 * fat32_io_lock, fat32_next_cluster_cached, or any other driver
 * symbol directly.
 *
 *   dcache / icache / pagecache
 *               │
 *               ▼
 *           vfs_superblock_t  (this header)
 *               │
 *      ┌────────┴────────┐
 *      ▼                 ▼
 *    FAT32             EXT4
 *
 * Conventions
 * -----------
 *   block_id      – Filesystem-native data-area identifier.  On FAT32 this is
 *                   the cluster number; on extent-based filesystems it is the
 *                   first block of an extent.  The caches store and pass it
 *                   around as an opaque `unsigned long`.
 *   inode_no      – Filesystem-native inode identifier.  On FAT32 we reuse the
 *                   file's first cluster (a de-facto inode number); on EXT4
 *                   this is the inode-table index.
 *   end_of_chain  – Driver-defined sentinel returned by next_block() at the
 *                   end of a file's block chain.  FAT32 uses 0x0FFFFFF8;
 *                   EXT4 can use 0.  Caches treat any value >= the marker
 *                   (and 0) as "no more blocks".
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_VFS_SB_H_
#define _KERNEL_VFS_SB_H_

#include <kernel/uapi/types.h>
#include <kernel/dev/block/block.h>

struct ic_inode; /* forward — see icache.h                            */
struct vfs_superblock;
typedef struct vfs_superblock vfs_superblock_t;

typedef struct vfs_sb_ops {
	/* Size, in bytes, of one filesystem block.  FAT32 cluster size, EXT4
     * block size.  Pagecache uses this to decide pages-per-block vs
     * blocks-per-page. */
	unsigned long (*block_size)(vfs_superblock_t *sb);

	/* Underlying block device. */
	const block_device_t *(*bdev)(vfs_superblock_t *sb);

	/* Bytes per disk sector (typically 512). */
	unsigned long (*sector_size)(vfs_superblock_t *sb);

	/* Translate an FS-native block_id to an absolute LBA on bdev() (already
     * including any partition offset).  Returns 0 for block_id values that
     * cannot be mapped. */
	unsigned long (*block_to_lba)(vfs_superblock_t *sb,
				      unsigned long block_id);

	/* Threshold for the end-of-chain sentinel.  Cache code treats any
     * block_id value >= this (and == 0) as "no more data". */
	unsigned long (*end_of_chain_marker)(vfs_superblock_t *sb);

	/* Walk the block chain by one step.  Returns the next block_id after
     * `cur_block`, or 0 / end_of_chain_marker at EOF.  Caller must hold
     * lock_io() to keep the on-disk allocator state stable. */
	unsigned long (*next_block)(vfs_superblock_t *sb,
				    unsigned long cur_block);

	/* Map a file's Nth block directly, without walking to it.  OPTIONAL:
     * null for a filesystem whose blocks can only be reached in order.
     *
     * next_block() describes a CHAIN, which is what a FAT is; a filesystem
     * with a block map (ext4's extent tree) can answer for block N straight
     * out, and the two answers are not always the same.  A walk has to decide
     * where the file ends, and it does that from the recorded size -- so a
     * size that lags the allocation ends the walk short of blocks the file
     * demonstrably owns.  The map has no such second opinion.
     *
     * That matters for writeback, which must not conclude "no block" from a
     * cache or a length when the filesystem itself can still map the page:
     * the page is DIRTY, so the alternative to storing it is losing it and
     * pinning its memory for ever.  Returns a block_id, or 0 if the block
     * genuinely has nothing behind it (a hole, or past the end).  Called with
     * lock_map() held shared. */
	unsigned long (*map_block)(vfs_superblock_t *sb, unsigned long chain_id,
				   unsigned long block_index);

	/* The id of block N of a chain, straight from N.  OPTIONAL: for a
	 * filesystem whose ids are positional (ext4: block N of inode I is
	 * EXT4_BID_ENC(I, N)), where walking -- and caching the walk per
	 * inode, which caps how far it can reach -- is pointless.  Same answer
	 * as N steps of next_block(): the id, or 0 past the end of the chain
	 * (the recorded length).  Called with lock_map() or lock_io() held. */
	unsigned long (*block_at)(vfs_superblock_t *sb, unsigned long chain_id,
				  unsigned long block_index);

	/* Persist a dirty inode's metadata to disk.  The driver translates the
     * generic ic_inode_t fields (size, etc.) plus its own fs_private data
     * back into the on-disk inode/dirent layout.  Takes lock_io() as needed
     * internally.  Returns 0 on success. */
	int (*write_inode)(vfs_superblock_t *sb, struct ic_inode *inode);

	/* Filesystem-level sleeping mutex.  Held by cache code across multi-step
     * disk operations (chain walks, page flushes) so the driver's allocator
     * sees a consistent view. */
	void (*lock_io)(vfs_superblock_t *sb);
	void (*unlock_io)(vfs_superblock_t *sb);

	/* OPTIONAL shared-mode mapping lock.  When a driver provides these, the
     * pagecache holds them (instead of lock_io) around the block-mapping
     * calls only (next_block / block_to_lba) and performs the data transfer
     * with NO filesystem lock held — the driver must then fence data-block
     * lifetime itself (e.g. per-inode locks that exclude truncate/free
     * while a read is in flight).  Drivers that leave these NULL keep the
     * old behaviour: lock_io held across mapping AND transfer. */
	void (*lock_map)(vfs_superblock_t *sb);
	void (*unlock_map)(vfs_superblock_t *sb);

	/* A block_id that the driver reserves for metadata and that user data
     * must never be written to (FAT32 root cluster).  Pagecache's flush
     * paths guard against this to avoid corrupting the root dir.  Drivers
     * with no such concept may return 0. */
	unsigned long (*reserved_meta_block)(vfs_superblock_t *sb);

	/* OPTIONAL delayed allocation.  NULL in every filesystem that gives a
	 * written block its disk location before the page is dirtied (FAT32,
	 * ext4): writeback then never calls it.
	 *
	 * A filesystem with delayed allocation lets write() only RESERVE space
	 * and dirty the page; the block keeps mapping to LBA 0 (block_at()
	 * gives its positional id, block_to_lba() gives 0) until writeback
	 * asks for it to be placed.  Writeback calls this hook, before it
	 * computes any LBA, for a dirty page at least one of whose blocks
	 * has no disk location (block_at()/map_block() give 0, or
	 * block_to_lba() of the id gives 0):
	 *
	 *   chain_id     the stream (pc_page_t.cluster_id of the page)
	 *   first_block  block index (in block_size() units) of the range
	 *   count        blocks in the range, >= 1:
	 *                  block == page:  a run of consecutive dirty pages of
	 *                                  the stream that all lack a location
	 *                                  (at most 32 at a time);
	 *                  block <  page:  the PAGE_SIZE / block_size blocks of
	 *                                  the one page;
	 *                  block >  page:  the one block holding the page.
	 *
	 * The driver gives a disk location to every block of the range that
	 * write() reserved (it may place more -- the rest of the reserved
	 * extent -- to get contiguous allocations), so that block_at() and
	 * block_to_lba() map it to a non-zero LBA once this returns.  Blocks of
	 * the range that are genuine holes (nothing reserved, the page holds
	 * zeros there) may stay holes.  Returns:
	 *
	 *   0                  done: writeback maps the range again and writes
	 *   VFS_SB_ALLOC_NONE  nothing of the range awaits allocation:
	 *                      writeback goes on exactly as without the hook
	 *   < 0 (ST_*)         failed: the page(s) stay dirty and are retried
	 *                      by later writeback passes; writeback logs it
	 *                      (rate limited).  Writeback cannot hand the error
	 *                      to anybody, so the DRIVER records it on the
	 *                      stream for fsync()/close()/syncfs() to report.
	 *
	 * Context: writeback (pagecache_flush_file / _fileset / _sb / _all /
	 * _bounded, pagecache_balance_dirty, reclaim) holds lock_io() -- for a
	 * driver with lock_map() that is the metadata lock EXCLUSIVE -- and
	 * none of the cache's spinlocks; the pages concerned are held and
	 * taken for writeback (PC_PAGE_LOCKED).  The call may be nested in the
	 * driver's own write path (balance_dirty from write(), which holds
	 * lock_io() recursively), and may concern any stream of the
	 * filesystem.  So the hook must NOT take a per-stream/per-inode lock
	 * or anything else ordered above the metadata lock, and must not call
	 * back into a writeback entry point (pagecache_flush_*,
	 * pagecache_balance_dirty) or invalidate the stream's pages.  It may
	 * sleep, take the allocator lock and lower locks, and do device I/O
	 * (bitmap reads/writes through the driver's write chokepoint).  If it
	 * reads or dirties the driver's own metadata pages in the cache
	 * (pagecache_get*, pagecache_get_for_write), those calls take
	 * lock_map() or lock_io() again under this lock_io() hold, so the
	 * driver's metadata lock must grant that recursion to its exclusive
	 * owner (shared under exclusive included).  The
	 * mapping it changes must be read only under lock_map() / lock_io(),
	 * which is how the cache reads it.  Ordering on disk is the driver's:
	 * writeback stores the data right after the hook returns, under the
	 * same lock_io() hold; the record that references the new blocks
	 * (inode / MFT record) is written later by write_inode() or the
	 * driver's own metadata flush. */
	int (*alloc_blocks)(vfs_superblock_t *sb, unsigned long chain_id,
			    unsigned long first_block, unsigned long count);

	/* OPTIONAL, with lock_map() and without alloc_blocks(): writeback
	 * maps its pages under lock_map() and writes them with NO filesystem
	 * lock held, as reads do.  A page is taken for writeback (locked),
	 * so it is not stored twice; what the driver must fence is the
	 * blocks: a block freed while a transfer to it may be in flight must
	 * not be handed out again before pagecache_wait_wb_transfers(sb)
	 * returns, and a commit that promises data before the metadata
	 * referring to it waits the same way.  Transfers in flight are
	 * counted in vfs_superblock.pc_wb_xfer. */
	int wb_unlocked;
} vfs_sb_ops_t;

/* vfs_sb_ops_t.alloc_blocks(): nothing in the range awaits allocation. */
#define VFS_SB_ALLOC_NONE 1

struct vfs_superblock {
	const vfs_sb_ops_t *ops;
	void *fs_private; /* fat32_fs_t*, ext4_fs_t*, ...        */
	/* Unmount handshake with the page cache's writeback.  pc_dying is set
	 * (under the cache's LRU and dirty-list locks) when the filesystem is
	 * going away: no writeback pass takes its pages after that.
	 * pc_wb_active counts the passes that took some before, and the
	 * unmount waits for it to reach zero before the superblock is freed.
	 * Both start at zero with the zeroed filesystem structure. */
	volatile int pc_dying;
	volatile int pc_wb_active;
	/* Writeback transfers running with no filesystem lock held
	 * (vfs_sb_ops_t.wb_unlocked). */
	volatile int pc_wb_xfer;
};

/* Globally-registered root superblock.  Installed by the FS mount path
 * (fat32_mount today, ext4_mount tomorrow).  NULL before mount.  The
 * caches use this when they need to flush back without an explicit sb. */
extern vfs_superblock_t *g_root_sb;

/* Enter / leave a stretch of cache code that calls into a filesystem it found
 * through a cached object rather than through an operation on the filesystem
 * itself (writeback, a whole-cache inode flush).  enter() answers 0 when the
 * filesystem is being unmounted, and then nothing may be done with it.  The
 * count is raised before the flag is read and the unmount sets the flag
 * before it reads the count, both in sequential consistency, so either the
 * caller sees the flag or the unmount sees the caller. */
static inline int vfs_sb_teardown_enter(vfs_superblock_t *sb)
{
	__atomic_add_fetch(&sb->pc_wb_active, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&sb->pc_dying, __ATOMIC_SEQ_CST)) {
		__atomic_sub_fetch(&sb->pc_wb_active, 1, __ATOMIC_SEQ_CST);
		return 0;
	}
	return 1;
}

static inline void vfs_sb_teardown_exit(vfs_superblock_t *sb)
{
	__atomic_sub_fetch(&sb->pc_wb_active, 1, __ATOMIC_SEQ_CST);
}

/* Convenience wrappers (compile-out at -O). */
static inline unsigned long vfs_sb_block_size(vfs_superblock_t *sb)
{
	return sb->ops->block_size(sb);
}

static inline const block_device_t *vfs_sb_bdev(vfs_superblock_t *sb)
{
	return sb->ops->bdev(sb);
}

static inline unsigned long vfs_sb_sector_size(vfs_superblock_t *sb)
{
	return sb->ops->sector_size(sb);
}

static inline unsigned long vfs_sb_block_to_lba(vfs_superblock_t *sb,
						unsigned long block_id)
{
	return sb->ops->block_to_lba(sb, block_id);
}

static inline unsigned long vfs_sb_end_of_chain(vfs_superblock_t *sb)
{
	return sb->ops->end_of_chain_marker(sb);
}

static inline unsigned long vfs_sb_next_block(vfs_superblock_t *sb,
					      unsigned long cur)
{
	return sb->ops->next_block(sb, cur);
}

/* 0 when the filesystem cannot map a block directly -- indistinguishable, to
 * the caller, from "there is no such block", which is the safe reading. */
static inline unsigned long vfs_sb_map_block(vfs_superblock_t *sb,
					     unsigned long chain_id,
					     unsigned long block_index)
{
	if (!sb || !sb->ops || !sb->ops->map_block)
		return 0;
	return sb->ops->map_block(sb, chain_id, block_index);
}

static inline unsigned long vfs_sb_block_at(vfs_superblock_t *sb,
					    unsigned long chain_id,
					    unsigned long block_index)
{
	return sb->ops->block_at(sb, chain_id, block_index);
}

static inline int vfs_sb_write_inode(vfs_superblock_t *sb, struct ic_inode *ino)
{
	return sb->ops->write_inode(sb, ino);
}

static inline void vfs_sb_lock_io(vfs_superblock_t *sb)
{
	sb->ops->lock_io(sb);
}

static inline void vfs_sb_unlock_io(vfs_superblock_t *sb)
{
	sb->ops->unlock_io(sb);
}

static inline unsigned long vfs_sb_reserved_meta_block(vfs_superblock_t *sb)
{
	return sb->ops->reserved_meta_block(sb);
}

#endif /* _KERNEL_VFS_SB_H_ */
