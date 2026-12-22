// LikeOS -- directory reading.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>
#include <kernel/mm/memory.h>

int64_t sys_getdents64(uint64_t fd, uint64_t dirp, uint64_t count)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (count == 0)
		return 0;
	if (!validate_user_ptr(dirp, count))
		return -EFAULT;
	/* The filesystems store straight into the buffer: listed no further
	 * than the process can reach (a PROT_NONE page, a hole). */
	count = mm_prefault_user_range(dirp, count, 1);
	if (!count)
		return -EFAULT;
	vfs_file_t *file = fdget(cur, (int)fd);
	long ret;

	if (!file)
		return -EBADF;
	/* Sockets and epoll instances were missing from this check, so
	 * getdents64() on one reached vfs_readdir with a marker. */
	if (fd_is_special(file)) {
		fdput(file);
		return -ENOTDIR;
	}
	/* Listing a directory is reading it: only through a descriptor opened
	 * for reading, which is the one the open checked read permission for. */
	if (!file_may_read(file)) {
		fdput(file);
		return -EBADF;
	}
	ret = vfs_readdir(file, (void *)dirp, (long)count);
	fdput(file);
	if (ret == ST_UNSUPPORTED)
		return -ENOTDIR;
	return ret;
}

int64_t sys_getdents(uint64_t fd, uint64_t dirp, uint64_t count)
{
	return sys_getdents64(fd, dirp, count);
}
