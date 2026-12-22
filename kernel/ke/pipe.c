// LikeOS Pipe Implementation
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/waitq.h>
#include <kernel/ke/pipe.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/sched.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>

extern void poll_notify_wq(struct wait_queue_head *);
extern void eventpoll_release(void *entry);

bool pipe_is_end(const void *ptr)
{
	if (!ptr) {
		return false;
	}
	/* Reject every tagged fd-table MARKER, not just the tiny stdio ones:
	 * sockets (0x10000), epoll (0x20000) and unix sockets (0x30000) are
	 * encoded as small integers too, and reading ->magic out of one of
	 * those faults the kernel.  Callers are expected to classify markers
	 * first, but this predicate is invoked from many fd paths, so it must
	 * be safe on any fd-table value.
	 *
	 * The bound this used to apply by hand accepted only the higher-half
	 * kernel range, which held for a pipe end because it is 24 bytes and
	 * so always comes from the slab.  kptr_plausible() accepts the direct
	 * map as well, so the test does not depend on the size of the object
	 * being asked about -- see its comment. */
	uintptr_t v = (uintptr_t)ptr;
	if (!kptr_plausible((uint64_t)v))
		return false;
	const pipe_end_t *end = (const pipe_end_t *)ptr;
	return end->magic == PIPE_MAGIC;
}

static uint64_t g_pipe_next_ino;

pipe_t *pipe_create(size_t size)
{
	might_sleep();
	if (size == 0) {
		return NULL;
	}

	pipe_t *pipe = (pipe_t *)kalloc(sizeof(pipe_t));
	if (!pipe) {
		return NULL;
	}
	mm_memset(pipe, 0, sizeof(pipe_t));

	pipe->buffer = (uint8_t *)kalloc(size);
	if (!pipe->buffer) {
		kfree(pipe);
		return NULL;
	}

	wq_head_init(&pipe->poll_wq, "pipe-poll");
	pipe->size = size;
	WARN_ON(pipe->size == 0); /* pipe buffer size is zero after create */
	WARN_ON(pipe->buffer == NULL); /* pipe buffer is NULL after create */
	pipe->read_pos = 0;
	pipe->write_pos = 0;
	pipe->used = 0;
	pipe->readers = 0;
	pipe->writers = 0;
	spinlock_init(&pipe->lock, "pipe");
	pipe->ino = __atomic_add_fetch(&g_pipe_next_ino, 1, __ATOMIC_RELAXED);

	return pipe;
}

pipe_end_t *pipe_create_end(pipe_t *pipe, bool is_read)
{
	if (!pipe) {
		return NULL;
	}

	pipe_end_t *end = (pipe_end_t *)kalloc(sizeof(pipe_end_t));
	if (!end) {
		return NULL;
	}

	end->magic = PIPE_MAGIC;
	end->is_read = is_read ? 1 : 0;
	end->pad[0] = end->pad[1] = end->pad[2] = 0;
	end->pipe = pipe;
	end->flags = 0;
	end->refcount = 1; /* the descriptor that will own it */

	uint64_t flags;
	spin_lock_irqsave(&pipe->lock, &flags);
	if (is_read) {
		pipe->readers++;
	} else {
		pipe->writers++;
	}
	spin_unlock_irqrestore(&pipe->lock, flags);

	return end;
}

pipe_end_t *pipe_dup_end(pipe_end_t *end)
{
	if (!end || end->magic != PIPE_MAGIC) {
		return NULL;
	}
	WARN_ON(end->pipe ==
		NULL); /* dup'ing pipe_end with no backing pipe: pipe_create_end forgot to set pipe pointer */

	return pipe_create_end(end->pipe, end->is_read != 0);
}

bool pipe_end_hold(pipe_end_t *end)
{
	if (!end || end->magic != PIPE_MAGIC)
		return false;
	__atomic_fetch_add(&end->refcount, 1, __ATOMIC_ACQ_REL);
	return true;
}

