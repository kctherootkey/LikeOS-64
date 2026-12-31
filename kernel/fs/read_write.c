// LikeOS -- read/write/readv/writev/lseek.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/uapi/status.h>
#include <kernel/uapi/stat.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/device.h>
#include <kernel/ke/waitq.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/pipe.h>
#include <kernel/io/tty.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>
#include <kernel/fs/namei.h>
#include <kernel/dev/block/blkdev.h>
#include <kernel/ke/syscalls.h>

/* Release tasks blocked in select()/poll()/epoll_wait().  A blocking read or
 * write parks on the object itself and sched_wake_channel() releases it; a
 * task multiplexing several descriptors parks on the poll layer's own channel
 * and only this releases it before its one-tick fallback expires. */
extern void poll_notify_wq(struct wait_queue_head *);

// Pipe read/write helpers.  `nonblock' adds to the end's own O_NONBLOCK
// (vmsplice's SPLICE_F_NONBLOCK).
static int64_t pipe_read_to_user(pipe_end_t *end, uint64_t buf, uint64_t count,
				 bool nonblock)
{
	if (!end || !end->pipe || !end->is_read) {
		return -EBADF;
	}
	pipe_t *pipe = end->pipe;

	if (count == 0) {
		return 0;
	}

	task_t *cur = sched_current();
	uint64_t flags;

	spin_lock_irqsave(&pipe->lock, &flags);

	// Block until data is available or all writers are gone.  Data a
	// splice is writing out (rd_busy) is not there to be read: it is
	// consumed once written.
	while (pipe->used == 0 || pipe->rd_busy) {
		if (!pipe->rd_busy && pipe->writers == 0) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return 0; // EOF - no more writers
		}

		// Non-blocking mode: return EAGAIN immediately
		if ((nonblock || (end->flags & O_NONBLOCK)) &&
		    pipe->rd_busy != PIPE_BUSY_COPY) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EAGAIN;
		}

		// Check for pending signals BEFORE blocking
		if (cur && signal_pending(cur)) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EINTR;
		}

		// Block waiting for data
		if (cur) {
			cur->wait_channel = pipe; // Wait on the pipe
			task_set_blocked(cur);
			spin_unlock_irqrestore(&pipe->lock, flags);
			sched_schedule();
			spin_lock_irqsave(&pipe->lock, &flags);
			// NOTE: Do NOT set cur->state = TASK_READY here!
			// sched_schedule() already set us to TASK_RUNNING on return.
			// Overwriting with TASK_READY causes SMP double-scheduling.
			cur->wait_channel = NULL;

			// Check if we were woken by a signal
			if (signal_pending(cur)) {
				spin_unlock_irqrestore(&pipe->lock, flags);
				return -EINTR;
			}
		} else {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EAGAIN;
		}
	}

	size_t to_read = (count < pipe->used) ? count : pipe->used;
	size_t first = pipe->size - pipe->read_pos;
	if (first > to_read) {
		first = to_read;
	}

	/* The data is this reader's until it says otherwise: copied out with
	 * the lock dropped, and consumed only once it has arrived.  Nothing
	 * moves it meanwhile (pipe_resize() refuses a pipe that is busy), and
	 * writers append behind it. */
	const uint8_t *src = pipe->buffer + pipe->read_pos;
	int err;

	pipe->rd_busy = PIPE_BUSY_COPY;
	spin_unlock_irqrestore(&pipe->lock, flags);

	err = copy_to_user((void *)buf, src, first);
	if (!err && to_read > first)
		err = copy_to_user((void *)(buf + first), pipe->buffer,
				   to_read - first);

	spin_lock_irqsave(&pipe->lock, &flags);
	pipe->rd_busy = 0;
	if (!err) {
		pipe->read_pos = (pipe->read_pos + to_read) % pipe->size;
		pipe->used -= to_read;
	}
	spin_unlock_irqrestore(&pipe->lock, flags);

	// Wake up writers outside the lock, both the ones blocked on the pipe
	// itself and the ones multiplexing with select()/poll() -- those park
	// on the poll layer's channel and nothing here would otherwise release
	// them before its one-tick fallback expired.
	sched_wake_channel(pipe);
	poll_notify_wq(&pipe->poll_wq);

	return err ? -EFAULT : (int64_t)to_read;
}

/* A write of at most this many bytes goes into the pipe whole or not at
 * all, so writers sharing a pipe never interleave inside one message (the
 * PIPE_BUF of <limits.h>; the smallest pipe buffer is one page, so it always
 * fits). */
#define PIPE_ATOMIC_BYTES 4096u

static int64_t pipe_write_from_user(pipe_end_t *end, uint64_t buf,
				    uint64_t count, bool nonblock)
{
	if (!end || !end->pipe || end->is_read) {
		return -EBADF;
	}
	pipe_t *pipe = end->pipe;

	if (count == 0) {
		return 0;
	}

	/* The end's own O_NONBLOCK (open, pipe2, fcntl F_SETFL) as well as the
	 * caller's. */
	if (end->flags & O_NONBLOCK)
		nonblock = true;
	/* Room needed before writing: the whole of an atomic write, else
	 * anything. */
	size_t need = count <= PIPE_ATOMIC_BYTES ? (size_t)count : 1;

	task_t *cur = sched_current();
	uint64_t flags;

	spin_lock_irqsave(&pipe->lock, &flags);

	if (pipe->readers == 0) {
		spin_unlock_irqrestore(&pipe->lock, flags);
		if (cur) {
			sched_signal_task(cur, SIGPIPE);
		}
		return -EPIPE;
	}

	// Block while there is not enough room, waiting for readers to consume
	// data -- or while a splice is filling the space it saw free (wr_busy).
	while (pipe->size - pipe->used < need || pipe->wr_busy) {
		// Re-check readers (may have closed while we waited)
		if (pipe->readers == 0) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			if (cur) {
				sched_signal_task(cur, SIGPIPE);
			}
			return -EPIPE;
		}

		if (nonblock && pipe->wr_busy != PIPE_BUSY_COPY) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EAGAIN;
		}

		// Check for pending signals BEFORE blocking
		if (cur && signal_pending(cur)) {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EINTR;
		}

		// Block waiting for space
		if (cur) {
			cur->wait_channel = pipe;
			task_set_blocked(cur);
			spin_unlock_irqrestore(&pipe->lock, flags);
			sched_schedule();
			spin_lock_irqsave(&pipe->lock, &flags);
			cur->wait_channel = NULL;

			// Check if we were woken by a signal
			if (signal_pending(cur)) {
				spin_unlock_irqrestore(&pipe->lock, flags);
				return -EINTR;
			}
		} else {
			spin_unlock_irqrestore(&pipe->lock, flags);
			return -EAGAIN;
		}
	}

	size_t space = pipe->size - pipe->used;
	size_t to_write = (count < space) ? count : space;
	size_t first = pipe->size - pipe->write_pos;
	if (first > to_write) {
		first = to_write;
	}

	/* As in pipe_read_to_user(): into the space seen free, which is this
	 * writer's meanwhile, with the lock dropped; the readers see it once
	 * it is all there. */
	uint8_t *dst = pipe->buffer + pipe->write_pos;
	int err;

	pipe->wr_busy = PIPE_BUSY_COPY;
	spin_unlock_irqrestore(&pipe->lock, flags);

	err = copy_from_user(dst, (const void *)buf, first);
	if (!err && to_write > first)
		err = copy_from_user(pipe->buffer, (const void *)(buf + first),
				     to_write - first);

	spin_lock_irqsave(&pipe->lock, &flags);
	pipe->wr_busy = 0;
	if (!err) {
		pipe->write_pos = (pipe->write_pos + to_write) % pipe->size;
		pipe->used += to_write;
	}
	WARN_ON(pipe->used >
		pipe->size); /* pipe ring buffer overflow: used > size after write, concurrent write without lock or size miscalculation */

	spin_unlock_irqrestore(&pipe->lock, flags);

	// Wake up any readers blocked on this pipe -- see the note in
	// pipe_read_to_user() for why the poll layer needs telling separately.
	sched_wake_channel(pipe);
	poll_notify_wq(&pipe->poll_wq);

	return err ? -EFAULT : (int64_t)to_write;
}

