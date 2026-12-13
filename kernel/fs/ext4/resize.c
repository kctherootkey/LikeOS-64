// LikeOS - ext4 filesystem driver: online resize -- growing a mounted
// filesystem (EXT4_IOC_RESIZE_FS, EXT4_IOC_GROUP_EXTEND, EXT4_IOC_GROUP_ADD)
//
// What resize2fs asks of a mounted filesystem.  The filesystem only grows:
// first the last group is filled up to its full size (its bitmap gives the
// new blocks free), then whole groups are added behind it in batches -- as
// many as one flex group holds, at most 16384 -- each batch laid out,
// written and committed on its own, so that the filesystem is complete and
// consistent after every batch:
//
//   1. The new groups' blocks, which lie past the end of the filesystem and
//      are read by nothing yet, are written straight to the device: the
//      zeroed inode tables, the bitmaps of the groups that are not left
//      uninitialized, the zeroed reserved descriptor area of a group with a
//      superblock copy.  Their bitmaps and inode tables are placed as mke2fs
//      places them: with flex_bg all of the batch's, one kind after the
//      other, from the first new group on.  Then a device flush.
//   2. Under the metadata lock, the descriptors of the new groups go where
//      the table keeps them: into a descriptor block that has room, into a
//      block taken from the reserved ones (resize_inode: the reserved block
//      leaves the resize inode, its backups become the backups of the new
//      descriptor block), or with meta_bg into the first block of the new
//      group's meta group.  A new group holding a superblock copy has its
//      reserved descriptor blocks listed in the resize inode.  The counts of
//      the superblock grow; the descriptor blocks, the resize inode and the
//      superblock are committed as one journal transaction (the superblock
//      first in it, so that a replay knows the new size before it writes
//      anything past the old end).  Without a journal they are written and
//      flushed, the superblock last.
//   3. The backups: the superblock in every group that holds a copy, the
//      changed descriptor blocks where their copies are, the whole table in
//      the new groups that hold a copy of it.
//
// A filesystem whose descriptor table can grow no further (no reserved
// blocks left, or none to begin with) is turned into a meta_bg filesystem
// first, the way resize2fs converts it.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/ext4/ext4_int.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>

/* The requests: _IOW('f', nr, type). */
#define EXT4_IOC_GROUP_EXTEND 0x40086607ul /* unsigned long (32 bits read)  */
#define EXT4_IOC_GROUP_ADD 0x40286608ul /* struct ext4_new_group_input   */
#define EXT4_IOC_RESIZE_FS 0x40086610ul /* uint64_t: the new block count */

/* EXT4_IOC_GROUP_ADD's argument: one group, laid out by the caller. */
struct ext4_new_group_input {
	uint32_t group; /* the group to add: the next one     */
	uint64_t block_bitmap; /* its block bitmap's block           */
	uint64_t inode_bitmap; /* its inode bitmap's block           */
	uint64_t inode_table; /* the first block of its inode table */
	uint32_t blocks_count; /* its blocks                         */
	uint16_t reserved_blocks; /* (not used)                         */
	uint16_t unused;
};
_Static_assert(sizeof(struct ext4_new_group_input) == 40,
	       "ext4_new_group_input layout");

#define EXT4_RESIZE_INO 7 /* the inode holding the reserved GDT blocks */
#define EXT4_DIND_SLOT 13 /* its double indirect block in i_block[]  */
#define EXT4_BG_INODE_ZEROED 0x0004 /* the inode table is zeroed     */
#define RS_MAX_BG 16384u /* groups added in one batch at most  */

/* What a group of the batch does to the resize inode. */
enum { RS_OP_NONE, RS_OP_BACKUP, RS_OP_NEWGDB };

/* One group being added. */
struct rs_group {
	unsigned long group;
	unsigned long block_bitmap, inode_bitmap, inode_table;
	unsigned long blocks; /* its blocks (fewer for a short last one) */
	unsigned long mdata; /* of them holding metadata               */
	uint32_t bb_csum, ib_csum; /* checksums of its two bitmaps        */
	uint16_t flags; /* bg_flags                               */
	int op; /* RS_OP_*                                 */
};

/* The state before a batch was published, to go back to. */
struct rs_saved {
	ext4_super_block sb;
	unsigned long blocks, inodes, overhead;
	unsigned groups;
	uint32_t compat, incompat;
	ext4_group_desc *gdt;
	unsigned old_cap;
	unsigned cap; /* room in new_arr                     */
	ext4_group_desc *new_arr; /* the new array, if one was made      */
	struct ext4_gdt_old *node; /* to retire the old one with          */
	struct ext4_sysz *sysz; /* the system zone before               */
	unsigned sysz_n;
};

/* One resize request. */
struct rs {
	ext4_fs_t *fs;
	unsigned long per_block; /* descriptors per block              */
	unsigned long apb; /* block numbers per block            */
	unsigned long itb; /* inode table blocks per group       */
	uint8_t *buf; /* one block                          */
	uint8_t *zero; /* zeroes, zero_blocks blocks         */
	unsigned long zero_blocks;
	/* The batch. */
	struct rs_group *g;
	unsigned cap, count;
	unsigned resize_bg; /* groups per batch                   */
	/* The new area a batch may write to directly: [floor, ceil). */
	unsigned long floor, ceil;
	/* The resize inode, when the batch changes it. */
	int rino_used;
	ext4_inode rino;
	unsigned long dind;
	uint8_t *dind_buf;
	unsigned long nb; /* backups listed in its reserved blocks    */
	unsigned new_gdb; /* reserved blocks the batch makes GDT blocks */
	/* The table as rs_plan_rinode found it (rs_apply_rinode runs after
	 * rs_publish has changed both). */
	unsigned long plan_reserved, plan_gdb;
	struct rs_saved saved;
};

/* ---- geometry ------------------------------------------------------------ */

static inline unsigned long rs_desc_blocks(const struct rs *r,
					   unsigned long groups)
{
	return (groups + r->per_block - 1) / r->per_block;
}

/* Is descriptor block `nr' one of the table kept whole behind the
 * superblock (all of them without meta_bg, the first s_first_meta_bg with
 * it)? */
static inline int rs_nometa(const ext4_fs_t *fs, unsigned long nr)
{
	return !(fs->feature_incompat & EXT4_FEATURE_INCOMPAT_META_BG) ||
	       nr < fs->sb_copy.s_first_meta_bg;
}

/* Blocks at the start of group `g' that hold its superblock copy and
 * descriptor blocks (reserved ones included), as the table is now. */
static unsigned long rs_group_overhead(const ext4_fs_t *fs, unsigned long g)
{
	unsigned long n = ext4_bg_num_gdb(fs, (unsigned)g);

	if (ext4_bg_has_super(fs, (unsigned)g))
		n += 1 + fs->sb_copy.s_reserved_gdt_blocks;
	return n;
}

/* The groups with superblock copies after group 0, in increasing order:
 * 1 and the powers of 3, 5 and 7 with sparse_super, else every group.
 * Start with *three = 1, *five = 5, *seven = 7. */
static unsigned long rs_list_backups(const ext4_fs_t *fs, unsigned long *three,
				     unsigned long *five, unsigned long *seven)
{
	unsigned long *min = three, mult = 3, ret;

	if (!(fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER)) {
		ret = *min;
		*min += 1;
		return ret;
	}
	if (*five < *min) {
		min = five;
		mult = 5;
	}
	if (*seven < *min) {
		min = seven;
		mult = 7;
	}
	ret = *min;
	*min *= mult;
	return ret;
}

static unsigned long rs_dev_blocks(const ext4_fs_t *fs)
{
	return ext4_dev_blocks(fs);
}

/* Can block `pbn' of the device be read?  Checked before the filesystem
 * grows to `pbn' + 1 blocks. */
static int rs_dev_readable(struct rs *r, unsigned long pbn)
{
	ext4_fs_t *fs = r->fs;
	unsigned long dev = rs_dev_blocks(fs);

	if (dev && pbn >= dev)
		return 0;
	return ext4_read_sectors(fs->bdev,
				 fs->part_lba_offset +
					 pbn * fs->sectors_per_block,
				 fs->sectors_per_block, r->buf) == ST_OK;
}

static int rs_fls(unsigned long x)
{
	return x ? 64 - __builtin_clzl(x) : 0;
}

/* ---- the new area, written directly ------------------------------------- */

static int rs_raw_write(struct rs *r, unsigned long pbn, unsigned long n,
			const void *buf)
{
	ext4_fs_t *fs = r->fs;

	if (n == 0)
		return 0;
	if (pbn < r->floor || pbn + n < pbn || pbn + n > r->ceil) {
		WARN(1, "ext4: resize write %lu+%lu outside the new "
			     "groups %lu-%lu",
			  pbn, n, r->floor, r->ceil);
		return -EIO;
	}
	if (ext4_write_sectors(fs->bdev,
			       fs->part_lba_offset +
				       pbn * fs->sectors_per_block,
			       n * fs->sectors_per_block, buf) != ST_OK)
		return -EIO;
	for (unsigned long i = 0; i < n; i++)
		ext4_mbc_drop(fs, pbn + i);
	return 0;
}