bool pipe_end_tryhold(pipe_end_t *end)
{
	int old;

	if (!end || end->magic != PIPE_MAGIC)
		return false;
	old = __atomic_load_n(&end->refcount, __ATOMIC_RELAXED);
	while (old > 0) {
		if (__atomic_compare_exchange_n(&end->refcount, &old, old + 1,
						false, __ATOMIC_ACQ_REL,
						__ATOMIC_RELAXED))
			return true;
	}
	return false;
}

void pipe_close_end(pipe_end_t *end)
{
	BUG_ON(end == NULL);
	if (!end || end->magic != PIPE_MAGIC) {
		WARN_ON_ONCE(
			!end ||
			end->magic !=
				PIPE_MAGIC); /* close with bad magic: double-close or corruption */
		return;
	}

	/* Only the last holder tears the end down.  Everything below -- the
	 * reader/writer tally, the wake, the free -- is what the DESCRIPTOR
	 * going away means, and it must not happen while an operation that
	 * looked this end up is still running. */
	if (__atomic_sub_fetch(&end->refcount, 1, __ATOMIC_ACQ_REL) > 0)
		return;

	/* epoll sets watching this end let go of it first, while the end and
	 * its pipe are still whole. */
	eventpoll_release(end);

	// Invalidate magic BEFORE freeing to prevent double-close via stale pointer
	end->magic = 0;

	pipe_t *pipe = end->pipe;
	if (pipe) {
		uint64_t flags;
		spin_lock_irqsave(&pipe->lock, &flags);

		bool should_free = false;
		if (end->is_read) {
			if (pipe->readers > 0) {
				pipe->readers--;
			} else {
				WARN_ON_ONCE(
					1); /* pipe readers underflow: more closes than opens */
			}
		} else {
			if (pipe->writers > 0) {
				pipe->writers--;
			} else {
				WARN_ON_ONCE(
					1); /* pipe writers underflow: more closes than opens */
			}
		}

		if (pipe->readers == 0 && pipe->writers == 0) {
			should_free = true;
		}

		spin_unlock_irqrestore(&pipe->lock, flags);

		// Wake up waiters outside the lock: readers/writers parked on
		// the pipe itself, and pollers, for whom the last writer
		// leaving is POLLHUP and the last reader leaving is POLLERR.
		// The pollers used to learn this from poll's per-tick re-scan,
		// which no longer happens.
		sched_wake_channel(pipe);
		poll_notify_wq(&pipe->poll_wq);

		if (should_free) {
			if (pipe->buffer) {
				kfree(pipe->buffer);
			}
			kfree(pipe);
		}
	}

	kfree(end);
}

/* The most an unprivileged F_SETPIPE_SZ may ask for, and the most anyone
 * may. */
#define PIPE_MAX_USER_SIZE (1024u * 1024u)
#define PIPE_MAX_SIZE (4u * 1024u * 1024u)

int64_t pipe_resize(pipe_t *pipe, uint64_t want)
{
	task_t *cur = sched_current();
	uint64_t n = PAGE_SIZE;
	uint8_t *nbuf, *old;
	uint64_t flags;

	if (want > PIPE_MAX_SIZE)
		return -EINVAL;
	while (n < want)
		n <<= 1;
	if (n > PIPE_MAX_USER_SIZE && (!cur || cur->cred.euid != 0))
		return -EPERM;
	nbuf = (uint8_t *)kalloc((size_t)n);
	if (!nbuf)
		return -ENOMEM;

	spin_lock_irqsave(&pipe->lock, &flags);
	if (n == pipe->size) {
		spin_unlock_irqrestore(&pipe->lock, flags);
		kfree(nbuf);
		return (int64_t)n;
	}
	if (pipe->used > n || pipe->rd_busy || pipe->wr_busy) {
		spin_unlock_irqrestore(&pipe->lock, flags);
		kfree(nbuf);
		return -EBUSY;
	}
	/* The data held moves to the start of the new buffer. */
	{
		size_t first = pipe->size - pipe->read_pos;

		if (first > pipe->used)
			first = pipe->used;
		mm_memcpy(nbuf, pipe->buffer + pipe->read_pos, first);
		if (pipe->used > first)
			mm_memcpy(nbuf + first, pipe->buffer,
				  pipe->used - first);
	}
	old = pipe->buffer;
	pipe->buffer = nbuf;
	pipe->size = (size_t)n;
	pipe->read_pos = 0;
	pipe->write_pos = pipe->used % pipe->size;
	spin_unlock_irqrestore(&pipe->lock, flags);
	kfree(old);

	/* More room: writers waiting for space can go on. */
	sched_wake_channel(pipe);
	poll_notify_wq(&pipe->poll_wq);
	return (int64_t)n;
}

