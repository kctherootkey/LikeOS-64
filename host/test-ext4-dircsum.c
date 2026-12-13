/* Unit test of the ext4 driver's directory block checksum check
 * (ext4_dir_csum_ok, kernel/fs/ext4/csum.c) on the three kinds of block a
 * directory holds: a leaf, an htree root and an htree interior node.
 *
 * The root is built the way indexing a directory leaves it on disk: block 0
 * was a leaf with a checksum tail, its entries were moved out and the block
 * cleared up to the old tail but not the tail itself, and the index tail now
 * shares its last eight bytes.  That block has to pass as an index block --
 * verified as a leaf it fails every time, which is what made the folders of
 * an indexed directory look empty.
 *
 * Built by host/test-ext4.sh (dircsum) the same way as test-ext4-rwsem.c.
 *
 * Copyright (C) 2026 The LikeOS Project */

void test_task_init(uint32_t uid, uint32_t gid);
extern long test_warnings;

#include "kernel/fs/ext4/super.c"
#include "kernel/fs/ext4/csum.c"
#include "kernel/fs/ext4/lock.c"
#include "kernel/fs/ext4/buffer.c"
#include "kernel/fs/ext4/balloc.c"
#include "kernel/fs/ext4/ialloc.c"
#include "kernel/fs/ext4/mballoc.c"
#include "kernel/fs/ext4/inode.c"
#include "kernel/fs/ext4/extents.c"
#include "kernel/fs/ext4/indirect.c"
#include "kernel/fs/ext4/namei.c"
#include "kernel/fs/ext4/hash.c"
#include "kernel/fs/ext4/dir.c"
#include "kernel/fs/ext4/file.c"
#include "kernel/fs/ext4/symlink.c"
#include "kernel/fs/ext4/xattr.c"
#include "kernel/fs/ext4/ops.c"
#include "kernel/fs/ext4/journal.c"
#include "kernel/fs/ext4/resize.c"

/* The VFS walk is not part of this test. */
int vfs_link_hop(vfs_mount_t *m, const char *path, unsigned long cs,
		 unsigned long ce, const char *target)
{
	(void)m;
	(void)path;
	(void)cs;
	(void)ce;
	(void)target;
	return 0;
}

static int failures;

#define CHECK(cond)                                                       \
	do {                                                              \
		if (!(cond)) {                                            \
			h_printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, \
				 #cond);                                  \
			failures++;                                       \
		}                                                         \
	} while (0)

#define BS 4096u
#define DIR_INO 10747906ul
#define DIR_GEN 0x1964a70cu

static void put16(uint8_t *p, uint16_t v)
{
	mm_memcpy(p, &v, 2);
}

static void put32(uint8_t *p, uint32_t v)
{
	mm_memcpy(p, &v, 4);
}

static void dirent(uint8_t *p, uint32_t ino, uint16_t rec, const char *name,
		   uint8_t ft)
{
	uint8_t n = (uint8_t)kstrlen(name);

	put32(p, ino);
	put16(p + 4, rec);
	p[6] = n;
	p[7] = ft;
	mm_memcpy(p + 8, name, n);
}

/* A leaf checksum tail over the block as it stands. */
static void leaf_tail(const ext4_fs_t *fs, uint8_t *blk)
{
	uint8_t *t = blk + BS - 12;
	uint32_t seed = ext4_inode_csum_seed(fs, DIR_INO, DIR_GEN);

	put32(t, 0);
	put16(t + 4, 12);
	t[6] = 0;
	t[7] = 0xDE;
	put32(t + 8, ext4_crc32c(seed, blk, BS - 12));
}