static int rs_zero(struct rs *r, unsigned long pbn, unsigned long n)
{
	while (n) {
		unsigned long c = n < r->zero_blocks ? n : r->zero_blocks;
		int e = rs_raw_write(r, pbn, c, r->zero);

		if (e)
			return e;
		pbn += c;
		n -= c;
	}
	return 0;
}

/* Runs of blocks to zero, joined while they are contiguous. */
struct rs_zrun {
	unsigned long start, len;
};

static int rs_zrun_flush(struct rs *r, struct rs_zrun *z)
{
	int e = rs_zero(r, z->start, z->len);

	z->len = 0;
	return e;
}

static int rs_zrun_add(struct rs *r, struct rs_zrun *z, unsigned long start,
		       unsigned long len)
{
	if (z->len && z->start + z->len == start) {
		z->len += len;
		return 0;
	}
	int e = rs_zrun_flush(r, z);

	z->start = start;
	z->len = len;
	return e;
}

/* ---- laying out a batch -------------------------------------------------- */

/* Room for whatever else a transaction of the resize holds: the
 * superblock's block, the resize inode's inode-table block, its double
 * indirect block, the bitmaps and descriptor block of the last group. */
#define RS_TXN_SPARE 8

/* The most blocks the journal transaction of a batch of `groups' new
 * groups holds: their descriptor blocks (spanning one more when they start
 * inside one), every reserved descriptor block (each lists the backups),
 * and the spare. */
static unsigned long rs_txn_blocks(const struct rs *r, unsigned long groups)
{
	return (groups + r->per_block - 1) / r->per_block + 1 +
	       r->fs->sb_copy.s_reserved_gdt_blocks + RS_TXN_SPARE;
}

/* Can a batch of `groups' groups be committed as one transaction? */
static int rs_txn_fits(const struct rs *r, unsigned long groups)
{
	ext4_fs_t *fs = r->fs;

	if (!fs->j_enabled || !fs->j_sb_buf)
		return 1;
	return rs_txn_blocks(r, groups) <= ext4_jtxn_max(fs);
}

static int rs_txn_refuse(const struct rs *r)
{
	kprintf("ext4: resize: the journal (%lu blocks per transaction) "
		"cannot hold the %lu blocks of adding one group; resize "
		"aborted\n",
		ext4_jtxn_max(r->fs), rs_txn_blocks(r, 1));
	return -EINVAL;
}

/* How many groups go into one batch: a flex group (at most RS_MAX_BG), and
 * no more than are needed between groups `o_group' and `n_group'.  Each
 * batch must fit in one journal transaction; -EINVAL if not even one group
 * does (the change would not be atomic). */
static int rs_batch_size(struct rs *r, unsigned long o_group,
			 unsigned long n_group)
{
	ext4_fs_t *fs = r->fs;
	unsigned long flex = ext4_flex_size(fs);
	unsigned long rbg = flex > RS_MAX_BG ? RS_MAX_BG : flex;
	unsigned long last = o_group | (rbg - 1);

	if (n_group <= last)
		rbg = 1ul << rs_fls(n_group - o_group);
	else if (n_group - last < rbg) {
		int a = rs_fls(last - o_group), b = rs_fls(n_group - last);

		rbg = 1ul << (a > b ? a : b);
	}
	while (rbg > 1 && !rs_txn_fits(r, rbg))
		rbg >>= 1;
	if (!rs_txn_fits(r, rbg))
		return rs_txn_refuse(r);
	r->resize_bg = (unsigned)rbg;
	return 0;
}

/* The groups of the next batch, toward `n' blocks; their sizes and flags.
 * Returns how many (0: the filesystem has `n' blocks). */
static unsigned rs_setup_next(struct rs *r, unsigned long n)
{
	ext4_fs_t *fs = r->fs;
	unsigned long o = fs->blocks_count;
	unsigned long bpg = fs->blocks_per_group;

	if (o >= n)
		return 0;
	if ((o - fs->first_data_block) % bpg) {
		WARN(1, "ext4: resize: last group not full");
		return 0;
	}
	unsigned long group = (o - fs->first_data_block) / bpg;
	unsigned long n_group = (n - 1 - fs->first_data_block) / bpg;
	unsigned long last = (n - 1 - fs->first_data_block) % bpg;
	unsigned long last_group = group | (r->resize_bg - 1);

	if (last_group > n_group)
		last_group = n_group;
	r->count = (unsigned)(last_group - group + 1);
	for (unsigned i = 0; i < r->count; i++) {
		struct rs_group *x = &r->g[i];

		mm_memset(x, 0, sizeof(*x));
		x->group = group + i;
		x->blocks = bpg;
		x->mdata = rs_group_overhead(fs, group + i);
		/* The inode tables are zeroed before the groups are added. */
		x->flags = EXT4_BG_INODE_ZEROED;
		if (fs->has_gd_csum)
			x->flags |= EXT4_BG_BLOCK_UNINIT | EXT4_BG_INODE_UNINIT;
	}
	/* The last group of the filesystem gets a block bitmap of its own,
	 * and may be short. */
	if (last_group == n_group && fs->has_gd_csum)
		r->g[r->count - 1].flags &= (uint16_t)~EXT4_BG_BLOCK_UNINIT;
	if (last_group == n_group && last != bpg - 1)
		r->g[r->count - 1].blocks = last + 1;
	return r->count;
}

/* Place the batch's bitmaps and inode tables: from the first group on, past
 * its superblock and descriptor copies, through the groups that follow it
 * without such copies -- all block bitmaps, then all inode bitmaps, then
 * all inode tables -- and on in the next group with copies when a run is
 * full.  A group receiving metadata of others is not left BLOCK_UNINIT
 * (flex_bg).  -ENOSPC when the batch has no room for its tables. */
static int rs_alloc_tables(struct rs *r, unsigned long flexbg_size)
{
	ext4_fs_t *fs = r->fs;
	struct rs_group *gd = r->g;
	unsigned long first = gd[0].group, lastg = first + r->count - 1;
	unsigned long src = first;
	unsigned long bb = 0, ib = 0, it = 0;
	uint16_t keep = flexbg_size > 1 ? (uint16_t)~EXT4_BG_BLOCK_UNINIT :
					  (uint16_t)0xFFFF;

	for (;;) {
		if (src > lastg)
			return -ENOSPC;
		unsigned long start = ext4_group_first_block(fs, (unsigned)src);
		unsigned long end = start + gd[src - first].blocks;

		start += rs_group_overhead(fs, src);
		/* the groups without copies that follow make one run */
		for (src++; src <= lastg; src++) {
			if (rs_group_overhead(fs, src) != 0)
				break;
			end += gd[src - first].blocks;
		}
		for (; bb < r->count; bb++) {
			if (start >= end)
				goto next;
			gd[bb].block_bitmap = start++;
			unsigned long k = (start - 1 - fs->first_data_block) /
						  fs->blocks_per_group -
					  first;
			gd[k].mdata++;
			gd[k].flags &= keep;
		}
		for (; ib < r->count; ib++) {
			if (start >= end)
				goto next;
			gd[ib].inode_bitmap = start++;
			unsigned long k = (start - 1 - fs->first_data_block) /
						  fs->blocks_per_group -
					  first;
			gd[k].mdata++;
			gd[k].flags &= keep;
		}
		for (; it < r->count; it++) {
			unsigned long itb = r->itb;

			if (start + itb > end)
				goto next;
			gd[it].inode_table = start;
			unsigned long k = (start - fs->first_data_block) /
						  fs->blocks_per_group -
					  first;
			unsigned long next_start = ext4_group_first_block(
				fs, (unsigned)(first + k + 1));

			if (start + itb > next_start) {
				unsigned long over = start + itb - next_start;

				gd[k + 1].flags &= keep;
				gd[k + 1].mdata += over;
				itb -= over;
			}
			gd[k].mdata += itb;
			gd[k].flags &= keep;
			start += r->itb;
		}
		return 0;
next:;
	}
}

/* The block bitmap of batch group `i': its superblock and descriptor
 * copies, the bitmaps and inode tables of the batch that lie in it, the
 * bits past its end. */
static void rs_block_bitmap(struct rs *r, unsigned i, uint8_t *bm)
{
	ext4_fs_t *fs = r->fs;
	struct rs_group *x = &r->g[i];
	unsigned long start = ext4_group_first_block(fs, (unsigned)x->group);
	unsigned long end = start + x->blocks;
	unsigned long ov = rs_group_overhead(fs, x->group);

	mm_memset(bm, 0, fs->block_size);
	for (unsigned long b = 0; b < ov && b < x->blocks; b++)
		ext4_bm_set(bm, b);
	if (x->mdata > ov) {
		for (unsigned j = 0; j < r->count; j++) {
			const struct rs_group *y = &r->g[j];
			unsigned long runs[3][2] = {
				{ y->block_bitmap, 1 },
				{ y->inode_bitmap, 1 },
				{ y->inode_table, r->itb },
			};

			for (int k = 0; k < 3; k++) {
				unsigned long s = runs[k][0];
				unsigned long e = s + runs[k][1];

				if (e <= start || s >= end)
					continue;
				if (s < start)
					s = start;
				if (e > end)
					e = end;
				for (unsigned long b = s; b < e; b++)
					ext4_bm_set(bm, b - start);
			}
		}
	}
	ext4_mark_bitmap_end((unsigned)x->blocks, fs->block_size * 8, bm);
}