/* file_may_read()/file_may_write() (vfs.h) spell the access modes out. */
_Static_assert(O_RDONLY == 0 && O_WRONLY == 1 && O_RDWR == 2,
	       "access modes as file_may_read()/file_may_write() assume");

static int64_t read_held(task_t *cur, vfs_file_t *file, uint64_t buf,
			 uint64_t count);
static int64_t write_held(task_t *cur, vfs_file_t *file, uint64_t buf,
			  uint64_t count);

// SYS_READ - read from file descriptor
int64_t sys_read(uint64_t fd, uint64_t buf, uint64_t count)
{
	might_sleep();
	task_t *cur = sched_current();
	BUG_ON(cur == NULL);
	if (!cur)
		return -EFAULT;

	// Security: Validate count to prevent excessive reads and overflow
	if (count == 0)
		return 0;
	if (count > (1024ULL * 1024 * 1024)) {
		return -EINVAL; // Max 1GB per read call
	}

	if (!validate_user_ptr(buf, count)) {
		return -EFAULT;
	}

	/* Demand paging shield: materialise lazy pages (and resolve COW) in
	 * the destination buffer NOW, before any FS/pipe/tty lock is taken —
	 * a page fault needing file I/O inside a lock-holding copy loop
	 * would deadlock.  A read stops before a page the process cannot
	 * reach (PROT_NONE, or nothing mapped): short, or -EFAULT when that
	 * is the first one. */
	{
		uint64_t ok = mm_prefault_user_range(buf, count, 1);

		if (!ok)
			return -EFAULT;
		count = ok;
	}

	/* The console arm is decided by the descriptor being an unredirected
	 * standard one, which means an EMPTY slot -- so it is settled before
	 * any lookup, and a lookup would find nothing to hold anyway. */
	if (task_fd_is_console(cur, fd) && fd == STDIN_FD) {
		tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
		if (tty && tty->fg_pgid == 0) {
			tty->fg_pgid = cur->pgid;
		}
		if (tty && tty->fg_pgid != 0 && tty->fg_pgid != cur->pgid &&
		    (tty->term.c_lflag & ISIG)) {
			sched_signal_task(cur, SIGTTIN);
			return -EIO;
		}
		int nonblock = (cur->console_flags & O_NONBLOCK) ? 1 : 0;
		return tty_read(tty, (void *)buf, (long)count, nonblock);
	}
	/* From here the object is USED, so it is held for as long as that
	 * takes: every arm below can sleep, and a sibling thread closing this
	 * descriptor meanwhile must not be able to destroy what we are using.
	 * The single exit is what keeps the release paired with the hold. */
	{
		vfs_file_t *file = fdget(cur, (int)fd);
		int64_t ret;

		if (!file)
			return -EBADF;
		ret = read_held(cur, file, buf, count);
		fdput(file);
		return ret;
	}
}

/* The body of read(2), with the descriptor's object already held. */
static int64_t read_held(task_t *cur, vfs_file_t *file, uint64_t buf,
			 uint64_t count)
{
	// Check for console dup markers (magic pointers 1, 2, 3).
	// All three reference the same bidirectional /dev/console device,
	// so any of them can be read from (matches Unix dup-of-tty semantics).
	uint64_t marker = (uint64_t)file;
	if (marker >= 1 && marker <= 3) {
		tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
		if (tty && tty->fg_pgid == 0) {
			tty->fg_pgid = cur->pgid;
		}
		if (tty && tty->fg_pgid != 0 && tty->fg_pgid != cur->pgid &&
		    (tty->term.c_lflag & ISIG)) {
			sched_signal_task(cur, SIGTTIN);
			return -EIO;
		}
		int nonblock = (cur->console_flags & O_NONBLOCK) ? 1 : 0;
		return tty_read(tty, (void *)buf, (long)count, nonblock);
	}

	// UNIX socket fd - read via unix_recv
	if (unix_sock_is(file)) {
		return unix_recv((unix_socket_t *)file, (void *)buf,
				 (size_t)count, 0);
	}

	// Network socket fd - read via sock_recv
	if (IS_SOCKET_FD(file)) {
		return sock_recv(SOCKET_FD_IDX(file), (void *)buf,
				 (size_t)count, 0);
	}

	if (pipe_is_end(file)) {
		if (!validate_user_ptr(buf, count)) {
			return -EFAULT;
		}
		return pipe_read_to_user((pipe_end_t *)file, buf, count,
					 false);
	}

	// Respect open flags: read only what was opened for reading
	if (!file_may_read(file)) {
		return -EBADF;
	}

	return vfs_read(file, (void *)buf, (long)count);
}

// SYS_WRITE - write to file descriptor

int64_t sys_write(uint64_t fd, uint64_t buf, uint64_t count)
{
	might_sleep();
	task_t *cur = sched_current();
	BUG_ON(cur == NULL);
	if (!cur)
		return -EFAULT;

	// Security: Validate count to prevent excessive writes and overflow
	if (count == 0)
		return 0;
	if (count > (1024ULL * 1024 * 1024)) {
		return -EINVAL; // Max 1GB per write call
	}

	if (!validate_user_ptr(buf, count)) {
		return -EFAULT;
	}

	/* Demand paging shield: fault-in the SOURCE buffer before FS/pipe/
	 * tty locks are taken (see sys_read).  Read-only touch: no COW.
	 * Only what the process can reach is written (see sys_read). */
	{
		uint64_t ok = mm_prefault_user_range(buf, count, 0);

		if (!ok)
			return -EFAULT;
		count = ok;
	}

	/* As in sys_read: an unredirected standard descriptor is an EMPTY
	 * slot, so this arm is settled without a lookup. */
	if (task_fd_is_console(cur, fd) && fd != STDIN_FD) {
		tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
		if (tty && tty->fg_pgid == 0) {
			tty->fg_pgid = cur->pgid;
		}
		if (tty && tty->fg_pgid != 0 && tty->fg_pgid != cur->pgid &&
		    (tty->term.c_lflag & TOSTOP)) {
			sched_signal_task(cur, SIGTTOU);
			return -EIO;
		}
		return tty_write(tty, (const void *)buf, (long)count);
	}
	/* Held across the dispatch below, for the reason given in sys_read. */
	{
		vfs_file_t *file = fdget(cur, (int)fd);
		int64_t ret;

		if (!file)
			return -EBADF;
		ret = write_held(cur, file, buf, count);
		fdput(file);
		return ret;
	}
}

