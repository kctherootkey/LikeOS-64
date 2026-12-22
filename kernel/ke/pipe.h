// LikeOS Pipe Support
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_PIPE_H_
#define _KERNEL_PIPE_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/waitq.h> /* struct wait_queue_head, for the poll queue */

#define PIPE_MAGIC 0x50495045U // "PIPE"

typedef struct pipe {
	uint8_t *buffer;
	size_t size;
	size_t read_pos;
	size_t write_pos;
	size_t used;
	int readers;
	int writers;
	spinlock_t lock; // Protects all pipe state
	/* Who is polling this pipe.  A readiness change wakes only these
	 * tasks -- see <kernel/ke/waitq.h>. */
	struct wait_queue_head poll_wq;
	/* fstat()'s inode number: unique among the pipes made since boot. */
	uint64_t ino;
	/* splice() moving data between this pipe and a file or socket has to
	 * drop the lock while the other side does its I/O.  rd_busy: a
	 * splice is writing out the data at the head and consumes it once
	 * written, so other readers wait.  wr_busy: a splice is reading data
	 * in and will append it into the space it saw free, so other writers
	 * wait.  Both under `lock'.
	 *
	 * read() and write() claim their side the same way (PIPE_BUSY_COPY)
	 * while they copy to or from the program's memory: that copy can
	 * fault, and a fault can sleep, or end the process, neither of which
	 * may happen with the lock held.  Such a claim lasts one copy, so a
	 * non-blocking caller waits for it as it would for the lock. */
	int rd_busy;
	int wr_busy;
} pipe_t;

#define PIPE_BUSY_SPLICE 1
#define PIPE_BUSY_COPY 2

typedef struct pipe_end {
	uint32_t magic;
	uint8_t is_read;
	uint8_t pad[3];
	pipe_t *pipe;
	uint32_t flags; // O_NONBLOCK etc.
	/* Holders of this end.  One for the descriptor that owns it, plus one
	 * for each in-progress operation that looked it up (see fdget()).
	 *
	 * Without it there was no way to name a pipe end for the duration of a
	 * read or a write: the end IS the descriptor, so a sibling thread
	 * closing that descriptor freed the object out from under the
	 * operation.  Counting holders means the end survives until the last
	 * one lets go, and the reader/writer tally the other side watches for
	 * end-of-file moves only then -- which is the moment the descriptor is
	 * really finished with. */
	volatile int refcount;
} pipe_end_t;

bool pipe_is_end(const void *ptr);
pipe_t *pipe_create(size_t size);
pipe_end_t *pipe_create_end(pipe_t *pipe, bool is_read);
pipe_end_t *pipe_dup_end(pipe_end_t *end);
/* Take one more hold on an end that the caller already knows is live (it came
 * out of a descriptor table under that table's lock).  Returns false if it is
 * not a pipe end at all. */
bool pipe_end_hold(pipe_end_t *end);
/* Hold an end whose last reference is not yet gone; never revives one that
 * is being closed.  The end's memory must be known to exist. */
bool pipe_end_tryhold(pipe_end_t *end);
/* Drop one hold.  The end is freed, and the pipe's reader/writer tally
 * updated, when the last one goes. */
void pipe_close_end(pipe_end_t *end);
/* F_SETPIPE_SZ: give the pipe a buffer of `want' bytes (rounded up to a
 * power of two, at least a page).  Returns the new size, -EBUSY if the
 * data held does not fit or a splice is using the buffer, -EPERM past the
 * unprivileged limit, -ENOMEM. */
int64_t pipe_resize(pipe_t *pipe, uint64_t want);

#endif // _KERNEL_PIPE_H_