/* Write what the new groups need before anything refers to them (step 1). */
static int rs_setup_blocks(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	unsigned long reserved = fs->sb_copy.s_reserved_gdt_blocks;
	struct rs_zrun z = { 0, 0 };
	int e = 0;

	for (unsigned i = 0; i < r->count && !e; i++) {
		struct rs_group *x = &r->g[i];
		unsigned long start =
			ext4_group_first_block(fs, (unsigned)x->group);

		/* The reserved descriptor blocks behind a new copy of the
		 * table: zeroed (the resize inode lists them below). */
		if (reserved && ext4_bg_has_super(fs, (unsigned)x->group) &&
		    rs_nometa(fs, x->group / r->per_block))
			e = rs_zrun_add(r, &z,
					start + 1 +
						ext4_bg_num_gdb(
							fs, (unsigned)x->group),
					reserved);
		if (!e)
			e = rs_zrun_add(r, &z, x->inode_table, r->itb);
	}
	if (!e)
		e = rs_zrun_flush(r, &z);
	for (unsigned i = 0; i < r->count && !e; i++) {
		struct rs_group *x = &r->g[i];

		rs_block_bitmap(r, i, r->buf);
		x->bb_csum = ext4_crc32c(fs->csum_seed, r->buf,
					 fs->blocks_per_group / 8);
		if (!(x->flags & EXT4_BG_BLOCK_UNINIT))
			e = rs_raw_write(r, x->block_bitmap, 1, r->buf);
		if (e)
			break;
		mm_memset(r->buf, 0, fs->block_size);
		ext4_mark_bitmap_end(fs->inodes_per_group, fs->block_size * 8,
				     r->buf);
		x->ib_csum = ext4_crc32c(fs->csum_seed, r->buf,
					 (fs->inodes_per_group + 7) / 8);
		if (!(x->flags & EXT4_BG_INODE_UNINIT))
			e = rs_raw_write(r, x->inode_bitmap, 1, r->buf);
	}
	return e;
}

/* ---- the journal ----------------------------------------------------------- */

static inline int rs_journaled(const ext4_fs_t *fs)
{
	return fs->j_enabled && fs->j_sb_buf;
}

/* With the metadata lock held: commit what earlier operations left in the
 * batch, so that the resize's transaction holds the resize alone, and mark
 * the journal as needing recovery now -- with the superblock as it still
 * is -- instead of from the commit, which would store the new size before
 * the blocks describing it. */
/* Then, before anything changes: room in the running transaction and in
 * the batch for the `txn' blocks the change commits (capturing and merging
 * them allocates nothing), and the superblock as it is kept for every
 * store in place until that commit (ext4_sb_hold). */
static int rs_quiesce(ext4_fs_t *fs, unsigned long txn)
{
	if (fs->read_only || ext4_journal_aborted(fs))
		return -EROFS;
	ext4_flush_meta(fs);
	if (rs_journaled(fs)) {
		ext4_txn_flush(fs);
		ext4_journal_flush(fs);
		ext4_txn_begin(fs);
		if (ext4_journal_aborted(fs))
			return -EIO;
		if (fs->st->ckpt.n)
			return fs->st->j_nomem ? -ENOMEM : -EIO;
		if (ext4_ckpt_reserve(fs, txn) != ST_OK ||
		    ext4_txn_reserve(fs, txn) != ST_OK)
			return -ENOMEM;
		if (!(fs->sb_copy.s_feature_incompat &
		      EXT4_FEATURE_INCOMPAT_RECOVER)) {
			fs->sb_copy.s_feature_incompat |=
				EXT4_FEATURE_INCOMPAT_RECOVER;
			fs->feature_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER;
			if (ext4_write_super(fs) != ST_OK)
				return -EIO;
			if (ext4_dev_sync(fs, "resize-recover") != ST_OK)
				return -EIO;
		}
	}
	/* From here on until rs_window_end the change is under way. */
	if (ext4_sb_hold(fs) != ST_OK)
		return -ENOMEM;
	fs->st->rs_window = 1;
	return 0;
}

/* The end of a change, its metadata lock still held: what could not be
 * stored on its own during it may be again, and a superblock whose
 * geometry is the kept one again (a change that failed before it changed
 * anything, or was undone) is stored as it is. */
static void rs_window_end(ext4_fs_t *fs)
{
	fs->st->rs_window = 0;
	ext4_sb_hold_settle(fs);
}

/* Commit the resize's changes with the superblock (step 2's end). */
static int rs_commit(ext4_fs_t *fs)
{
	if (rs_journaled(fs)) {
		/* rs_quiesce left the batch empty, so the batch is this
		 * transaction alone.  The superblock is marked to join it
		 * before the transaction is merged: a merge that fills the
		 * batch commits it right there, and that commit must carry
		 * the superblock too. */
		if ((fs->st->txn.active && fs->st->txn.n) || fs->st->ckpt.n) {
			fs->st->sb_journal = 1;
			ext4_txn_flush(fs);
			if (fs->st->ckpt.n)
				ext4_journal_flush(fs);
			ext4_txn_begin(fs);
			if (ext4_journal_aborted(fs))
				return -EIO;
			/* Not committed: the batch stays for the next
			 * flush, which commits it with the superblock. */
			if (fs->st->ckpt.n || fs->st->sb_journal)
				return fs->st->j_nomem ? -ENOMEM : -EIO;
			return 0;
		}
		ext4_txn_flush(fs);
		ext4_txn_begin(fs);
		if (ext4_journal_aborted(fs) || fs->read_only)
			return -EIO;
		/* A change of the superblock alone (a meta_bg conversion
		 * without a resize inode) is one sector: written as it is. */
		ext4_sb_hold_release(fs);
		if (ext4_write_super(fs) != ST_OK ||
		    ext4_dev_sync(fs, "resize-super") != ST_OK)
			return -EIO;
		return 0;
	}
	/* Without a journal the new descriptors and the resize inode were
	 * written in place already (ext4_flush_meta); the superblock comes
	 * last, after a flush.  A failed flush leaves nothing to hold the
	 * superblock back for: the new groups are in use from now on, so the
	 * superblock that describes them is stored all the same.  Not so
	 * after an error made the filesystem read-only: the writes in place
	 * were refused from then on, nothing can use the new groups, and the
	 * superblock keeps describing the old size. */
	if (fs->read_only)
		return -EROFS;
	int e = ext4_dev_sync(fs, "resize") == ST_OK ? 0 : -EIO;

	ext4_sb_hold_release(fs);
	if (ext4_write_super(fs) != ST_OK ||
	    ext4_dev_sync(fs, "resize-super") != ST_OK)
		e = -EIO;
	return e;
}

/* Commit everything and leave the journal empty (the end of each request:
 * the grown filesystem is on disk when the request returns), and give back
 * the room rs_quiesce reserved beyond what ordinary operations keep. */
static int rs_journal_settle(ext4_fs_t *fs)
{
	int rc;

	ext4_io_lock(fs);
	ext4_flush_meta(fs);
	ext4_txn_flush(fs);
	rc = ext4_journal_clean(fs);
	ext4_journal_trim(fs);
	ext4_io_unlock(fs);
	return rc == ST_OK ? 0 : -EIO;
}

/* ---- backups --------------------------------------------------------------- */

/* The superblock in every group with a copy of it. */
static void rs_sb_backups(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	unsigned long three = 1, five = 5, seven = 7, g;
	unsigned failed = 0;

	while ((g = rs_list_backups(fs, &three, &five, &seven)) <
	       fs->groups_count) {
		ext4_super_block *sb = (ext4_super_block *)r->buf;

		mm_memset(r->buf, 0, fs->block_size);
		mm_memcpy(sb, &fs->sb_copy, sizeof(*sb));
		sb->s_block_group_nr = (uint16_t)g;
		if (fs->has_metadata_csum)
			sb->s_checksum = ext4_sb_csum(sb);
		if (ext4_write_block_direct(fs,
					    ext4_group_first_block(fs,
								   (unsigned)g),
					    r->buf) != ST_OK)
			failed++;
	}
	if (failed)
		kprintf("ext4: resize: %u superblock backup(s) not written\n",
			failed);
}

static int rs_write_gdt_copy(struct rs *r, unsigned long pbn)
{
	return ext4_write_block_direct(r->fs, pbn, r->buf) == ST_OK ? 0 : 1;
}

/* Step 3 after a batch: the superblock backups, descriptor blocks
 * [nr_lo, nr_hi] where their copies are, and the whole table kept behind
 * the superblock in each new group with a copy of it. */