/* The body of write(2), with the descriptor's object already held. */
static int64_t write_held(task_t *cur, vfs_file_t *file, uint64_t buf,
			  uint64_t count)
{
	// Check for console dup markers (magic pointers 1, 2, 3).
	// All three reference the same bidirectional /dev/console device.
	uint64_t marker = (uint64_t)file;
	if (marker >= 1 && marker <= 3) {
		tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
		if (tty && tty->fg_pgid == 0) {
			tty->fg_pgid = cur->pgid;
		}
		if (tty && tty->fg_pgid != 0 && tty->fg_pgid != cur->pgid &&
		    (tty->term.c_lflag & TOSTOP)) {
			sched_signal_task(cur, SIGTTOU);
			return -EIO;
		}
		return tty_write(tty, (const void *)buf, (long)count);
	}

	// UNIX socket fd - write via unix_send
	if (unix_sock_is(file)) {
		return unix_send((unix_socket_t *)file, (const void *)buf,
				 (size_t)count, 0);
	}

	// Network socket fd - write via sock_send
	if (IS_SOCKET_FD(file)) {
		return sock_send(SOCKET_FD_IDX(file), (const void *)buf,
				 (size_t)count, 0);
	}

	if (pipe_is_end(file)) {
		if (!validate_user_ptr(buf, count)) {
			return -EFAULT;
		}
		return pipe_write_from_user((pipe_end_t *)file, buf, count,
					    false);
	}

	/* Respect open flags: write only what was opened for writing.
	 * O_APPEND says where a write goes, not that one may write -- a
	 * descriptor opened O_RDONLY|O_APPEND was checked for reading only. */
	if (!file_may_write(file)) {
		return -EBADF;
	}

	// Write to filesystem if supported
	long wret = vfs_write(file, (const void *)buf, (long)count);
	if (wret < 0) {
		return wret;
	}
	/* A write by a non-privileged task drops the file's set-user/-group-ID
     * bits, so a set-id program can't outlive a change to its contents.  Root
     * (the whole live system) skips this entirely; for non-root the per-inode
     * clean hint keeps the steady state cheap (no per-write inode read). */
	if (wret > 0 && cur->cred.euid != 0 && !vfs_setid_clean(file))
		strip_setid_file(file);
	return wret;
}

int64_t sys_lseek(uint64_t fd, int64_t offset, uint64_t whence)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	// The console is not seekable.  Tested by slot CONTENT, not by
	// descriptor number: 0/1/2 are routinely redirected onto a regular
	// file, and lseek on that must work (a shell tracks its own read
	// offset on a redirected stdin this way).
	if (task_fd_is_console(cur, fd)) {
		return -ESPIPE;
	}

	vfs_file_t *file = fdget(cur, (int)fd);
	long result;

	if (!file) {
		return -EBADF;
	}

	/* Console dup markers, pipes, sockets and epoll instances are not
	 * seekable -- and must not be handed to vfs_seek, which would take the
	 * marker for a pointer. */
	if (fd_is_special(file)) {
		fdput(file);
		return -ESPIPE;
	}
	if (file_is_path_only(file)) {
		fdput(file);
		return -EBADF;
	}

	/* SEEK_DATA (3) / SEEK_HOLE (4): no filesystem here reports where
	 * its holes are, so a file is all data with one hole at its end --
	 * the answer the interface allows when holes are not tracked. */
	if (whence == 3 || whence == 4) {
		struct kstat st;

		mm_memset(&st, 0, sizeof(st));
		if (vfs_fstat(file, &st) != ST_OK || !S_ISREG(st.st_mode)) {
			fdput(file);
			return -EINVAL;
		}
		if (offset < 0 || offset >= (int64_t)st.st_size) {
			fdput(file);
			return -ENXIO;
		}
		result = vfs_seek(file,
				  whence == 3 ? (long)offset : (long)st.st_size,
				  0 /* SEEK_SET */);
		fdput(file);
		return result < 0 ? -EINVAL : result;
	}

	result = vfs_seek(file, (long)offset, (int)whence);
	fdput(file);

	if (result < 0) {
		return -EINVAL;
	}

	return result;
}

// POSIX writev(2) / readv(2) - scatter/gather I/O implemented as a loop
// over write(2) / read(2).  Per POSIX the implementation is allowed to
// process the iovecs sequentially; the only invariant is partial-write
// semantics on errors mid-stream.  Returns total bytes transferred.
struct k_iovec_compat {
	uint64_t iov_base;
	uint64_t iov_len;
};

/* readv()/writev() on a datagram socket of the local family: ONE datagram
 * across all the buffers, as one sendmsg/recvmsg would (a write per buffer
 * would split it).  1 with the result in *ret when it was one, else 0. */
static int vec_unix_dgram(uint64_t fd, uint64_t iovp, uint64_t iovcnt,
			  int writing, int64_t *ret)
{
	task_t *cur = sched_current();
	vfs_file_t *file;
	unix_socket_t *us;
	struct iovec *kv;

	if (!cur)
		return 0;
	file = fdget(cur, (int)fd);
	if (!file)
		return 0;
	if (!unix_sock_is(file) || !((unix_socket_t *)file)->dgram) {
		fdput(file);
		return 0;
	}
	us = (unix_socket_t *)file;
	kv = (struct iovec *)kalloc(sizeof(*kv) * (iovcnt ? iovcnt : 1));
	if (!kv) {
		fdput(file);
		*ret = -ENOMEM;
		return 1;
	}
	if (iovcnt && copy_from_user(kv, (void *)iovp,
				     sizeof(*kv) * iovcnt) != 0) {
		*ret = -EFAULT;
	} else if (writing) {
		*ret = unix_dgram_send(us, NULL, 0, kv, (int)iovcnt, 0, NULL,
				       0);
	} else {
		struct unix_dgram_rx rx;

		*ret = unix_dgram_recv(us, kv, (int)iovcnt, 0, &rx);
		for (int i = 0; i < rx.nfds; i++)
			fd_release_entry((vfs_file_t *)rx.fds[i]);
		unix_dgram_rx_free(&rx);
	}
	kfree(kv);
	fdput(file);
	return 1;
}

int64_t sys_writev(uint64_t fd, uint64_t iovp, uint64_t iovcnt)
{
	if (iovcnt > 1024)
		return -EINVAL;
	if (!iovp)
		return -EFAULT;
	if (!validate_user_ptr(iovp, iovcnt * sizeof(struct k_iovec_compat)))
		return -EFAULT;
	{
		int64_t r;

		if (vec_unix_dgram(fd, iovp, iovcnt, 1, &r))
			return r;
	}
	int64_t total = 0;
	for (uint64_t i = 0; i < iovcnt; i++) {
		struct k_iovec_compat iov;
		if (copy_from_user(&iov, (void *)(iovp + i * sizeof(iov)),
				   sizeof(iov)) != 0)
			return total ? total : -EFAULT;
		if (iov.iov_len == 0)
			continue;
		int64_t r = sys_write(fd, iov.iov_base, iov.iov_len);
		if (r < 0)
			return total ? total : r;
		total += r;
		if ((uint64_t)r < iov.iov_len)
			break; // short write
	}
	return total;
}

int64_t sys_readv(uint64_t fd, uint64_t iovp, uint64_t iovcnt)
{
	if (iovcnt > 1024)
		return -EINVAL;
	if (!iovp)
		return -EFAULT;
	if (!validate_user_ptr(iovp, iovcnt * sizeof(struct k_iovec_compat)))
		return -EFAULT;
	{
		int64_t r;

		if (vec_unix_dgram(fd, iovp, iovcnt, 0, &r))
			return r;
	}
	int64_t total = 0;
	for (uint64_t i = 0; i < iovcnt; i++) {
		struct k_iovec_compat iov;
		if (copy_from_user(&iov, (void *)(iovp + i * sizeof(iov)),
				   sizeof(iov)) != 0)
			return total ? total : -EFAULT;
		if (iov.iov_len == 0)
			continue;
		int64_t r = sys_read(fd, iov.iov_base, iov.iov_len);
		if (r < 0)
			return total ? total : r;
		total += r;
		if (r == 0)
			break; // EOF
		if ((uint64_t)r < iov.iov_len)
			break; // short read
	}
	return total;
}

