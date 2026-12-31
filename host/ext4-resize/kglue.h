/*
 * LikeOS - ext4 host tests: the bridge between the test program (built
 * against the build machine's C library) and the driver with its fake
 * kernel (kglue.c, built against the kernel's own headers).  Only plain C
 * types cross it, since the two sides do not share a header set.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_EXT4_TESTS_KGLUE_H
#define LIKEOS_EXT4_TESTS_KGLUE_H

/* ---- provided by the test program -------------------------------------- */

/* The device: sectors of 512 bytes.  0 on success, nonzero on an error. */
int host_dev_read(void *dev, unsigned long lba, unsigned long count,
		  void *buf);
int host_dev_write(void *dev, unsigned long lba, unsigned long count,
		   const void *buf);
int host_dev_sync(void *dev);
/* Give the processor to another thread (a sleeping task's wait). */
void host_yield(void);
/* Seconds since the epoch. */
unsigned long long host_time(void);
/* A kernel log line. */
void host_log(const char *line);

/* ---- provided by kglue.c ------------------------------------------------ */

/* Once, before anything else. */
void kg_init(void);
/* Make the calling thread a kernel task (each thread that calls into the
 * driver, the main one included). */
void kg_task_enter(void);
/* Whether the caller has the administrator capability. */
void kg_set_capable(int yes);

typedef struct kg_mount kg_mount;

/* Mount the filesystem on `dev' of `sectors' 512-byte sectors.  NULL and
 * *err set (a negative status) on failure. */
kg_mount *kg_mount_dev(void *dev, unsigned long sectors, int read_only,
		       const char *opts, int *err);
/* The device grew (or shrank): what the block layer reports from now on. */
void kg_set_sectors(kg_mount *m, unsigned long sectors);
/* Unmount as the VFS does: pages, inodes, sync, device flush, then the
 * filesystem's own unmount.  0 or a negative status. */
int kg_unmount(kg_mount *m);
/* Forget the mount as a power loss would: nothing more is written. */
void kg_abandon(kg_mount *m);

/* Files: create (or replace) `path' with `size' bytes of a pattern made
 * from `seed', check one, make a directory.  0 or a negative status. */
int kg_write_file(kg_mount *m, const char *path, unsigned long size,
		  unsigned seed);
int kg_check_file(kg_mount *m, const char *path, unsigned long size,
		  unsigned seed);
int kg_mkdir(kg_mount *m, const char *path);
int kg_unlink(kg_mount *m, const char *path);
/* sync(2) of the filesystem. */
int kg_sync(kg_mount *m);

/* An ioctl on the directory `path' (opened read-only, as resize2fs opens
 * the mount point), through the VFS's dispatch.  The result. */
long kg_ioctl(kg_mount *m, const char *path, unsigned long req, void *arg);

/* What the mounted instance believes. */
unsigned long kg_blocks(kg_mount *m);
unsigned long kg_groups(kg_mount *m);
unsigned long kg_block_size(kg_mount *m);
unsigned long kg_free_blocks(kg_mount *m);
int kg_fs_error(kg_mount *m);
/* Refusing writes (the errors= policy); the journal aborted. */
int kg_read_only(kg_mount *m);
int kg_journal_aborted(kg_mount *m);
/* Every buffer of the block pool in use (on) or given back: the driver's
 * block buffers come from the allocator meanwhile. */
void kg_hold_pool(kg_mount *m, int on);
/* The allocation count (kg_fail_alloc's) when a kernel message holding
 * `msg' is logged next; -1 until then. */
void kg_mark_allocs(const char *msg);
long kg_marked_allocs(void);
/* In the window of a resize under the metadata lock (rs_quiesce on). */
int kg_resize_window(kg_mount *m);
/* Journal block buffers held beyond what ordinary operations keep: `running'
 * for the running transaction and `batch' for the batch, or as many as are in
 * use. */
long kg_journal_spare(kg_mount *m, unsigned running, unsigned batch);
/* Mark the instance as in the middle of a resize (or not). */
void kg_set_resizing(kg_mount *m, int on);

/* From now on, in the requests of kg_ioctl, kernel allocation number `at'
 * fails (counted from 0), or with `from_on' every one from it on; -1
 * counts without failing. */
void kg_fail_alloc(long at, int from_on);
/* Allocations counted, and failed, since kg_fail_alloc. */
long kg_allocs(void);
long kg_allocs_failed(void);
/* At allocation number `at' of the requests counted (kg_fail_alloc(-1, 0)
 * arms the counting), call fn(arg) once, inside the request. */
void kg_alloc_hook(long at, void (*fn)(void *), void *arg);
/* A metadata error, as the driver reports one it finds (the error record
 * stored in the superblock, the errors= policy applied). */
void kg_inject_error(kg_mount *m);
/* Stop counting. */
#define kg_fail_alloc_off() kg_fail_alloc(-2, 0)

/* Kernel warnings (WARN, BUG_ON that returned) seen so far. */
long kg_warnings(void);

#endif /* LIKEOS_EXT4_TESTS_KGLUE_H */
