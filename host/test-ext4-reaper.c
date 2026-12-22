/* The reaper and a task still in its exit path (kernel/ke/sched.c,
 * dead_thread_reap()), against the real ext4 driver.
 *
 * A task that has exited can be handed to the reaper before it has finished
 * its exit path -- its parent's waitpid() reaps on has_exited -- and that
 * path still enters the filesystem: the write-back of a shared file mapping,
 * the close of a file.  The reaper gives back the filesystem locks of a dead
 * task (one killed in the middle of an operation can never do so itself);
 * done to a task that is still running, it takes them from under the
 * operation in progress and throws its running transaction away.  The
 * kernel's reaper leaves them while task_still_exiting().
 *
 * Played on the filesystem harness (host/test-fs.sh), whose one task plays
 * several by switching its id (test_task_set_id).  Task A (id 500), in its
 * exit path (in_exit_path set), writes back into a file; at the first device
 * transfer it makes (a read, or a write of its commit) while it holds the
 * metadata lock with changes in its running transaction -- the point where
 * it sleeps on the disk -- the reaper (another processor) runs its pass over
 * A, then task B (id 700) writes a file of its own if it can get the locks
 * now; in the kernel it would sleep until A lets go, so here it then runs
 * after A.  Then more writes and an unmount; the script runs e2fsck on the
 * image.
 *
 *   --unguarded   the reaper as it was: A's locks given back regardless
 *   (default)     the kernel's reaper: not while task_still_exiting(A)
 *
 * The run prints "RESULT fired=N warnings=N aborted=N ro=N inside=N", inside
 * telling whether B's write ran inside A's operation.
 *
 * Built by host/test-ext4.sh (t_locks) with the runner's sources included
 * (host/test-fs-main.c, its main renamed) and the harness objects.
 *
 * Copyright (C) 2026 The LikeOS Project */
#define main test_fs_runner_main
#include "host/test-fs-main.c"
#undef main
#include <kernel/fs/ext4/ext4_int.h>

#define ID_HARNESS 100
#define ID_A 500
#define ID_REAPER 600
#define ID_B 700

extern long test_warnings;

static int g_unguarded;
static int (*g_real_read)(block_device_t *, unsigned long, unsigned long,
			  void *);
static int (*g_real_write)(block_device_t *, unsigned long, unsigned long,
			   const void *);
static int g_armed, g_in_hook, g_fired, g_pending, g_inside;

static int write_file(const char *path, long len, int pat)
{
	vfs_file_t *f = NULL;
	char *buf;
	long w;
	int r;

	buf = (char *)kalloc((size_t)len);
	if (!buf)
		return ST_NOMEM;
	for (long i = 0; i < len; i++)
		buf[i] = (char)(pat + i * 7);
	r = op_open(path, O_RDWR | O_CREAT, 0644, &f);
	if (r != ST_OK) {
		kfree(buf);
		return r;
	}
	w = op_pwrite(f, buf, len, 0);
	op_close(f);
	kfree(buf);
	return w == len ? ST_OK : (w < 0 ? (int)w : ST_IO);
}

/* One pass of the reaper over the dead task `dead'
 * (dead_thread_reap()): its filesystem locks, when it can no longer give
 * them back itself. */
static void reaper_pass(task_t *dead, uint64_t dead_id)
{
	if (g_unguarded || !task_still_exiting(dead))
		g_m.ops->release_locks_for_task(&g_m, dead_id);
}

/* Task B, another task writing while A is in its exit path. */
static void task_b(void)
{
	task_t *t = sched_current();
	uint64_t id = t->id;
	bool ex = t->in_exit_path;

	test_task_set_id(ID_B);
	t->in_exit_path = false;
	if (write_file("/b-file", 300 * 1024, 3) != ST_OK)
		h_printf("note: task B's write failed\n");
	t->in_exit_path = ex;
	test_task_set_id(id);
}

/* At a device transfer of A's -- a read of a block it needs, or the writes
 * of its commit -- made while it holds the metadata lock with changes in its
 * running transaction: A sleeps on the disk there, inside its operation. */