/* pread(2) / pwrite(2): read or write at an explicit offset without moving
 * the descriptor's position.  Only a plain file has a position to leave
 * alone; every other kind is ESPIPE, as POSIX says.
 *
 * Both go to the filesystem's positioned operation (vfs_pread/vfs_pwrite),
 * which keeps the offset local to the call: a read(), write() or lseek() on
 * the same description at the same time neither sees nor moves it.  A
 * filesystem without one gets a seek/transfer/seek-back sequence made atomic
 * against the other users of that position on the same handle -- the
 * demand-paging page-in -- by the handle's pagein flag. */
static int64_t prw_common(uint64_t fd, uint64_t buf, uint64_t count,
			  int64_t offset, int write)
{
	task_t *cur = sched_current();
	vfs_file_t *file;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	if (offset < 0)
		return -EINVAL;
	if (count == 0)
		return 0;
	if (!validate_user_ptr(buf, count))
		return -EFAULT;
	file = fdget(cur, (int)fd);
	if (!file)
		return -EBADF;
	/* Devices have no position to read at -- except block devices, which
	 * are addressed by byte offset like a file (vfs_pread's seek-and-read
	 * path serves them), and shared memory objects, which are files. */
	if (fd_is_special(file) ||
	    (devfs_is_devfile(file) && !devfs_file_is_blk(file) &&
	     !devfs_shm_object(file))) {
		fdput(file);
		return -ESPIPE;
	}
	if (write ? !file_may_write(file) : !file_may_read(file)) {
		fdput(file);
		return -EBADF;
	}
	/* Demand paging shield, as in sys_read/sys_write: the buffer's pages
	 * present (and, for a read, writable) before the filesystem takes any
	 * lock -- see mm_prefault_user_range.  No further than the process
	 * can reach (see sys_read). */
	{
		uint64_t ok = mm_prefault_user_range(buf, count, !write);

		if (!ok) {
			fdput(file);
			return -EFAULT;
		}
		count = ok;
	}

	/* A block device node reads and writes at the offset directly, many
	 * threads at once on one descriptor (the seek-and-transfer sequence
	 * below would serialise them on the handle). */
	if (devfs_file_is_blk(file)) {
		const struct device_ops *ops = device_file_ops(file);

		if (ops && (write ? ops->pwrite != NULL : ops->pread != NULL)) {
			ret = write ? ops->pwrite(file, (const void *)buf,
						  (long)count, (long)offset) :
				      ops->pread(file, (void *)buf, (long)count,
						 (long)offset);
			fdput(file);
			return ret;
		}
	}

	if (devfs_shm_object(file)) {
		ret = devfs_shm_rw(file, (void *)buf, (long)count,
				   (uint64_t)offset, write);
		fdput(file);
		return ret;
	}

	if (!write) {
		/* A positional read is exactly what vfs_pread() is: it uses
		 * the filesystem's own positioned read where there is one and
		 * only falls back to the seek/read/seek-back dance -- under
		 * this handle's flag -- where there is not.  pread(2) is
		 * defined not to disturb the position, so it should not be
		 * open-coding a way to disturb it and put it back. */
		ret = vfs_pread(file, (void *)buf, (long)count, (long)offset);
		fdput(file);
		return ret;
	}

	ret = vfs_pwrite(file, (const void *)buf, (long)count, (long)offset);
	fdput(file);
	return ret;
}

int64_t sys_pread64(uint64_t fd, uint64_t buf, uint64_t count, uint64_t offset)
{
	return prw_common(fd, buf, count, (int64_t)offset, 0);
}

int64_t sys_pwrite64(uint64_t fd, uint64_t buf, uint64_t count,
		     uint64_t offset)
{
	return prw_common(fd, buf, count, (int64_t)offset, 1);
}

/* preadv2(2) / pwritev2(2): vectored I/O at an offset (-1: at and
 * advancing the file position, as readv/writev) with per-call RWF_*
 * flags, as the established interface defines them:
 *   RWF_HIPRI     polled completion (block nodes on a poll queue; a hint
 *                 elsewhere)
 *   RWF_DSYNC/SYNC the write is durable when the call returns (FUA on a
 *                 block node, fsync of the file otherwise)
 *   RWF_NOWAIT    never wait for the device's queue (block nodes; other
 *                 files cannot promise it: -EOPNOTSUPP)
 *   RWF_APPEND    write at the end of the file; RWF_NOAPPEND overrides an
 *                 O_APPEND descriptor for this call
 *   RWF_ATOMIC    the write is one untorn unit (block nodes with atomic
 *                 write support: the device's limits, -EINVAL otherwise)
 *   RWF_DONTCACHE uncached buffered I/O (block nodes are uncached)
 * Any other flag: -EOPNOTSUPP. */
static int64_t prwv2_common(uint64_t fd, uint64_t iovp, uint64_t iovcnt,
			    int64_t offset, uint32_t flags, int write)
{
	task_t *cur = sched_current();
	struct blk_uvec *kiov;
	vfs_file_t *file;
	int64_t ret = 0;
	int blk;

	if (!cur)
		return -EFAULT;
	if (flags & ~BLK_RWF_SUPPORTED)
		return -EOPNOTSUPP;
	if (iovcnt > 1024)
		return -EINVAL;
	if (offset < -1)
		return -EINVAL;
	if ((flags & BLK_RWF_ATOMIC) && !write)
		return -EOPNOTSUPP;
	if (iovcnt == 0)
		return 0;
	if (!iovp || !validate_user_ptr(iovp, iovcnt *
						 sizeof(struct k_iovec_compat)))
		return -EFAULT;
	kiov = (struct blk_uvec *)kcalloc(iovcnt, sizeof(*kiov));
	if (!kiov)
		return -ENOMEM;
	for (uint64_t i = 0; i < iovcnt; i++) {
		struct k_iovec_compat iov;

		if (copy_from_user(&iov, (void *)(iovp + i * sizeof(iov)),
				   sizeof(iov)) != 0) {
			kfree(kiov);
			return -EFAULT;
		}
		if ((int64_t)iov.iov_len < 0) {
			kfree(kiov);
			return -EINVAL;
		}
		if (iov.iov_len && !validate_user_ptr(iov.iov_base, iov.iov_len)) {
			kfree(kiov);
			return -EFAULT;
		}
		kiov[i].base = (void *)iov.iov_base;
		kiov[i].len = iov.iov_len;
	}

	file = fdget(cur, (int)fd);
	if (!file) {
		kfree(kiov);
		return -EBADF;
	}
	blk = !fd_is_special(file) && devfs_is_devfile(file) &&
	      devfs_file_is_blk(file);
	if (blk) {
		if (write ? !file_may_write(file) : !file_may_read(file)) {
			ret = -EBADF;
		} else {
			ret = 0;
			/* Every buffer whole, and every byte of it one the
			 * process can reach: one transfer covers them all. */
			for (uint64_t i = 0; i < iovcnt; i++)
				if (kiov[i].len &&
				    mm_prefault_user_range(
					    (uint64_t)kiov[i].base,
					    kiov[i].len, !write) != kiov[i].len)
					ret = -EFAULT;
			if (ret == 0)
				ret = blkdev_file_rwv(file, kiov, (int)iovcnt,
						      offset, write, flags);
		}
		fdput(file);
		kfree(kiov);
		return ret;
	}
	fdput(file);
	/* Not a block node: no atomic writes, no non-blocking promise, no
	 * uncached mode here. */
	if (flags & (BLK_RWF_ATOMIC | BLK_RWF_NOWAIT | BLK_RWF_DONTCACHE)) {
		kfree(kiov);
		return -EOPNOTSUPP;
	}
	if (write && (flags & BLK_RWF_APPEND) && !(flags & BLK_RWF_NOAPPEND)) {
		/* At the end, whatever the offset says (and the position
		 * moves only for offset -1). */
		int64_t end = sys_lseek(fd, 0, 2 /* SEEK_END */);

		if (end < 0) {
			kfree(kiov);
			return end;
		}
		if (offset != -1)
			offset = end;
	}
	for (uint64_t i = 0; i < iovcnt; i++) {
		int64_t r;

		if (!kiov[i].len)
			continue;
		if (offset == -1)
			r = write ? sys_write(fd, (uint64_t)kiov[i].base,
					      kiov[i].len) :
				    sys_read(fd, (uint64_t)kiov[i].base,
					     kiov[i].len);
		else
			r = prw_common(fd, (uint64_t)kiov[i].base, kiov[i].len,
				       offset + ret, write);
		if (r < 0) {
			if (!ret)
				ret = r;
			break;
		}
		ret += r;
		if (r == 0 || (uint64_t)r < kiov[i].len)
			break;
	}
	kfree(kiov);
	if (write && ret > 0 && (flags & (BLK_RWF_DSYNC | BLK_RWF_SYNC))) {
		int64_t s = sys_fsync(fd);

		if (s < 0)
			return s;
	}
	return ret;
}

