/*
 * The per-task file-descriptor table.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_FS_FILE_H
#define _KERNEL_FS_FILE_H

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h>
#include <kernel/fs/vfs.h>

struct fd_chunk;

vfs_file_t *fd_dup_entry(vfs_file_t *entry);
vfs_file_t *fd_dup_entry_at(task_t *cur, int fd);
int fd_install(task_t *task, vfs_file_t *file);
int fd_install_from(task_t *task, vfs_file_t *file, int from);
/* fd_install_from() with the new descriptor's flag byte (FD_CLOEXEC) set in
 * the same locked store, so no other thread's exec can see it without. */
int fd_install_from_flags(task_t *task, vfs_file_t *file, int from,
			  uint8_t fdflags);
/* Take back descriptor `fd' installed by this call if it still holds
 * `entry'; true when taken (the hold is the caller's again). */
bool fd_uninstall(task_t *task, int fd, vfs_file_t *entry);
/* Storage for descriptor `fd' in `task's table, made if missing.  0, -ENOMEM
 * or -EBADF (past TASK_MAX_FDS). */
int fd_ensure_slot(task_t *task, unsigned fd);
/* Release every entry in a dead table's extra chunks, and the chunks. */
void fd_ext_release(struct fd_chunk **ext);
int fd_is_special(vfs_file_t *file);
void fds_lock(task_t *task, uint64_t *flags);

/* Resolve a descriptor to the object it names, with a reference held, or NULL
 * if the descriptor is not open.  The result may be any of the kinds a slot
 * can hold -- ask fd_is_special() before treating it as a vfs_file_t.  EVERY
 * successful call must be paired with exactly one fdput(); see the block
 * comment in kernel/fs/file.c for why reading the slot directly is not safe in
 * a process that has threads. */
/* Copy one task's descriptor table into another, taking a reference on every
 * entry.  For fork: see the definition for why it takes two passes. */
void fd_table_clone(task_t *dst, task_t *src);
/* exec: a descriptor table still shared with another process becomes the
 * caller's own copy.  0 or -ENOMEM. */
int files_exec_unshare(task_t *cur, struct files_struct *spare);

vfs_file_t *fdget(task_t *task, int fd);
/* fstat()'s inode number of a socket or pipe end (stat.c); 0 otherwise. */
uint64_t vfs_special_file_ino(vfs_file_t *file);

/* Take a SECOND hold on an entry the caller already holds, for a reference
 * that must outlive the lookup which produced it.  Released with fdput() like
 * any other.  Returns 0 for an entry that names nothing. */
int fdhold(vfs_file_t *entry);

void fdput(vfs_file_t *entry);
void fds_unlock(task_t *task, uint64_t flags);

#endif /* _KERNEL_FS_FILE_H */