static void rs_backups(struct rs *r, unsigned long nr_lo, unsigned long nr_hi)
{
	ext4_fs_t *fs = r->fs;
	unsigned long gfirst = r->g[0].group, gend = gfirst + r->count;
	unsigned failed = 0;

	rs_sb_backups(r);
	for (unsigned long nr = nr_lo; nr <= nr_hi; nr++) {
		ext4_gd_block_build(fs, nr, r->buf);
		if (rs_nometa(fs, nr)) {
			unsigned long three = 1, five = 5, seven = 7, g;

			while ((g = rs_list_backups(fs, &three, &five,
						    &seven)) < fs->groups_count) {
				if (g >= gfirst && g < gend)
					continue; /* whole table below */
				failed += rs_write_gdt_copy(
					r, ext4_group_first_block(
						   fs, (unsigned)g) +
						   1 + nr);
			}
			continue;
		}
		/* meta_bg: in the second and the last group of the meta
		 * group, once they exist */
		unsigned long first = nr * r->per_block;
		unsigned long t1 = first + 1, t2 = first + r->per_block - 1;

		if (t1 < fs->groups_count)
			failed += rs_write_gdt_copy(
				r, ext4_group_first_block(fs, (unsigned)t1) +
					   (unsigned long)ext4_bg_has_super(
						   fs, (unsigned)t1));
		if (t2 != t1 && t2 < fs->groups_count)
			failed += rs_write_gdt_copy(
				r, ext4_group_first_block(fs, (unsigned)t2) +
					   (unsigned long)ext4_bg_has_super(
						   fs, (unsigned)t2));
	}
	for (unsigned i = 0; i < r->count; i++) {
		unsigned long g = r->g[i].group;
		unsigned long n;

		if (!ext4_bg_has_super(fs, (unsigned)g) ||
		    !rs_nometa(fs, g / r->per_block))
			continue;
		n = ext4_bg_num_gdb(fs, (unsigned)g);
		for (unsigned long nr = 0; nr < n; nr++) {
			ext4_gd_block_build(fs, nr, r->buf);
			failed += rs_write_gdt_copy(
				r, ext4_group_first_block(fs, (unsigned)g) + 1 +
					   nr);
		}
	}
	if (failed)
		kprintf("ext4: resize: %u descriptor block backup(s) not "
			"written\n",
			failed);
	ext4_dev_sync(fs, "resize-backups");
}

/* ---- the resize inode ------------------------------------------------------ */

static inline uint32_t rs_le32(const uint8_t *p)
{
	uint32_t v;

	mm_memcpy(&v, p, 4);
	return v;
}

static inline void rs_set_le32(uint8_t *p, uint32_t v)
{
	mm_memcpy(p, &v, 4);
}

static uint64_t rs_iblocks(const ext4_fs_t *fs, const ext4_inode *in)
{
	uint64_t v = in->i_blocks_lo;

	if (fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) {
		uint16_t hi;

		mm_memcpy(&hi, in->i_osd2, 2);
		v |= (uint64_t)hi << 32;
	}
	return v;
}

static void rs_set_iblocks(const ext4_fs_t *fs, ext4_inode *in, uint64_t v)
{
	in->i_blocks_lo = (uint32_t)v;
	if (fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) {
		uint16_t hi = (uint16_t)(v >> 32);

		mm_memcpy(in->i_osd2, &hi, 2);
	}
}

/* Does reserved descriptor block `blk' list the backups of the groups
 * below `end' (each one blk's copy in that group), in order?  The number
 * listed, or a negative errno. */
static long rs_verify_reserved(struct rs *r, unsigned long blk,
			       unsigned long end, const uint8_t *data)
{
	ext4_fs_t *fs = r->fs;
	unsigned long three = 1, five = 5, seven = 7, g, n = 0;

	while ((g = rs_list_backups(fs, &three, &five, &seven)) < end) {
		unsigned long want = g * fs->blocks_per_group + blk;

		if (n >= r->apb)
			return -EFBIG;
		if (rs_le32(data + n * 4) != (uint32_t)want) {
			kprintf("ext4: resize: reserved GDT %lu missing grp %lu "
				"(%lu)\n",
				blk, g, want);
			return -EINVAL;
		}
		n++;
	}
	return (long)n;
}

/* Decide what each group of the batch does to the resize inode and check
 * that the resize inode is as the filesystem's tools leave it -- before
 * anything is changed.  Called with the metadata lock held. */
static int rs_plan_rinode(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	int meta = (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_META_BG) != 0;
	int rinode =
		(fs->feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE) != 0;
	unsigned long reserved = fs->sb_copy.s_reserved_gdt_blocks;
	unsigned long gdb = ext4_gdt_blocks(fs);
	unsigned long res_cur = reserved, nbk = 0;

	r->rino_used = 0;
	r->new_gdb = 0;
	r->plan_reserved = reserved;
	r->plan_gdb = gdb;
	for (unsigned i = 0; i < r->count; i++) {
		struct rs_group *x = &r->g[i];
		unsigned long off = x->group % r->per_block;

		x->op = RS_OP_NONE;
		if (off) {
			if (res_cur && ext4_bg_has_super(fs, (unsigned)x->group) &&
			    rs_nometa(fs, x->group / r->per_block)) {
				x->op = RS_OP_BACKUP;
				nbk++;
			}
		} else if (!meta) {
			if (!rinode || res_cur == 0) {
				kprintf("ext4: resize: new group %lu needs a "
					"descriptor block and none is reserved\n",
					x->group);
				return -EINVAL;
			}
			x->op = RS_OP_NEWGDB;
			res_cur--;
			r->new_gdb++;
		}
		if (x->op != RS_OP_NONE)
			r->rino_used = 1;
	}
	if (!r->rino_used)
		return 0;
	if (!rinode)
		return -EINVAL;

	if (ext4_read_inode_loc(fs, EXT4_RESIZE_INO, &r->rino, NULL, NULL) !=
	    ST_OK) {
		kprintf("ext4: resize: error opening the resize inode\n");
		return -EIO;
	}
	r->dind = rs_le32(r->rino.i_block + EXT4_DIND_SLOT * 4);
	if (!r->dind || !ext4_blk_valid(fs, EXT4_RESIZE_INO, r->dind, 1)) {
		kprintf("ext4: resize: the resize inode has no valid double "
			"indirect block\n");
		return -EINVAL;
	}
	if (!r->dind_buf) {
		r->dind_buf = (uint8_t *)kalloc(fs->block_size);
		if (!r->dind_buf)
			return -ENOMEM;
	}
	if (ext4_read_block(fs, r->dind, r->dind_buf) != ST_OK)
		return -EIO;

	/* Each reserved block: in its slot of the double indirect block,
	 * listing the backups of the groups below the batch. */
	long nb = -1;
	for (unsigned long k = 0; k < reserved; k++) {
		unsigned long blk = fs->first_data_block + 1 + gdb + k;
		unsigned long slot = (gdb + k) % r->apb;

		if (rs_le32(r->dind_buf + slot * 4) != (uint32_t)blk) {
			kprintf("ext4: resize: reserved block %lu not at "
				"offset %lu\n",
				blk, slot);
			return -EINVAL;
		}
		if (ext4_read_block(fs, blk, r->buf) != ST_OK)
			return -EIO;
		long n = rs_verify_reserved(r, blk, r->g[0].group, r->buf);

		if (n < 0)
			return (int)n;
		nb = n;
	}
	if (nb < 0)
		nb = 0;
	/* The lists grow by one entry for each new group with a copy. */
	if ((unsigned long)nb + nbk > r->apb)
		return -EFBIG;
	r->nb = (unsigned long)nb;
	r->plan_reserved = reserved;
	r->plan_gdb = gdb;
	return 0;
}


/* Apply what rs_plan_rinode decided, in the order of the groups: the new
 * groups' reserved descriptor blocks appended to the lists in the reserved
 * blocks, a reserved block that becomes a descriptor block taken out of the
 * resize inode and cleared (the descriptors are filled in afterwards).
 * Writes through the journal; called with the metadata lock held, after
 * the new groups are published in memory (an error then takes them back:
 * nothing is written before the publish can no longer fail), with the
 * table as rs_plan_rinode found it.  Every block written lies in the old
 * area. */
static int rs_apply_rinode(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	unsigned long reserved = r->plan_reserved;
	unsigned long gdb = r->plan_gdb;
	unsigned long per = fs->block_size / 512;
	uint64_t iblocks;
	int dind_dirty = 0;

	if (!r->rino_used)
		return 0;
	iblocks = rs_iblocks(fs, &r->rino);
	for (unsigned i = 0; i < r->count; i++) {
		struct rs_group *x = &r->g[i];

		if (x->op == RS_OP_BACKUP) {
			for (unsigned long k = 0; k < reserved; k++) {
				unsigned long blk =
					fs->first_data_block + 1 + gdb + k;

				if (ext4_read_block(fs, blk, r->buf) != ST_OK)
					return -EIO;
				rs_set_le32(r->buf + r->nb * 4,
					    (uint32_t)(x->group *
							       fs->blocks_per_group +
						       blk));
				if (ext4_write_block(fs, blk, r->buf) != ST_OK)
					return -EIO;
			}
			r->nb++;
			iblocks += (uint64_t)reserved * per;
		} else if (x->op == RS_OP_NEWGDB) {
			unsigned long blk = fs->first_data_block + 1 + gdb;

			rs_set_le32(r->dind_buf + (gdb % r->apb) * 4, 0);
			dind_dirty = 1;
			iblocks -= (uint64_t)(r->nb + 1) * per;
			mm_memset(r->buf, 0, fs->block_size);
			if (ext4_write_block(fs, blk, r->buf) != ST_OK)
				return -EIO;
			gdb++;
			reserved--;
		}
	}
	if (dind_dirty && ext4_write_block(fs, r->dind, r->dind_buf) != ST_OK)
		return -EIO;
	rs_set_iblocks(fs, &r->rino, iblocks);
	if (ext4_write_inode_struct(fs, EXT4_RESIZE_INO, &r->rino) != ST_OK)
		return -EIO;
	return 0;
}