int64_t sys_preadv2(uint64_t fd, uint64_t iovp, uint64_t iovcnt,
		    uint64_t offset, uint64_t flags)
{
	return prwv2_common(fd, iovp, iovcnt, (int64_t)offset, (uint32_t)flags,
			    0);
}

int64_t sys_pwritev2(uint64_t fd, uint64_t iovp, uint64_t iovcnt,
		     uint64_t offset, uint64_t flags)
{
	if (flags >> 32)
		return -EOPNOTSUPP;
	return prwv2_common(fd, iovp, iovcnt, (int64_t)offset, (uint32_t)flags,
			    1);
}

/* fallocate(2): reserve space.  The filesystems here have no preallocation
 * of their own, so mode 0 that extends the file is a truncate up (the
 * blocks are then allocated on the first write, which is what the caller
 * can observe anyway) and everything else is unsupported. */
int64_t sys_fallocate(uint64_t fd, uint64_t mode, uint64_t offset,
		      uint64_t len)
{
	task_t *cur = sched_current();
	vfs_file_t *file;
	struct kstat st;
	int64_t ret = 0;

	if (!cur)
		return -EFAULT;
	if ((int64_t)offset < 0 || (int64_t)len <= 0)
		return -EINVAL;
	if (mode & ~1ULL /* FALLOC_FL_KEEP_SIZE */)
		return -EOPNOTSUPP;
	file = fdget(cur, (int)fd);
	if (!file)
		return -EBADF;
	if (fd_is_special(file) || devfs_is_devfile(file)) {
		fdput(file);
		return -ENODEV;
	}
	if (!file_may_write(file)) {
		fdput(file);
		return -EBADF;
	}
	if (mode == 0 && vfs_fstat(file, &st) == 0 &&
	    offset + len > st.st_size) {
		int r = vfs_truncate(file, (unsigned long)(offset + len));
		if (r != ST_OK)
			ret = -EIO;
	}
	fdput(file);
	return ret;
}

/* copy_file_range(2): copy up to `len' bytes from one regular file to
 * another inside the kernel, through the filesystems' positioned read and
 * write (and so through the page cache).
 *
 * A NULL offset pointer means the descriptor's own position: the copy starts
 * there and the position moves by what was copied.  A given one is read,
 * used and advanced by what was copied, and the descriptor's position is
 * left alone.  Errors, in the order the conventional interface checks them:
 * flags other than 0, a negative offset -> EINVAL; a descriptor not open
 * for reading (in) or for writing or open for appending (out) -> EBADF;
 * either a directory -> EISDIR; either not a regular file -> EINVAL; the two
 * on different filesystem instances -> EXDEV; a range past the largest
 * offset -> EOVERFLOW; overlapping ranges of one file -> EINVAL.  A short
 * copy (end of the input, a full disk after some data) returns the count
 * copied; 0 at the end of the input. */
#define CFR_CHUNK (64u * 1024u)
#define CFR_MAX_LEN (1024LL * 1024 * 1024)

/* A negative from a filesystem's read or write as an errno. */
static int64_t cfr_errno(long r)
{
	return r == ST_INVALID ? -EINVAL : (int64_t)r;
}

static int64_t cfr_get_off(uint64_t uptr, int64_t *off)
{
	if (!validate_user_ptr(uptr, sizeof(int64_t)) ||
	    copy_from_user(off, (const void *)uptr, sizeof(int64_t)) != 0)
		return -EFAULT;
	return *off < 0 ? -EINVAL : 0;
}