/* An index block's checksum, over the tail's reserved word as stored. */
static void dx_tail(const ext4_fs_t *fs, uint8_t *blk, unsigned count_off)
{
	uint16_t limit, count;
	uint32_t seed = ext4_inode_csum_seed(fs, DIR_INO, DIR_GEN), z = 0, c;
	uint8_t *t;

	mm_memcpy(&limit, blk + count_off, 2);
	mm_memcpy(&count, blk + count_off + 2, 2);
	t = blk + count_off + limit * 8u;
	c = ext4_crc32c(seed, blk, count_off + count * 8u);
	c = ext4_crc32c(c, t, 4);
	c = ext4_crc32c(c, &z, 4);
	put32(t + 4, c);
}

int main(void)
{
	ext4_fs_t *fs = (ext4_fs_t *)kcalloc(1, sizeof(*fs));
	uint8_t *blk = (uint8_t *)kcalloc(1, BS);
	uint32_t seed;

	test_task_init(0, 0);
	fs->block_size = BS;
	fs->has_metadata_csum = 1;
	fs->csum_seed = 0x5a17c0deu;
	seed = ext4_inode_csum_seed(fs, DIR_INO, DIR_GEN);

	/* 1. A leaf: passes, and fails once a byte of it changes. */
	mm_memset(blk, 0, BS);
	dirent(blk, DIR_INO, 12, ".", 2);
	dirent(blk + 12, 2, 12, "..", 2);
	dirent(blk + 24, 4242, BS - 12 - 24, "bin", 2);
	leaf_tail(fs, blk);
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 1);
	blk[30] ^= 1;
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 0);

	/* 2. The same block indexed: entries moved out, the block cleared up
	 *    to the old tail, ".." over the rest, root info, count/limit, one
	 *    entry, and the index checksum where the old tail's was. */
	mm_memset(blk, 0, BS);
	dirent(blk, DIR_INO, 12, ".", 2);
	dirent(blk + 12, 2, BS - 24, "..", 2);
	dirent(blk + 24, 4242, BS - 12 - 24, "bin", 2);
	leaf_tail(fs, blk);
	mm_memset(blk + 24, 0, BS - 12 - 24);
	put16(blk + 12 + 4, BS - 12);
	blk[24 + 4] = 1; /* hash version */
	blk[24 + 5] = 8; /* info_length; no indirect levels */
	put16(blk + 32, (BS - 32 - 8) / 8); /* limit */
	put16(blk + 34, 1); /* count */
	put32(blk + 36, 1); /* block of the first leaf */
	dx_tail(fs, blk, 32);
	/* What is still there looks like a leaf tail and does not verify as
	 * one: the condition the leaf-only check reported as damage. */
	CHECK(blk[BS - 12 + 4] == 12 && blk[BS - 12 + 7] == 0xDE);
	CHECK(ext4_crc32c(seed, blk, BS - 12) !=
	      *(uint32_t *)(blk + BS - 4));
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 1);
	blk[36] ^= 1; /* a damaged index entry is still caught */
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 0);
	blk[36] ^= 1;
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN + 1, blk) == 0);

	/* 3. An interior node: a fake entry over the whole block. */
	mm_memset(blk, 0, BS);
	put32(blk, 0);
	put16(blk + 4, BS);
	put16(blk + 8, (BS - 8 - 8) / 8); /* limit */
	put16(blk + 10, 2); /* count */
	put32(blk + 12, 3);
	put32(blk + 16, 0x40000000u);
	put32(blk + 20, 4);
	dx_tail(fs, blk, 8);
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 1);
	blk[20] ^= 1;
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 0);

	/* 4. An index written before checksums were on (no room for a tail)
	 *    is not reported. */
	mm_memset(blk, 0, BS);
	put32(blk, 0);
	put16(blk + 4, BS);
	put16(blk + 8, (BS - 8) / 8);
	put16(blk + 10, 1);
	CHECK(ext4_dir_csum_ok(fs, DIR_INO, DIR_GEN, blk) == 1);

	CHECK(test_warnings == 0);
	kfree(blk);
	kfree(fs);
	h_printf("test-ext4-dircsum: %s (%d failure(s))\n",
		 failures ? "FAILED" : "ok", failures);
	return failures ? 1 : 0;
}
