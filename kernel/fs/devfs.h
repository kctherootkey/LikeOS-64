/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_DEVFS_H_
#define _KERNEL_DEVFS_H_

#include <kernel/fs/vfs.h>
#include <kernel/uapi/stat.h>
#include <kernel/io/tty.h>

int devfs_init(void);
/* Register /dev/kmsg (kernel/fs/kmsg.c); called by devfs_init(). */
void kmsg_init(void);
int devfs_open(const char *path, int flags, vfs_file_t **out);
int devfs_open_for_task(const char *path, int flags, unsigned int cmode,
			vfs_file_t **out,
			task_t *cur);
int devfs_stat(const char *path, struct kstat *st);
/* The /dev path of the device numbered `rdev' (block when `is_blk'):
 * ST_OK or ST_NOT_FOUND. */
int devfs_path_for_rdev(int is_blk, uint64_t rdev, char *out, size_t cap);
/* /dev/fd/N + /dev/stdin/stdout/stderr: returns the caller-relative fd the
 * path names (open = dup, performed by the syscall layer), or -1. */
int devfs_fd_alias_target(const char *path);
int devfs_chdir(const char *path);
int devfs_close(vfs_file_t *f);
long devfs_read(vfs_file_t *f, void *buf, long bytes);
long devfs_write(vfs_file_t *f, const void *buf, long bytes);
int devfs_ioctl(vfs_file_t *f, unsigned long req, void *argp, task_t *cur);
int devfs_fstat(vfs_file_t *f, struct kstat *st);
/* Set st_dev (devfs's) and st_ino of a /dev name the syscall layer reports
 * itself (a console descriptor, a /dev/fd/N link): from st_mode and st_rdev
 * for a device, else from `path'.  The numbers devfs_stat() gives. */
void devfs_stat_ids(struct kstat *st, const char *path);
/* /dev path an open devfs handle was opened under; -1 if not a devfs handle. */
int devfs_fpath(vfs_file_t *f, char *out, size_t cap);
int devfs_is_devfile(vfs_file_t *f);
/* An anonymous file (eventfd, timerfd, signalfd, inotify, DRM objects). */
int devfs_file_is_anon(vfs_file_t *f);
int devfs_file_is_blk(vfs_file_t *f); // a block-device node (kernel/fs/device.h)
int devfs_is_fb0(vfs_file_t *f);
/* /dev/zero: a mapping of it is zero-filled anonymous memory. */
int devfs_is_zero(vfs_file_t *f);
/* POSIX shared memory object behind a /dev/shm handle, or NULL. */
struct shm_object *devfs_shm_object(vfs_file_t *f);
/* read() or write() of such an object at `pos'. */
long devfs_shm_rw(vfs_file_t *f, void *buf, long bytes, uint64_t pos, int write);
/* memfd seals: add==0 reads into *out, add!=0 ORs seals in. */
int devfs_shm_seals(vfs_file_t *f, int add, unsigned seals, unsigned *out);
/* A handle on a shared memory object itself, for one no name reaches any
 * more (a System V segment after IPC_RMID).  Consumes the caller's reference
 * on `obj', on failure too. */
int devfs_shm_handle(struct shm_object *obj, int flags, vfs_file_t **out);
/* A new open of the object the open devfs file `f' refers to, with `flags'
 * (open()'s), as opening /proc/<pid>/fd/<n> makes one: its own open file
 * description, the access checked against the object.  For shared memory
 * objects (memfd, /dev/shm); ST_NXIO for any other file.  An ST_* status. */
int devfs_reopen(vfs_file_t *f, int flags, vfs_file_t **out);
struct evdev_client;
/* The event queue (client) of a /dev/input/eventN handle, or NULL. */
struct evdev_client *devfs_evdev_client(vfs_file_t *f);
/* Registered device nodes / anonymous device files (kernel/fs/device.h):
 * poll dispatch (returns -1 if `f' is not one) and the mmap hook. */
struct poll_table;
int devfs_device_poll(vfs_file_t *f, short events, struct poll_table *pt,
		      short *revents);
long devfs_seek(vfs_file_t *f, long offset, int whence);

// Helpers for syscall layer
const vfs_ops_t *devfs_get_ops(void);
tty_t *devfs_get_tty(vfs_file_t *f);
int devfs_get_pty_master_id(vfs_file_t *f);

#endif