int64_t sys_copy_file_range(uint64_t fd_in, uint64_t off_in_ptr,
			    uint64_t fd_out, uint64_t off_out_ptr,
			    uint64_t len, uint64_t flags)
{
	might_sleep();
	task_t *cur = sched_current();
	vfs_file_t *in = NULL, *out = NULL;
	struct kstat sin, sout;
	int64_t pos_in = 0, pos_out = 0, ret;
	int64_t copied = 0;
	void *kbuf = NULL;

	if (!cur)
		return -EFAULT;
	if (flags != 0)
		return -EINVAL;
	if (off_in_ptr && (ret = cfr_get_off(off_in_ptr, &pos_in)) != 0)
		return ret;
	if (off_out_ptr && (ret = cfr_get_off(off_out_ptr, &pos_out)) != 0)
		return ret;
	in = fdget(cur, (int)fd_in);
	out = fdget(cur, (int)fd_out);
	if (!in || !out) {
		ret = -EBADF;
		goto done;
	}
	if (fd_is_special(in) || fd_is_special(out) || devfs_is_devfile(in) ||
	    devfs_is_devfile(out)) {
		/* Readable/writable is still EBADF before "not a file". */
		ret = -EINVAL;
		if (!fd_is_special(in) && !file_may_read(in))
			ret = -EBADF;
		if (!fd_is_special(out) &&
		    (!file_may_write(out) || (out->flags & O_APPEND)))
			ret = -EBADF;
		goto done;
	}
	if (!file_may_read(in) || !file_may_write(out) ||
	    (out->flags & O_APPEND)) {
		ret = -EBADF;
		goto done;
	}
	mm_memset(&sin, 0, sizeof(sin));
	mm_memset(&sout, 0, sizeof(sout));
	if (vfs_fstat(in, &sin) != ST_OK || vfs_fstat(out, &sout) != ST_OK) {
		ret = -EINVAL;
		goto done;
	}
	if (S_ISDIR(sin.st_mode) || S_ISDIR(sout.st_mode)) {
		ret = -EISDIR;
		goto done;
	}
	if (!S_ISREG(sin.st_mode) || !S_ISREG(sout.st_mode)) {
		ret = -EINVAL;
		goto done;
	}
	if (sin.st_dev != sout.st_dev) {
		ret = -EXDEV;
		goto done;
	}
	if (!off_in_ptr) {
		pos_in = vfs_seek(in, 0, 1 /* SEEK_CUR */);
		if (pos_in < 0) {
			ret = -EINVAL;
			goto done;
		}
	}
	if (!off_out_ptr) {
		pos_out = vfs_seek(out, 0, 1 /* SEEK_CUR */);
		if (pos_out < 0) {
			ret = -EINVAL;
			goto done;
		}
	}
	if (len > (uint64_t)CFR_MAX_LEN)
		len = (uint64_t)CFR_MAX_LEN;
	if ((uint64_t)pos_in > 0x7fffffffffffffffULL - len ||
	    (uint64_t)pos_out > 0x7fffffffffffffffULL - len) {
		ret = -EOVERFLOW;
		goto done;
	}
	if (sin.st_ino == sout.st_ino && len &&
	    pos_in < pos_out + (int64_t)len && pos_out < pos_in + (int64_t)len) {
		ret = -EINVAL;
		goto done;
	}
	if (len == 0) {
		ret = 0;
		goto done;
	}
	kbuf = kalloc(len < CFR_CHUNK ? (size_t)len : CFR_CHUNK);
	if (!kbuf) {
		ret = -ENOMEM;
		goto done;
	}
	ret = 0;
	while ((uint64_t)copied < len) {
		long want = (long)(len - (uint64_t)copied);
		long got, put = 0;

		if (want > (long)CFR_CHUNK)
			want = (long)CFR_CHUNK;
		/* A long copy gives way to a signal once it has made
		 * progress; the caller sees a short count. */
		if (copied && signal_pending(cur))
			break;
		got = vfs_pread(in, kbuf, want, (long)(pos_in + copied));
		if (got < 0) {
			ret = cfr_errno(got);
			break;
		}
		if (got == 0)
			break; /* end of the input */
		while (put < got) {
			long w = vfs_pwrite(out, (const char *)kbuf + put,
					    got - put,
					    (long)(pos_out + copied + put));
			if (w <= 0) {
				ret = w < 0 ? cfr_errno(w) : -EIO;
				break;
			}
			put += w;
		}
		copied += put;
		if (put < got)
			break;
	}
	/* What was copied is reported even when the rest failed. */
	if (copied > 0) {
		ret = copied;
		if (cur->cred.euid != 0 && !vfs_setid_clean(out))
			strip_setid_file(out);
	}
	if (ret < 0)
		goto done;
	if (off_in_ptr) {
		int64_t v = pos_in + copied;

		if (copy_to_user((void *)off_in_ptr, &v, sizeof(v)) != 0)
			ret = -EFAULT;
	} else if (copied) {
		vfs_seek(in, (long)(pos_in + copied), 0 /* SEEK_SET */);
	}
	if (off_out_ptr) {
		int64_t v = pos_out + copied;

		if (copy_to_user((void *)off_out_ptr, &v, sizeof(v)) != 0)
			ret = -EFAULT;
	} else if (copied) {
		vfs_seek(out, (long)(pos_out + copied), 0 /* SEEK_SET */);
	}
done:
	kfree(kbuf);
	if (in)
		fdput(in);
	if (out)
		fdput(out);
	return ret;
}

/* ===================================================================
 * splice(2), tee(2), vmsplice(2): moving data through pipes.
 *
 * pipe -> pipe and tee() copy ring to ring with both pipes locked (lower
 * address first).  Between a pipe and a file or a socket the other side's
 * I/O can sleep, so it runs with the pipe unlocked: going out, the data at
 * the head is copied into a bounce buffer and marked rd_busy, written, and
 * only what was written is then consumed; coming in, the free space is
 * marked wr_busy, the data read into the bounce buffer, and appended.  No
 * other reader or writer can disturb either side meanwhile, and nothing
 * that failed to be written is lost.
 * =================================================================== */

#define SPLICE_F_MOVE 1u
#define SPLICE_F_NONBLOCK 2u
#define SPLICE_F_MORE 4u
#define SPLICE_F_GIFT 8u
#define SPLICE_F_ALL                                                    \
	(SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE | SPLICE_F_GIFT)
#define SPLICE_CHUNK (64u * 1024u)
#define SPLICE_MAX_LEN (1024ULL * 1024 * 1024)

static void pipe_wake(pipe_t *p)
{
	sched_wake_channel(p);
	poll_notify_wq(&p->poll_wq);
}

/* Copy n bytes starting `skip' bytes past the head, without consuming. */
static void pipe_ring_peek(pipe_t *p, size_t skip, void *dst, size_t n)
{
	size_t pos = (p->read_pos + skip) % p->size;
	size_t first = p->size - pos;

	if (first > n)
		first = n;
	mm_memcpy(dst, p->buffer + pos, first);
	if (n > first)
		mm_memcpy((uint8_t *)dst + first, p->buffer, n - first);
}

/* Append n bytes; the caller has checked there is room. */
static void pipe_ring_push(pipe_t *p, const void *src, size_t n)
{
	size_t first = p->size - p->write_pos;

	if (first > n)
		first = n;
	mm_memcpy(p->buffer + p->write_pos, src, first);
	if (n > first)
		mm_memcpy(p->buffer, (const uint8_t *)src + first, n - first);
	p->write_pos = (p->write_pos + n) % p->size;
	p->used += n;
	WARN_ON(p->used > p->size); /* splice appended past the free space */
}

static void pipe_ring_drop(pipe_t *p, size_t n)
{
	p->read_pos = (p->read_pos + n) % p->size;
	p->used -= n;
}

/* Copy n bytes from in's head (not consumed) onto the end of out. */
static void pipe_ring_copy(pipe_t *in, pipe_t *out, size_t n)
{
	size_t done = 0;

	while (done < n) {
		size_t ipos = (in->read_pos + done) % in->size;
		size_t seg = n - done;

		if (seg > in->size - ipos)
			seg = in->size - ipos;
		if (seg > out->size - out->write_pos)
			seg = out->size - out->write_pos;
		mm_memcpy(out->buffer + out->write_pos, in->buffer + ipos, seg);
		out->write_pos = (out->write_pos + seg) % out->size;
		out->used += seg;
		done += seg;
	}
}

/* Both pipes locked, lower address first; unlocked in reverse. */
static void pipe2_lock(pipe_t *a, pipe_t *b, uint64_t *fa, uint64_t *fb)
{
	if (a < b) {
		spin_lock_irqsave(&a->lock, fa);
		spin_lock_irqsave(&b->lock, fb);
	} else {
		spin_lock_irqsave(&b->lock, fb);
		spin_lock_irqsave(&a->lock, fa);
	}
}

static void pipe2_unlock(pipe_t *a, pipe_t *b, uint64_t fa, uint64_t fb)
{
	if (a < b) {
		spin_unlock_irqrestore(&b->lock, fb);
		spin_unlock_irqrestore(&a->lock, fa);
	} else {
		spin_unlock_irqrestore(&a->lock, fa);
		spin_unlock_irqrestore(&b->lock, fb);
	}
}

/* Park on `chan'.  Called with the lock(s) held and the task marked; the
 * caller drops the locks between this and sched_schedule(). */
static void splice_prepare_wait(task_t *cur, pipe_t *chan)
{
	cur->wait_channel = chan;
	task_set_blocked(cur);
}

static int64_t splice_get_off(uint64_t uptr, int64_t *off)
{
	if (!validate_user_ptr(uptr, sizeof(int64_t)) ||
	    copy_from_user(off, (const void *)uptr, sizeof(int64_t)) != 0)
		return -EFAULT;
	return *off < 0 ? -EINVAL : 0;
}