/* ---- publishing the batch --------------------------------------------------- */

/* Make room for the batch's descriptors before anything changes. */
static int rs_prepare(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	struct rs_saved *sv = &r->saved;
	unsigned long need = (unsigned long)fs->groups_count + r->count;

	sv->new_arr = 0;
	sv->node = 0;
	/* Marking the new groups dirty must not fail either. */
	if (ext4_gd_dirty_reserve(fs, need) != ST_OK)
		return -ENOMEM;
	if (need <= fs->st->gdt_cap)
		return 0;
	unsigned long cap = (unsigned long)fs->st->gdt_cap * 2;

	if (cap < need)
		cap = need;
	if (cap > 0xFFFFFFFFul)
		cap = need;
	sv->new_arr = (ext4_group_desc *)kalloc(cap * sizeof(ext4_group_desc));
	sv->node = (struct ext4_gdt_old *)kalloc(sizeof(*sv->node));
	if (!sv->new_arr || !sv->node) {
		if (sv->new_arr)
			kfree(sv->new_arr);
		if (sv->node)
			kfree(sv->node);
		sv->new_arr = 0;
		sv->node = 0;
		return -ENOMEM;
	}
	mm_memset(sv->new_arr, 0, cap * sizeof(ext4_group_desc));
	sv->cap = (unsigned)cap;
	return 0;
}

static void rs_fill_desc(const struct rs *r, const struct rs_group *x,
			 ext4_group_desc *d)
{
	const ext4_fs_t *fs = r->fs;
	int wide = fs->desc_size >= 64;
	unsigned long free = x->blocks - x->mdata;
	unsigned long ipg = fs->inodes_per_group;

	mm_memset(d, 0, sizeof(*d));
	d->bg_block_bitmap_lo = (uint32_t)x->block_bitmap;
	d->bg_inode_bitmap_lo = (uint32_t)x->inode_bitmap;
	d->bg_inode_table_lo = (uint32_t)x->inode_table;
	d->bg_free_blocks_count_lo = (uint16_t)free;
	d->bg_free_inodes_count_lo = (uint16_t)ipg;
	d->bg_flags = x->flags;
	if (fs->has_gd_csum)
		d->bg_itable_unused_lo = (uint16_t)ipg;
	if (fs->has_metadata_csum) {
		d->bg_block_bitmap_csum_lo = (uint16_t)x->bb_csum;
		d->bg_inode_bitmap_csum_lo = (uint16_t)x->ib_csum;
	}
	if (wide) {
		d->bg_block_bitmap_hi = (uint32_t)(x->block_bitmap >> 32);
		d->bg_inode_bitmap_hi = (uint32_t)(x->inode_bitmap >> 32);
		d->bg_inode_table_hi = (uint32_t)(x->inode_table >> 32);
		d->bg_free_blocks_count_hi = (uint16_t)(free >> 16);
		d->bg_free_inodes_count_hi = (uint16_t)(ipg >> 16);
		if (fs->has_gd_csum)
			d->bg_itable_unused_hi = (uint16_t)(ipg >> 16);
		if (fs->has_metadata_csum) {
			d->bg_block_bitmap_csum_hi =
				(uint16_t)(x->bb_csum >> 16);
			d->bg_inode_bitmap_csum_hi =
				(uint16_t)(x->ib_csum >> 16);
		}
	}
}