static void hook_io(void)
{
	ext4_fs_t *fs = ext4_fs_of(&g_m);

	if (!g_armed || g_in_hook || g_fired || !fs || !fs->st)
		return;
	if (!fs->st->meta.writer || fs->st->meta.owner != ID_A ||
	    !fs->st->txn.active || fs->st->txn.n == 0)
		return;
	g_in_hook = 1;
	g_fired = 1;
	{
		task_t *t = sched_current(); /* A, as the reaper sees it */
		uint64_t id = t->id;

		test_task_set_id(ID_REAPER);
		reaper_pass(t, ID_A);
		test_task_set_id(id);
	}
	/* B gets in now if nothing it needs is held any more; else it sleeps
	 * until A has finished. */
	if (!fs->st->meta.writer) {
		g_inside = 1;
		task_b();
	} else {
		g_pending = 1;
	}
	g_in_hook = 0;
}

static int hook_read(block_device_t *dev, unsigned long lba,
		     unsigned long count, void *buf)
{
	int r = g_real_read(dev, lba, count, buf);

	hook_io();
	return r;
}

static int hook_write(block_device_t *dev, unsigned long lba,
		      unsigned long count, const void *buf)
{
	hook_io();
	return g_real_write(dev, lba, count, buf);
}

int main(int argc, char **argv)
{
	const char *image = NULL;
	ext4_fs_t *fs;
	task_t *t;
	int aborted = 0, ro = 0;

	for (int i = 1; i < argc; i++) {
		if (streq(argv[i], "--unguarded"))
			g_unguarded = 1;
		else
			image = argv[i];
	}
	if (!image) {
		h_fprintf_err("usage: test-ext4-reaper [--unguarded] IMAGE\n");
		return 2;
	}
	if (hbd_open(image, 512, 0, 0))
		return 2;
	test_task_init(0, 0);
	test_bdev_setup("sdz1", 0);
	pagecache_init();
	icache_init();
	dcache_init();
	g_leakcheck = 0;
	if (do_mount(0, NULL) != ST_OK) {
		h_printf("FAIL mount\n");
		return 1;
	}
	fs = ext4_fs_of(&g_m);
	t = sched_current();
	g_real_read = test_bdev.read;
	g_real_write = test_bdev.write;
	test_bdev.read = hook_read;
	test_bdev.write = hook_write;

	/* The file A writes back into exists already (made, and given its
	 * size, before it was mapped), so what the write-back changes are the
	 * block allocation's bitmaps and descriptors. */
	if (write_file("/a-file", 4096, 0) != ST_OK)
		h_printf("note: the file to write back could not be made\n");

	/* Task A: exited and running the rest of its exit path. */
	test_task_set_id(ID_A);
	t->in_exit_path = true;
	g_armed = 1;
	/* Larger than a block group at every block size tested (8 MB at
	 * 1 KB, 32 MB at 2 KB), so the allocation reads the next group's
	 * bitmap from the device in the middle of the operation -- where A
	 * sleeps on the disk with changes in its running transaction. */
	if (write_file("/a-file", 36L * 1024 * 1024, 1) != ST_OK)
		h_printf("note: task A's write failed\n");
	g_armed = 0;
	/* A parks: finished.  The reaper's next pass over it. */
	t->in_exit_path = false;
	test_task_set_id(ID_REAPER);
	reaper_pass(t, ID_A);
	test_task_set_id(ID_HARNESS);
	if (g_pending)
		task_b();

	/* The filesystem goes on being used: allocations in every group. */
	for (int i = 0; i < 6; i++) {
		char p[32];

		h_snprintf(p, sizeof(p), "/c-file-%d", i);
		if (write_file(p, 2L * 1024 * 1024, 10 + i) != ST_OK)
			h_printf("note: write of %s failed\n", p);
	}
	aborted = ext4_journal_aborted(fs);
	ro = ext4_is_ro(fs);
	test_bdev.read = g_real_read;
	test_bdev.write = g_real_write;
	mnt_flush();
	do_umount();
	h_printf("RESULT fired=%d warnings=%ld aborted=%d ro=%d inside=%d\n",
		 g_fired, test_warnings, aborted, ro, g_inside);
	return 0;
}