/* pipe -> pipe, and tee() (consume = false). */
static int64_t splice_pipe_pipe(task_t *cur, pipe_end_t *ie, pipe_end_t *oe,
				uint64_t len, bool nonblock, bool consume)
{
	pipe_t *in = ie->pipe, *out = oe->pipe;
	uint64_t fi, fo;
	size_t n;

	if (in == out)
		return -EINVAL;
	nonblock = nonblock || (ie->flags & O_NONBLOCK) ||
		   (oe->flags & O_NONBLOCK);
	pipe2_lock(in, out, &fi, &fo);
	for (;;) {
		pipe_t *wait_on;

		if (out->readers == 0) {
			pipe2_unlock(in, out, fi, fo);
			sched_signal_task(cur, SIGPIPE);
			return -EPIPE;
		}
		if (in->used == 0 || (consume && in->rd_busy)) {
			if (!in->rd_busy && in->writers == 0) {
				pipe2_unlock(in, out, fi, fo);
				return 0;
			}
			wait_on = in;
		} else if (out->used == out->size || out->wr_busy) {
			wait_on = out;
		} else {
			break;
		}
		if (nonblock) {
			pipe2_unlock(in, out, fi, fo);
			return -EAGAIN;
		}
		if (signal_pending(cur)) {
			pipe2_unlock(in, out, fi, fo);
			return -EINTR;
		}
		splice_prepare_wait(cur, wait_on);
		pipe2_unlock(in, out, fi, fo);
		sched_schedule();
		cur->wait_channel = NULL;
		if (signal_pending(cur))
			return -EINTR;
		pipe2_lock(in, out, &fi, &fo);
	}
	n = in->used;
	if (n > out->size - out->used)
		n = out->size - out->used;
	if ((uint64_t)n > len)
		n = (size_t)len;
	pipe_ring_copy(in, out, n);
	if (consume)
		pipe_ring_drop(in, n);
	pipe2_unlock(in, out, fi, fo);
	if (consume)
		pipe_wake(in);
	pipe_wake(out);
	return (int64_t)n;
}

/* What a splice can do with the end that is not a pipe. */
enum { SPLICE_FILE, SPLICE_SOCKET };

static int64_t splice_other_kind(vfs_file_t *f, bool writing)
{
	struct kstat st;

	if (IS_SOCKET_FD(f))
		return SPLICE_SOCKET;
	if (fd_is_special(f) || devfs_is_devfile(f))
		return -EINVAL;
	if (writing ? !file_may_write(f) : !file_may_read(f))
		return -EBADF;
	mm_memset(&st, 0, sizeof(st));
	if (vfs_fstat(f, &st) != ST_OK || !S_ISREG(st.st_mode))
		return -EINVAL;
	return SPLICE_FILE;
}

/* A negative from a filesystem's read or write as an errno. */
static int64_t splice_errno(long r)
{
	return r == ST_INVALID ? -EINVAL : (int64_t)r;
}

/* pipe -> file or socket. */
static int64_t splice_from_pipe(task_t *cur, pipe_end_t *ie, vfs_file_t *out,
				uint64_t off_ptr, uint64_t len, bool nonblock)
{
	pipe_t *p = ie->pipe;
	int64_t kind, pos = 0, ret;
	uint64_t fl;
	size_t n, put = 0;
	void *kbuf;

	kind = splice_other_kind(out, true);
	if (kind < 0)
		return kind;
	if (off_ptr) {
		if (kind == SPLICE_SOCKET)
			return -ESPIPE;
		if (out->flags & O_APPEND)
			return -EINVAL;
		ret = splice_get_off(off_ptr, &pos);
		if (ret)
			return ret;
	}
	nonblock = nonblock || (ie->flags & O_NONBLOCK);
	kbuf = kalloc(len < SPLICE_CHUNK ? (size_t)len : SPLICE_CHUNK);
	if (!kbuf)
		return -ENOMEM;

	spin_lock_irqsave(&p->lock, &fl);
	while (p->used == 0 || p->rd_busy) {
		if (!p->rd_busy && p->writers == 0) {
			spin_unlock_irqrestore(&p->lock, fl);
			ret = 0;
			goto out;
		}
		if (nonblock || signal_pending(cur)) {
			spin_unlock_irqrestore(&p->lock, fl);
			ret = nonblock ? -EAGAIN : -EINTR;
			goto out;
		}
		splice_prepare_wait(cur, p);
		spin_unlock_irqrestore(&p->lock, fl);
		sched_schedule();
		cur->wait_channel = NULL;
		if (signal_pending(cur)) {
			ret = -EINTR;
			goto out;
		}
		spin_lock_irqsave(&p->lock, &fl);
	}
	n = p->used;
	if (n > SPLICE_CHUNK)
		n = SPLICE_CHUNK;
	if ((uint64_t)n > len)
		n = (size_t)len;
	pipe_ring_peek(p, 0, kbuf, n);
	p->rd_busy = PIPE_BUSY_SPLICE;
	spin_unlock_irqrestore(&p->lock, fl);

	ret = 0;
	while (put < n) {
		long w;

		if (kind == SPLICE_SOCKET)
			w = sock_send(SOCKET_FD_IDX(out), (uint8_t *)kbuf + put,
				      n - put, 0);
		else if (off_ptr)
			w = vfs_pwrite(out, (uint8_t *)kbuf + put,
				       (long)(n - put), (long)(pos + put));
		else
			w = vfs_write(out, (uint8_t *)kbuf + put,
				      (long)(n - put));
		if (w <= 0) {
			ret = w < 0 ? splice_errno(w) : -EIO;
			break;
		}
		put += (size_t)w;
	}

	spin_lock_irqsave(&p->lock, &fl);
	pipe_ring_drop(p, put);
	p->rd_busy = 0;
	spin_unlock_irqrestore(&p->lock, fl);
	pipe_wake(p);

	if (put > 0) {
		ret = (int64_t)put;
		if (kind == SPLICE_FILE && cur->cred.euid != 0 &&
		    !vfs_setid_clean(out))
			strip_setid_file(out);
		if (off_ptr) {
			int64_t v = pos + (int64_t)put;

			if (copy_to_user((void *)off_ptr, &v, sizeof(v)) != 0)
				ret = -EFAULT;
		}
	}
out:
	kfree(kbuf);
	return ret;
}