static void rs_sb_set_blocks(ext4_fs_t *fs, unsigned long n)
{
	fs->sb_copy.s_blocks_count_lo = (uint32_t)n;
	if (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
		fs->sb_copy.s_blocks_count_hi = (uint32_t)(n >> 32);
}

static uint64_t rs_sb_free(const ext4_fs_t *fs)
{
	uint64_t v = fs->sb_copy.s_free_blocks_count_lo;

	if (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
		v |= (uint64_t)fs->sb_copy.s_free_blocks_count_hi << 32;
	return v;
}

static void rs_sb_set_free(ext4_fs_t *fs, uint64_t v)
{
	fs->sb_copy.s_free_blocks_count_lo = (uint32_t)v;
	if (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
		fs->sb_copy.s_free_blocks_count_hi = (uint32_t)(v >> 32);
}

/* The system zone again, from the descriptors as they are now: on success
 * the one it replaces is kept in the saved state (freed by rs_finish). */
static int rs_rebuild_sysz(ext4_fs_t *fs, struct rs_saved *sv)
{
	int rc;

	sv->sysz = fs->st->sysz;
	sv->sysz_n = fs->st->sysz_n;
	fs->st->sysz = 0;
	fs->st->sysz_n = 0;
	if (fs->journal_inum)
		rc = ext4_journal_check(fs);
	else
		rc = ext4_setup_system_zone(fs, 0, 0);
	if (rc != ST_OK) {
		if (fs->st->sysz)
			kfree(fs->st->sysz);
		fs->st->sysz = sv->sysz;
		fs->st->sysz_n = sv->sysz_n;
		sv->sysz = 0;
		return rc == ST_NOMEM ? -ENOMEM : -EUCLEAN;
	}
	return 0;
}

/* The batch becomes part of the filesystem in memory: its descriptors, the
 * counts of the superblock, the system zone.  Called with the metadata
 * lock held; readers of the descriptor table hold it shared, so none of
 * them sees a half-made table.  Undone by rs_rollback until rs_finish. */
static int rs_publish(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	struct rs_saved *sv = &r->saved;
	unsigned long first = fs->groups_count;
	unsigned long added = 0, added_free = 0;
	unsigned long ipg = fs->inodes_per_group;
	ext4_group_desc *arr;

	mm_memcpy(&sv->sb, &fs->sb_copy, sizeof(sv->sb));
	sv->blocks = fs->blocks_count;
	sv->inodes = fs->inodes_count;
	sv->overhead = fs->overhead_blocks;
	sv->groups = fs->groups_count;
	sv->compat = fs->feature_compat;
	sv->incompat = fs->feature_incompat;
	sv->gdt = fs->gdt;
	sv->old_cap = fs->st->gdt_cap;
	sv->sysz = 0;

	for (unsigned i = 0; i < r->count; i++) {
		added += r->g[i].blocks;
		added_free += r->g[i].blocks - r->g[i].mdata;
	}
	arr = fs->gdt;
	if (sv->new_arr) {
		arr = sv->new_arr;
		mm_memcpy(arr, fs->gdt, first * sizeof(ext4_group_desc));
	}
	for (unsigned i = 0; i < r->count; i++)
		rs_fill_desc(r, &r->g[i], &arr[first + i]);

	/* The reserved blocks keep the share of the filesystem they had. */
	{
		uint64_t rb = fs->sb_copy.s_r_blocks_count_lo;

		if (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
			rb |= (uint64_t)fs->sb_copy.s_r_blocks_count_hi << 32;
		uint64_t add = rb * 100 / fs->blocks_count;

		add = add * added / 100;
		rb += add;
		fs->sb_copy.s_r_blocks_count_lo = (uint32_t)rb;
		if (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
			fs->sb_copy.s_r_blocks_count_hi = (uint32_t)(rb >> 32);
	}
	rs_sb_set_blocks(fs, fs->blocks_count + added);
	rs_sb_set_free(fs, rs_sb_free(fs) + added_free);
	fs->sb_copy.s_inodes_count += (uint32_t)(ipg * r->count);
	fs->sb_copy.s_free_inodes_count += (uint32_t)(ipg * r->count);
	fs->sb_copy.s_reserved_gdt_blocks =
		(uint16_t)(fs->sb_copy.s_reserved_gdt_blocks - r->new_gdb);

	/* The array before the count that makes its new entries visible. */
	if (sv->new_arr) {
		__atomic_store_n(&fs->gdt, arr, __ATOMIC_RELEASE);
		fs->st->gdt_cap = sv->cap;
	}
	fs->blocks_count += added;
	fs->inodes_count += ipg * r->count;
	__atomic_store_n(&fs->groups_count, (unsigned)(first + r->count),
			 __ATOMIC_RELEASE);
	fs->overhead_blocks = ext4_calc_overhead(fs);
	if (!(fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_BIGALLOC))
		fs->sb_copy.s_overhead_clusters = (uint32_t)fs->overhead_blocks;

	int e = rs_rebuild_sysz(fs, sv);

	if (e) {
		kprintf("ext4: resize: the metadata of the new groups does not "
			"fit the filesystem's (%d)\n",
			e);
		return e;
	}
	for (unsigned i = 0; i < r->count; i++)
		ext4_gd_dirty(fs, (unsigned)(first + i));
	return 0;
}

/* Back to the state before rs_publish (an error before the commit), with
 * the transaction's changes dropped. */
static void rs_rollback(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	struct rs_saved *sv = &r->saved;

	if (fs->st->txn.active)
		fs->st->txn.n = 0;
	ext4_inode_cache_drop(fs, EXT4_RESIZE_INO);
	if (!sv->gdt)
		return; /* never published */
	__atomic_store_n(&fs->groups_count, sv->groups, __ATOMIC_RELEASE);
	fs->blocks_count = sv->blocks;
	fs->inodes_count = sv->inodes;
	fs->overhead_blocks = sv->overhead;
	fs->feature_compat = sv->compat;
	fs->feature_incompat = sv->incompat;
	/* The fields the change set; what was stored meanwhile (an error
	 * record) stays. */
	ext4_sb_geometry_copy(&fs->sb_copy, &sv->sb);
	if (sv->new_arr) {
		__atomic_store_n(&fs->gdt, sv->gdt, __ATOMIC_RELEASE);
		fs->st->gdt_cap = sv->old_cap;
	}
	if (sv->sysz) {
		if (fs->st->sysz)
			kfree(fs->st->sysz);
		fs->st->sysz = sv->sysz;
		fs->st->sysz_n = sv->sysz_n;
		sv->sysz = 0;
	}
	sv->gdt = 0;
}

/* The batch stays: retire what it replaced. */
static void rs_finish(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	struct rs_saved *sv = &r->saved;

	if (sv->new_arr) {
		/* Kept until the unmount: nothing reads the table without
		 * the metadata lock, but a stale pointer must never point
		 * at freed memory. */
		sv->node->arr = sv->gdt;
		sv->node->next = fs->st->gdt_old;
		fs->st->gdt_old = sv->node;
		sv->new_arr = 0;
		sv->node = 0;
	}
	if (sv->sysz)
		kfree(sv->sysz);
	sv->sysz = 0;
	sv->gdt = 0;
}

/* Free what rs_prepare allocated for a batch that did not happen. */
static void rs_unprepare(struct rs *r)
{
	struct rs_saved *sv = &r->saved;

	if (sv->new_arr)
		kfree(sv->new_arr);
	if (sv->node)
		kfree(sv->node);
	sv->new_arr = 0;
	sv->node = 0;
}

/* Add the groups of the batch r->g[0 .. r->count) behind the last group. */
static int rs_flex_add(struct rs *r)
{
	ext4_fs_t *fs = r->fs;
	unsigned long first = r->g[0].group;
	unsigned long nr_lo, nr_hi;
	int e;

	if (first != fs->groups_count)
		return -EINVAL;
	r->floor = fs->blocks_count;
	r->ceil = r->floor;
	for (unsigned i = 0; i < r->count; i++)
		r->ceil += r->g[i].blocks;

	/* 1. the new area */
	e = rs_setup_blocks(r);
	if (e)
		return e;
	if (ext4_dev_sync(fs, "resize-new-groups") != ST_OK)
		return -EIO;

	/* 2. the descriptors, the resize inode, the superblock */
	ext4_io_lock(fs);
	r->saved.gdt = 0;
	e = rs_quiesce(fs, rs_txn_blocks(r, r->count));
	if (!e)
		e = rs_prepare(r);
	if (!e) {
		e = rs_plan_rinode(r);
		if (!e)
			e = rs_publish(r);
		if (!e)
			e = rs_apply_rinode(r);
		if (e) {
			rs_rollback(r);
			rs_unprepare(r);
		}
	}
	if (!e) {
		ext4_flush_meta(fs);
		rs_finish(r);
		e = rs_commit(fs);
	}
	/* 3. the backups */
	if (!e) {
		nr_lo = first / r->per_block;
		nr_hi = (first + r->count - 1) / r->per_block;
		rs_backups(r, nr_lo, nr_hi);
	}
	rs_window_end(fs);
	ext4_io_unlock(fs);
	return e;
}

/* ---- filling up the last group ---------------------------------------------- */

/* The last group grows by `add' blocks to `o' + `add' (it ends at `o'). */
static int rs_extend_last(struct rs *r, unsigned long o, unsigned long add)
{
	ext4_fs_t *fs = r->fs;
	unsigned g;
	unsigned long off, freed = 0, already = 0;
	int uninit = 0, e;

	ext4_io_lock(fs);
	e = rs_quiesce(fs, RS_TXN_SPARE);
	if (e)
		goto out;
	g = fs->groups_count - 1;
	off = o - ext4_group_first_block(fs, g);
	if (o != fs->blocks_count || off + add > fs->blocks_per_group) {
		e = -EINVAL;
		goto out;
	}
	ext4_bg_lock(fs, g);
	if (ext4_load_block_bitmap(fs, g, r->buf, &uninit) != ST_OK) {
		ext4_bg_unlock(fs, g);
		e = -EIO;
		goto out;
	}
	if (uninit)
		ext4_bg_block_uninit_clear(fs, g,
					   ext4_bitmap_free_blocks(fs, g, r->buf));
	for (unsigned long b = off; b < off + add; b++) {
		if (!ext4_bm_test(r->buf, b)) {
			already++;
			continue;
		}
		ext4_bm_clear(r->buf, b);
		freed++;
	}
	if (already)
		ext4_fs_error(fs, "resize: blocks past the end of the last "
				  "group already free in its bitmap",
			      0);
	ext4_block_bitmap_csum_set(fs, g, r->buf);
	if (ext4_write_block(fs, ext4_gd_block_bitmap(fs, g), r->buf) !=
	    ST_OK) {
		ext4_bg_unlock(fs, g);
		if (fs->st->txn.active)
			fs->st->txn.n = 0;
		e = -EIO;
		goto out;
	}
	{
		uint32_t cur = fs->gdt[g].bg_free_blocks_count_lo;

		if (fs->desc_size >= 64)
			cur |= (uint32_t)fs->gdt[g].bg_free_blocks_count_hi
			       << 16;
		cur += (uint32_t)freed;
		fs->gdt[g].bg_free_blocks_count_lo = (uint16_t)cur;
		if (fs->desc_size >= 64)
			fs->gdt[g].bg_free_blocks_count_hi =
				(uint16_t)(cur >> 16);
	}
	ext4_gd_dirty(fs, g);
	ext4_bg_unlock(fs, g);

	rs_sb_set_blocks(fs, o + add);
	rs_sb_set_free(fs, rs_sb_free(fs) + add);
	fs->blocks_count = o + add;
	ext4_flush_meta(fs);
	e = rs_commit(fs);
	if (!e) {
		rs_sb_backups(r);
		ext4_dev_sync(fs, "resize-backups");
	}
out:
	rs_window_end(fs);
	ext4_io_unlock(fs);
	return e;
}

/* ---- turning the filesystem into a meta_bg one ------------------------------ */

/* The descriptor table cannot grow behind the superblock any more: from
 * here on new descriptor blocks go into the meta groups they describe.
 * The resize inode, whose reserved blocks are all used, goes. */
static int rs_convert_meta_bg(struct rs *r, int rinode)
{
	ext4_fs_t *fs = r->fs;
	ext4_inode in, orig;
	unsigned long dind = 0;
	int e;

	kprintf("ext4: converting file system to meta_bg\n");
	ext4_io_lock(fs);
	e = rs_quiesce(fs, RS_TXN_SPARE);
	if (e)
		goto out;
	if (rinode) {
		if (fs->sb_copy.s_reserved_gdt_blocks) {
			ext4_fs_error(fs, "resize: unexpected non-zero "
					  "s_reserved_gdt_blocks",
				      0);
			e = -EPERM;
			goto out;
		}
		if (ext4_read_inode_loc(fs, EXT4_RESIZE_INO, &in, NULL, NULL) !=
		    ST_OK) {
			e = -EIO;
			goto out;
		}
		int bad = rs_iblocks(fs, &in) != fs->block_size / 512;

		for (int i = 0; i < 15 && !bad; i++) {
			uint32_t v = rs_le32(in.i_block + i * 4);

			if (i == EXT4_DIND_SLOT ? v == 0 : v != 0)
				bad = 1;
		}
		if (bad) {
			ext4_fs_error(fs, "resize: corrupted/inconsistent "
					  "resize inode",
				      0);
			e = -EINVAL;
			goto out;
		}
		dind = rs_le32(in.i_block + EXT4_DIND_SLOT * 4);
		orig = in;
	}
	/* The resize inode first: if it cannot be stored, nothing else has
	 * changed yet, and what the transaction holds of it is dropped.
	 * Freeing its block afterwards uses r->buf for the bitmap, so that
	 * only a bitmap that cannot be read stops it. */
	if (rinode) {
		rs_set_le32(in.i_block + EXT4_DIND_SLOT * 4, 0);
		rs_set_iblocks(fs, &in, 0);
		if (ext4_write_inode_struct(fs, EXT4_RESIZE_INO, &in) !=
		    ST_OK) {
			if (fs->st->txn.active)
				fs->st->txn.n = 0;
			ext4_inode_cache_drop(fs, EXT4_RESIZE_INO);
			e = -EIO;
			goto out;
		}
	}
	fs->sb_copy.s_feature_compat &= ~EXT4_FEATURE_COMPAT_RESIZE_INODE;
	fs->sb_copy.s_feature_incompat |= EXT4_FEATURE_INCOMPAT_META_BG;
	fs->sb_copy.s_first_meta_bg =
		(uint32_t)rs_desc_blocks(r, fs->groups_count);
	fs->feature_compat = fs->sb_copy.s_feature_compat;
	fs->feature_incompat = fs->sb_copy.s_feature_incompat;
	if (rinode && ext4_free_blocks_run_buf(fs, dind, 1, r->buf) != ST_OK) {
		/* Undone: the resize inode as it was (dropped from the
		 * transaction, or stored again in place without a journal)
		 * and the superblock's features as they were kept. */
		if (fs->st->txn.active)
			fs->st->txn.n = 0;
		ext4_inode_cache_drop(fs, EXT4_RESIZE_INO);
		if (!rs_journaled(fs))
			ext4_write_inode_struct(fs, EXT4_RESIZE_INO, &orig);
		ext4_sb_geometry_copy(&fs->sb_copy, fs->st->sb_hold);
		fs->feature_compat = fs->sb_copy.s_feature_compat;
		fs->feature_incompat = fs->sb_copy.s_feature_incompat;
		ext4_flush_meta(fs);
		e = -EIO;
		goto out;
	}
	ext4_flush_meta(fs);
	e = rs_commit(fs);
	if (!e) {
		rs_sb_backups(r);
		ext4_dev_sync(fs, "resize-backups");
	}
out:
	rs_window_end(fs);
	ext4_io_unlock(fs);
	return e;
}

/* ---- the requests ------------------------------------------------------------ */

static int rs_init(struct rs *r, ext4_fs_t *fs)
{
	mm_memset(r, 0, sizeof(*r));
	r->fs = fs;
	ext4_part_refresh(fs);
	r->per_block = fs->block_size / fs->desc_size;
	r->apb = fs->block_size / 4;
	r->itb = ext4_itable_blocks(fs);
	r->buf = (uint8_t *)kalloc(fs->block_size);
	if (!r->buf)
		return -ENOMEM;
	/* Zeroes for the inode tables: up to 1 MiB at a time. */
	for (unsigned long bytes = 1ul << 20; bytes >= fs->block_size;
	     bytes >>= 1) {
		if (bytes < fs->block_size)
			break;
		r->zero = (uint8_t *)kalloc(bytes);
		if (r->zero) {
			mm_memset(r->zero, 0, bytes);
			r->zero_blocks = bytes / fs->block_size;
			break;
		}
	}
	if (!r->zero)
		return -ENOMEM;
	return 0;
}

static void rs_release(struct rs *r)
{
	if (r->buf)
		kfree(r->buf);
	if (r->zero)
		kfree(r->zero);
	if (r->g)
		kfree(r->g);
	if (r->dind_buf)
		kfree(r->dind_buf);
}

static int rs_alloc_batch(struct rs *r)
{
	if (r->g && r->cap >= r->resize_bg)
		return 0;
	if (r->g)
		kfree(r->g);
	r->g = (struct rs_group *)kalloc((unsigned long)r->resize_bg *
					 sizeof(struct rs_group));
	r->cap = r->g ? r->resize_bg : 0;
	return r->g ? 0 : -ENOMEM;
}

/* The checks every request makes first, and the one-at-a-time flag. */
static int rs_begin(ext4_fs_t *fs)
{
	if (!capable())
		return -EPERM;
	if (fs->sb_copy.s_reserved_gdt_blocks &&
	    !(fs->feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE)) {
		ext4_fs_error(fs, "resize_inode disabled but reserved GDT "
				  "blocks non-zero",
			      0);
		return -EUCLEAN;
	}
	if (fs->sb_copy.s_state & EXT4_ERROR_FS) {
		kprintf("ext4: there are errors in the filesystem, so online "
			"resizing is not allowed\n");
		return -EPERM;
	}
	if (fs->feature_compat & EXT4_FEATURE_COMPAT_SPARSE_SUPER2) {
		kprintf("ext4: online resizing not supported with "
			"sparse_super2\n");
		return -EOPNOTSUPP;
	}
	int zero = 0;

	if (!__atomic_compare_exchange_n(&fs->st->resizing, &zero, 1, 0,
					 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return -EBUSY;
	return 0;
}

static void rs_end(ext4_fs_t *fs)
{
	__atomic_store_n(&fs->st->resizing, 0, __ATOMIC_RELEASE);
}

static int rs_want_write(ext4_fs_t *fs)
{
	if (fs->read_only || (fs->mnt_opts & EXT4_MNT_NOLOAD) ||
	    ext4_journal_aborted(fs))
		return -EROFS;
	return 0;
}

/* EXT4_IOC_RESIZE_FS: grow to `n' blocks. */
static int rs_resize_fs(ext4_fs_t *fs, unsigned long n)
{
	struct rs r;
	unsigned long n_retry = 0;
	unsigned long flexbg_size = ext4_flex_size(fs);
	int e;

	e = rs_init(&r, fs);
	if (e) {
		rs_release(&r);
		return e;
	}
	if (n == 0 || !rs_dev_readable(&r, n - 1)) {
		kprintf("ext4: can't read last block, resize aborted\n");
		rs_release(&r);
		return -ENOSPC;
	}
	unsigned long fdb = fs->first_data_block;
	unsigned long bpg = fs->blocks_per_group;
retry:;
	unsigned long o = fs->blocks_count;

	kprintf("ext4: resizing filesystem from %lu to %lu blocks\n", o, n);
	if (n < o) {
		kprintf("ext4: can't shrink FS - resize aborted\n");
		e = -EINVAL;
		goto out;
	}
	if (n == o)
		goto out;
	if (!(fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) &&
	    n > 0xFFFFFFFFul) {
		kprintf("ext4: %lu blocks need the 64bit feature\n", n);
		e = -EINVAL;
		goto out;
	}
	unsigned long n_group = (n - 1 - fdb) / bpg;

	if (n_group >= (0xFFFFFFFFul + 1ul) / fs->inodes_per_group) {
		kprintf("ext4: resize would cause inodes_count overflow\n");
		e = -EINVAL;
		goto out;
	}
	unsigned long o_group = (o - 1 - fdb) / bpg;
	unsigned long offset = (o - 1 - fdb) % bpg;
	unsigned long n_desc = rs_desc_blocks(&r, n_group + 1);
	unsigned long o_desc = rs_desc_blocks(&r, fs->groups_count);
	int meta = (fs->feature_incompat & EXT4_FEATURE_INCOMPAT_META_BG) != 0;
	int rinode =
		(fs->feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE) != 0;

	if (rinode) {
		if (meta) {
			ext4_fs_error(fs, "resize_inode and meta_bg enabled "
					  "simultaneously",
				      0);
			e = -EINVAL;
			goto out;
		}
		unsigned long res = fs->sb_copy.s_reserved_gdt_blocks;

		if (n_desc > o_desc + res) {
			/* As far as the reserved blocks reach, then on
			 * as meta_bg. */
			n_retry = n;
			n_desc = o_desc + res;
			n_group = n_desc * r.per_block;
			n = n_group * bpg + fdb;
			n_group--;
		}
	}
	if ((!rinode && !meta && n_desc > o_desc) || n == o) {
		e = rs_convert_meta_bg(&r, rinode);
		if (e)
			goto out;
		if (n_retry) {
			n = n_retry;
			n_retry = 0;
			goto retry;
		}
	}
	/* The last group must have room for all the metadata a group may
	 * hold. */
	if (ext4_group_first_block(fs, (unsigned)n_group) +
		    rs_group_overhead(fs, n_group) + 2 + r.itb + 1 >=
	    n) {
		n = ext4_group_first_block(fs, (unsigned)n_group);
		n_retry = 0;
		goto retry;
	}
	/* The batches must fit the journal: known before anything changes. */
	if (n_group > o_group) {
		e = rs_batch_size(&r, o_group, n_group);
		if (e)
			goto out;
	}
	/* Fill up the last group. */
	{
		unsigned long add = (n_group == o_group) ?
					    n - o :
					    bpg - (offset + 1);

		if (add > 0) {
			e = rs_extend_last(&r, o, add);
			if (e)
				goto out;
		}
	}
	if (fs->blocks_count == n && n_retry == 0)
		goto out;

	e = rs_batch_size(&r, o_group, n_group);
	if (e)
		goto out;
	e = rs_alloc_batch(&r);
	if (e)
		goto out;
	while (rs_setup_next(&r, n)) {
		if (rs_alloc_tables(&r, flexbg_size) != 0) {
			kprintf("ext4: resize: no room for the tables of "
				"groups %lu-%lu\n",
				r.g[0].group, r.g[0].group + r.count - 1);
			e = -ENOSPC;
			break;
		}
		e = rs_flex_add(&r);
		if (e)
			break;
	}
	if (!e && n_retry) {
		n = n_retry;
		n_retry = 0;
		goto retry;
	}
out:
	if (e)
		kprintf("ext4: error (%d) occurred during file system resize\n",
			e);
	kprintf("ext4: resized filesystem to %lu\n", fs->blocks_count);
	rs_release(&r);
	return e;
}

/* EXT4_IOC_GROUP_EXTEND: the last group grows (at most to a full group). */
static int rs_group_extend(ext4_fs_t *fs, unsigned long n)
{
	struct rs r;
	unsigned long o = fs->blocks_count;
	unsigned long last, add;
	int e;

	if (n == 0 || n == o)
		return 0;
	if (n > (~0ul >> (fs->sb_copy.s_log_block_size + 1))) {
		kprintf("ext4: filesystem too large to resize to %lu blocks "
			"safely\n",
			n);
		return -EINVAL;
	}
	if (n < o) {
		kprintf("ext4: can't shrink FS - resize aborted\n");
		return -EINVAL;
	}
	last = (o - fs->first_data_block) % fs->blocks_per_group;
	if (last == 0) {
		kprintf("ext4: need to use ext2online to resize further\n");
		return -EPERM;
	}
	add = fs->blocks_per_group - last;
	if (o + add > n)
		add = n - o;
	if (o + add < n)
		kprintf("ext4: will only finish group (%lu blocks, %lu new)\n",
			o + add, add);
	e = rs_init(&r, fs);
	if (!e && !rs_dev_readable(&r, o + add - 1)) {
		kprintf("ext4: can't read last block, resize aborted\n");
		e = -ENOSPC;
	}
	if (!e)
		e = rs_extend_last(&r, o, add);
	rs_release(&r);
	return e;
}

static inline int rs_outside(unsigned long b, unsigned long first,
			     unsigned long last)
{
	return b < first || b >= last;
}

static inline int rs_inside(unsigned long b, unsigned long first,
			    unsigned long last)
{
	return b >= first && b < last;
}

/* EXT4_IOC_GROUP_ADD: one group, laid out by the caller. */
static int rs_group_add(ext4_fs_t *fs, const struct ext4_new_group_input *in)
{
	struct rs r;
	unsigned long reserved_gdb;
	unsigned long gdb_off;
	int rinode =
		(fs->feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE) != 0;
	int e;

	e = rs_init(&r, fs);
	if (e)
		goto out;
	gdb_off = in->group % r.per_block;
	reserved_gdb = ext4_bg_has_super(fs, in->group) ?
			       fs->sb_copy.s_reserved_gdt_blocks :
			       0;
	if (gdb_off == 0 &&
	    !(fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER)) {
		kprintf("ext4: can't resize non-sparse filesystem further\n");
		e = -EPERM;
		goto out;
	}
	if (fs->blocks_count + in->blocks_count < fs->blocks_count ||
	    (!(fs->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) &&
	     fs->blocks_count + in->blocks_count > 0xFFFFFFFFul)) {
		kprintf("ext4: blocks_count overflow\n");
		e = -EINVAL;
		goto out;
	}
	if (fs->inodes_count + fs->inodes_per_group > 0xFFFFFFFFul) {
		kprintf("ext4: inodes_count overflow\n");
		e = -EINVAL;
		goto out;
	}
	if (reserved_gdb || gdb_off == 0) {
		if (!rinode || !fs->sb_copy.s_reserved_gdt_blocks) {
			kprintf("ext4: no reserved GDT blocks, can't resize\n");
			e = -EPERM;
			goto out;
		}
	}

	/* The group as the caller laid it out. */
	{
		unsigned long start = fs->blocks_count;
		unsigned long end = start + in->blocks_count;
		unsigned long itend = in->inode_table + r.itb;
		unsigned long overhead = rs_group_overhead(fs, in->group);
		unsigned long metaend = start + overhead;
		long free = (long)in->blocks_count - 2 - (long)overhead -
			    (long)r.itb;
		const char *why = 0;

		e = -EINVAL;
		if (in->group != fs->groups_count)
			kprintf("ext4: cannot add at group %u (only %u "
				"groups)\n",
				in->group, fs->groups_count);
		else if ((start - fs->first_data_block) %
			 fs->blocks_per_group)
			why = "last group not full";
		else if (in->blocks_count == 0 ||
			 in->blocks_count > fs->blocks_per_group)
			why = "bad group size";
		else if (!rs_txn_fits(&r, 1))
			rs_txn_refuse(&r); /* e stays -EINVAL */
		else if (in->reserved_blocks > in->blocks_count / 5)
			why = "reserved blocks too high";
		else if (free < 0)
			why = "bad blocks count";
		else if (!rs_dev_readable(&r, end - 1)) {
			why = "cannot read last block";
			e = -EIO;
		} else if (rs_outside(in->block_bitmap, start, end))
			why = "block bitmap not in group";
		else if (rs_outside(in->inode_bitmap, start, end))
			why = "inode bitmap not in group";
		else if (rs_outside(in->inode_table, start, end) ||
			 rs_outside(itend - 1, start, end))
			why = "inode table not in group";
		else if (in->inode_bitmap == in->block_bitmap)
			why = "block bitmap same as inode bitmap";
		else if (rs_inside(in->block_bitmap, in->inode_table, itend))
			why = "block bitmap in inode table";
		else if (rs_inside(in->inode_bitmap, in->inode_table, itend))
			why = "inode bitmap in inode table";
		else if (rs_inside(in->block_bitmap, start, metaend))
			why = "block bitmap in GDT table";
		else if (rs_inside(in->inode_bitmap, start, metaend))
			why = "inode bitmap in GDT table";
		else if (rs_inside(in->inode_table, start, metaend) ||
			 rs_inside(itend - 1, start, metaend))
			why = "inode table overlaps GDT table";
		else
			e = 0;
		if (why)
			kprintf("ext4: resize: group %u: %s\n", in->group, why);
		if (e)
			goto out;

		r.resize_bg = 1;
		e = rs_alloc_batch(&r);
		if (e)
			goto out;
		r.count = 1;
		mm_memset(&r.g[0], 0, sizeof(r.g[0]));
		r.g[0].group = in->group;
		r.g[0].block_bitmap = in->block_bitmap;
		r.g[0].inode_bitmap = in->inode_bitmap;
		r.g[0].inode_table = in->inode_table;
		r.g[0].blocks = in->blocks_count;
		r.g[0].mdata = in->blocks_count - (unsigned long)free;
		r.g[0].flags = 0;
	}
	e = rs_flex_add(&r);
out:
	rs_release(&r);
	return e;
}

long ext4_ioctl(vfs_file_t *f, unsigned long req, void *argp, task_t *cur)
{
	ext4_file_t *ef = (ext4_file_t *)(f ? f->fs_private : 0);
	ext4_fs_t *fs = ef ? ef->fs : 0;
	int e, e2;

	(void)cur;
	if (!fs)
		return -ENOTTY;
	switch (req) {
	case EXT4_IOC_RESIZE_FS: {
		uint64_t n;

		if (copy_from_user(&n, argp, sizeof(n)))
			return -EFAULT;
		e = rs_begin(fs);
		if (e)
			return e;
		e = rs_want_write(fs);
		if (!e) {
			e = rs_resize_fs(fs, (unsigned long)n);
			e2 = rs_journal_settle(fs);
			if (!e)
				e = e2;
		}
		rs_end(fs);
		return e;
	}
	case EXT4_IOC_GROUP_EXTEND: {
		uint32_t n;

		e = rs_begin(fs);
		if (e)
			return e;
		if (copy_from_user(&n, argp, sizeof(n)))
			e = -EFAULT;
		else if (fs->feature_ro_compat &
			 EXT4_FEATURE_RO_COMPAT_BIGALLOC) {
			kprintf("ext4: online resizing not supported with "
				"bigalloc\n");
			e = -EOPNOTSUPP;
		} else
			e = rs_want_write(fs);
		if (!e) {
			e = rs_group_extend(fs, n);
			e2 = rs_journal_settle(fs);
			if (!e)
				e = e2;
		}
		rs_end(fs);
		return e;
	}
	case EXT4_IOC_GROUP_ADD: {
		struct ext4_new_group_input in;

		if (copy_from_user(&in, argp, sizeof(in)))
			return -EFAULT;
		e = rs_begin(fs);
		if (e)
			return e;
		if (fs->feature_ro_compat & EXT4_FEATURE_RO_COMPAT_BIGALLOC) {
			kprintf("ext4: online resizing not supported with "
				"bigalloc\n");
			e = -EOPNOTSUPP;
		} else
			e = rs_want_write(fs);
		if (!e) {
			e = rs_group_add(fs, &in);
			e2 = rs_journal_settle(fs);
			if (!e)
				e = e2;
		}
		rs_end(fs);
		return e;
	}
	default:
		return -ENOTTY;
	}
}

/* ---- /sys/fs/ext4/features ---------------------------------------------------- */

static long ext4_feature_show(struct pfs_node *n, char *buf, long cap)
{
	(void)n;
	return pfs_printf(buf, cap, 0, "supported\n");
}

/* What the tools look for before they use a kernel feature: e2fsprogs'
 * resize2fs grows a filesystem whose descriptor table needs more blocks
 * than it reserved only when meta_bg_resize is there. */
void ext4_sysfs_init(void)
{
	sysfs_mkdir("fs/ext4/features");
	sysfs_add_attr("fs/ext4/features", "meta_bg_resize", ext4_feature_show,
		       NULL, NULL, 0);
}