// SYS_PIPE - create a pipe
/* pipe() and pipe2(): a pipe and its two descriptors, `fdflags' (FD_CLOEXEC)
 * set on both as they are installed and `endflags' (O_NONBLOCK) on both
 * ends.  Undone completely when any step fails. */
static int64_t pipe_make(uint64_t pipefd_ptr, uint8_t fdflags,
			 uint32_t endflags)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	if (!validate_user_ptr(pipefd_ptr, sizeof(int) * 2)) {
		return -EFAULT;
	}

	/* 64 KB, which is what a conventional Unix gives a pipe, and not the
	 * single page this used to be.
	 *
	 * The size is not just a throughput knob: a writer whose message does
	 * not fit blocks part-way through it, and a reader that waits for a
	 * whole message before consuming any of it then waits for a writer
	 * that cannot finish.  Protocols that send self-describing packets
	 * over a pipe -- a plugin scanner reporting what it found, for one --
	 * are built expecting the usual capacity and stall against a smaller
	 * one, part-way through the work, with nothing to show for it. */
	pipe_t *pipe = pipe_create(64 * 1024);
	if (!pipe) {
		return -ENOMEM;
	}

	pipe_end_t *read_end = pipe_create_end(pipe, true);
	if (!read_end) {
		if (pipe->buffer) {
			kfree(pipe->buffer);
		}
		kfree(pipe);
		return -ENOMEM;
	}

	pipe_end_t *write_end = pipe_create_end(pipe, false);
	if (!write_end) {
		pipe_close_end(read_end);
		return -ENOMEM;
	}
	read_end->flags |= endflags;
	write_end->flags |= endflags;

	/* Installing the read end also reserves its slot, so the write end
	 * cannot land on the same number.  The flag byte is set in the same
	 * locked store, so no exec in another thread sees either descriptor
	 * without its FD_CLOEXEC. */
	int fd_read =
		fd_install_from_flags(cur, (vfs_file_t *)read_end, 0, fdflags);
	if (fd_read < 0) {
		pipe_close_end(read_end);
		pipe_close_end(write_end);
		return fd_read;
	}

	int fd_write =
		fd_install_from_flags(cur, (vfs_file_t *)write_end, 0, fdflags);
	if (fd_write < 0) {
		/* Undo the first install under the table lock: the slot is
		 * shared with every other thread of this process. */
		if (fd_uninstall(cur, fd_read, (vfs_file_t *)read_end))
			pipe_close_end(read_end);
		pipe_close_end(write_end);
		return fd_write;
	}

	int kfds[2] = { fd_read, fd_write };

	if (copy_to_user((void *)pipefd_ptr, kfds, sizeof(kfds)) != 0) {
		/* Nobody was told the numbers: take both back. */
		if (fd_uninstall(cur, fd_read, (vfs_file_t *)read_end))
			pipe_close_end(read_end);
		if (fd_uninstall(cur, fd_write, (vfs_file_t *)write_end))
			pipe_close_end(write_end);
		return -EFAULT;
	}

	return 0;
}

int64_t sys_pipe(uint64_t pipefd_ptr)
{
	return pipe_make(pipefd_ptr, 0, 0);
}

/* pipe2(): O_CLOEXEC and O_NONBLOCK; anything else, packet mode
 * (O_DIRECT) included, is EINVAL. */
int64_t sys_pipe2(uint64_t pipefd_ptr, uint64_t flags)
{
	if (flags & ~(uint64_t)(O_CLOEXEC | O_NONBLOCK))
		return -EINVAL;
	return pipe_make(pipefd_ptr, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0,
			 (uint32_t)(flags & O_NONBLOCK));
}