/* file or socket -> pipe. */
static int64_t splice_to_pipe(task_t *cur, vfs_file_t *in, uint64_t off_ptr,
			      pipe_end_t *oe, uint64_t len, bool nonblock)
{
	pipe_t *p = oe->pipe;
	int64_t kind, pos = 0, ret;
	uint64_t fl;
	size_t n;
	long got;
	void *kbuf;

	kind = splice_other_kind(in, false);
	if (kind < 0)
		return kind;
	if (off_ptr) {
		if (kind == SPLICE_SOCKET)
			return -ESPIPE;
		ret = splice_get_off(off_ptr, &pos);
		if (ret)
			return ret;
	}
	nonblock = nonblock || (oe->flags & O_NONBLOCK);
	kbuf = kalloc(len < SPLICE_CHUNK ? (size_t)len : SPLICE_CHUNK);
	if (!kbuf)
		return -ENOMEM;

	spin_lock_irqsave(&p->lock, &fl);
	for (;;) {
		if (p->readers == 0) {
			spin_unlock_irqrestore(&p->lock, fl);
			sched_signal_task(cur, SIGPIPE);
			ret = -EPIPE;
			goto out;
		}
		if (p->used < p->size && !p->wr_busy)
			break;
		if (nonblock || signal_pending(cur)) {
			spin_unlock_irqrestore(&p->lock, fl);
			ret = nonblock ? -EAGAIN : -EINTR;
			goto out;
		}
		splice_prepare_wait(cur, p);
		spin_unlock_irqrestore(&p->lock, fl);
		sched_schedule();
		cur->wait_channel = NULL;
		if (signal_pending(cur)) {
			ret = -EINTR;
			goto out;
		}
		spin_lock_irqsave(&p->lock, &fl);
	}
	n = p->size - p->used;
	if (n > SPLICE_CHUNK)
		n = SPLICE_CHUNK;
	if ((uint64_t)n > len)
		n = (size_t)len;
	p->wr_busy = PIPE_BUSY_SPLICE;
	spin_unlock_irqrestore(&p->lock, fl);

	if (kind == SPLICE_SOCKET)
		got = sock_recv(SOCKET_FD_IDX(in), kbuf, n, 0);
	else if (off_ptr)
		got = vfs_pread(in, kbuf, (long)n, (long)pos);
	else
		got = vfs_read(in, kbuf, (long)n);

	/* Only readers ran meanwhile, so the space is still there. */
	spin_lock_irqsave(&p->lock, &fl);
	if (got > 0)
		pipe_ring_push(p, kbuf, (size_t)got);
	p->wr_busy = 0;
	spin_unlock_irqrestore(&p->lock, fl);
	pipe_wake(p);

	ret = got < 0 ? splice_errno(got) : (int64_t)got;
	if (got > 0 && off_ptr) {
		int64_t v = pos + got;

		if (copy_to_user((void *)off_ptr, &v, sizeof(v)) != 0)
			ret = -EFAULT;
	}
out:
	kfree(kbuf);
	return ret;
}

int64_t sys_splice(uint64_t fd_in, uint64_t off_in_ptr, uint64_t fd_out,
		   uint64_t off_out_ptr, uint64_t len, uint64_t flags)
{
	might_sleep();
	task_t *cur = sched_current();
	vfs_file_t *in = NULL, *out = NULL;
	bool in_pipe, out_pipe, nonblock;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	if (flags & ~(uint64_t)SPLICE_F_ALL)
		return -EINVAL;
	nonblock = (flags & SPLICE_F_NONBLOCK) != 0;
	in = fdget(cur, (int)fd_in);
	out = fdget(cur, (int)fd_out);
	if (!in || !out) {
		ret = -EBADF;
		goto done;
	}
	in_pipe = pipe_is_end(in);
	out_pipe = pipe_is_end(out);
	if ((in_pipe && !((pipe_end_t *)in)->is_read) ||
	    (out_pipe && ((pipe_end_t *)out)->is_read)) {
		ret = -EBADF;
		goto done;
	}
	if (!in_pipe && !out_pipe) {
		ret = -EINVAL;
		goto done;
	}
	if ((in_pipe && off_in_ptr) || (out_pipe && off_out_ptr)) {
		ret = -ESPIPE;
		goto done;
	}
	if (len == 0) {
		ret = 0;
		goto done;
	}
	if (len > SPLICE_MAX_LEN)
		len = SPLICE_MAX_LEN;
	if (in_pipe && out_pipe)
		ret = splice_pipe_pipe(cur, (pipe_end_t *)in,
				       (pipe_end_t *)out, len, nonblock, true);
	else if (in_pipe)
		ret = splice_from_pipe(cur, (pipe_end_t *)in, out,
				       off_out_ptr, len, nonblock);
	else
		ret = splice_to_pipe(cur, in, off_in_ptr, (pipe_end_t *)out,
				     len, nonblock);
done:
	if (in)
		fdput(in);
	if (out)
		fdput(out);
	return ret;
}

int64_t sys_tee(uint64_t fd_in, uint64_t fd_out, uint64_t len, uint64_t flags)
{
	might_sleep();
	task_t *cur = sched_current();
	vfs_file_t *in = NULL, *out = NULL;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	if (flags & ~(uint64_t)SPLICE_F_ALL)
		return -EINVAL;
	in = fdget(cur, (int)fd_in);
	out = fdget(cur, (int)fd_out);
	if (!in || !out) {
		ret = -EBADF;
		goto done;
	}
	if (!pipe_is_end(in) || !pipe_is_end(out)) {
		ret = -EINVAL;
		goto done;
	}
	if (!((pipe_end_t *)in)->is_read || ((pipe_end_t *)out)->is_read) {
		ret = -EBADF;
		goto done;
	}
	if (len == 0) {
		ret = 0;
		goto done;
	}
	if (len > SPLICE_MAX_LEN)
		len = SPLICE_MAX_LEN;
	ret = splice_pipe_pipe(cur, (pipe_end_t *)in, (pipe_end_t *)out, len,
			       (flags & SPLICE_F_NONBLOCK) != 0, false);
done:
	if (in)
		fdput(in);
	if (out)
		fdput(out);
	return ret;
}

/* User memory into a pipe (its write end) or out of one (its read end).
 * The data is copied; nothing is mapped. */
int64_t sys_vmsplice(uint64_t fd, uint64_t iov_ptr, uint64_t nr_segs,
		     uint64_t flags)
{
	might_sleep();
	task_t *cur = sched_current();
	vfs_file_t *file;
	pipe_end_t *end;
	bool nonblock;
	int64_t total = 0, ret = 0;

	if (!cur)
		return -EFAULT;
	if (flags & ~(uint64_t)SPLICE_F_ALL)
		return -EINVAL;
	if (nr_segs > 1024)
		return -EINVAL;
	if (nr_segs == 0)
		return 0;
	if (!validate_user_ptr(iov_ptr, nr_segs * sizeof(struct k_iovec_compat)))
		return -EFAULT;
	nonblock = (flags & SPLICE_F_NONBLOCK) != 0;
	file = fdget(cur, (int)fd);
	if (!file)
		return -EBADF;
	if (!pipe_is_end(file)) {
		fdput(file);
		return -EBADF;
	}
	end = (pipe_end_t *)file;
	for (uint64_t i = 0; i < nr_segs; i++) {
		struct k_iovec_compat iov;
		uint64_t ok;

		if (copy_from_user(&iov, (void *)(iov_ptr + i * sizeof(iov)),
				   sizeof(iov)) != 0) {
			ret = -EFAULT;
			break;
		}
		if (iov.iov_len == 0)
			continue;
		if (iov.iov_len > SPLICE_MAX_LEN ||
		    !validate_user_ptr(iov.iov_base, iov.iov_len)) {
			ret = -EFAULT;
			break;
		}
		/* Fault the buffer in before the pipe lock is taken, as
		 * read() and write() do. */
		ok = mm_prefault_user_range(iov.iov_base, iov.iov_len,
					    end->is_read ? 1 : 0);
		if (!ok) {
			ret = -EFAULT;
			break;
		}
		if (end->is_read)
			ret = pipe_read_to_user(end, iov.iov_base, ok,
						nonblock);
		else
			ret = pipe_write_from_user(end, iov.iov_base, ok,
						   nonblock);
		if (ret <= 0)
			break;
		total += ret;
		/* After the first segment the call never waits again. */
		nonblock = true;
		if ((uint64_t)ret < iov.iov_len)
			break;
		ret = 0;
	}
	fdput(file);
	return total > 0 ? total : ret;
}
