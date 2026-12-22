/*
 * Advisory whole-file locks -- flock(2).
 *
 * A second kind of advisory lock, next to the POSIX record locks of frlock.c
 * and independent of them: neither kind ever conflicts with the other.  What
 * sets the two apart is the OWNER.  A record lock belongs to a process; a
 * flock lock belongs to the OPEN FILE DESCRIPTION -- the vfs_file one open()
 * made.  So:
 *   - descriptors made from it by dup(), fork() or passing it over a UNIX
 *     socket share the one lock: any of them can convert or drop it, and
 *     locking again through any of them is the lock already held;
 *   - a second open() of the same file, even in the same process, is a
 *     different owner and conflicts like any other;
 *   - closing one of several descriptors does not release it.  The lock goes
 *     when the last reference to the description goes (vfs_close() calls
 *     flock_release_owner() from the 1 -> 0 transition, which every path
 *     reaches: close, dup2 over the descriptor, close-on-exec, exit, a
 *     mapping of the file going away, a descriptor dropped from a socket
 *     queue), or on LOCK_UN.
 *
 * Files are identified by (st_dev, st_ino), as the record locks identify
 * them, so every description open on the file meets the same locks.
 *
 * Modes: any number of shared holders, or one exclusive one.  Asking for the
 * mode already held is a no-op success.  Converting (shared <-> exclusive) is
 * NOT atomic, as flock(2) documents it: the old lock is dropped first --
 * waiters are woken for it -- and the new one is then asked for like any
 * other, so a conversion that has to wait can lose to another process, and
 * one that may not wait (LOCK_NB) fails holding nothing.
 *
 * Storage: one record per held lock, allocated (no fixed table to run out
 * of), on two hash chains -- by file, for the conflict check, and by owner,
 * for the release at the last close.  One spinlock covers both; nothing is
 * allocated, freed, woken or slept on while it is held.
 *
 * Waiting: a blocked request sleeps on one of a fixed set of wait queues
 * picked by the file's hash.  Every release of a lock on a file wakes all the
 * waiters of its queue and each tries again from the start; whoever cannot
 * have the lock yet sleeps again.  A waiter is queued (and its sleep
 * published) BEFORE it looks at the locks, and a releaser changes the locks
 * BEFORE it wakes, so a release can never fall between a waiter's look and
 * its sleep.  Sharing a queue between files only costs a spurious wake-up.
 * The sleep is interruptible: a signal ends it with -ERESTARTSYS, which the
 * system-call exit turns into EINTR or a restart (SA_RESTART), as for every
 * other blocking call.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifdef FLOCK_HOST_TEST
#include "kshim.h"
#include <kernel/fs/flock.h>
#else
#include <kernel/fs/flock.h>
#include <kernel/fs/vfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/file.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/syscalls.h>
#include <kernel/ke/waitq.h>
#include <kernel/mm/memory.h>
#endif

#define FLOCK_HASH_SIZE 256u /* chains per table; a power of two */
#define FLOCK_WAITQS 64u /* wait queues; a power of two */

struct flock_rec {
	struct flock_rec *f_next; /* the chain of the file's bucket */
	struct flock_rec **f_pprev;
	struct flock_rec *o_next; /* the chain of the owner's bucket */
	struct flock_rec **o_pprev;
	uint64_t dev, ino;
	const void *owner; /* the open file description */
	int type; /* FLOCK_SH or FLOCK_EX */
};

static struct flock_rec *g_by_file[FLOCK_HASH_SIZE];
static struct flock_rec *g_by_owner[FLOCK_HASH_SIZE];
static spinlock_t g_flock_lock = SPINLOCK_INIT("flock");
/* Records held.  Changed under g_flock_lock; read without it by the release
 * at the last close, which has nothing to do while it is 0.  That read cannot
 * miss a record of the description being closed: the record was inserted by
 * a call that held a reference to the description, and that reference was
 * dropped (an atomic read-modify-write) before the last one could be. */
static long g_flock_count;
static struct wait_queue_head g_flock_wq[FLOCK_WAITQS] = {
	[0 ... FLOCK_WAITQS - 1] = WAIT_QUEUE_HEAD_INIT("flock_wait")
};

static uint64_t flock_mix(uint64_t x)
{
	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	x ^= x >> 33;
	return x;
}

static uint64_t file_hash(uint64_t dev, uint64_t ino)
{
	return flock_mix(ino ^ flock_mix(dev));
}

static struct flock_rec **file_bucket(uint64_t dev, uint64_t ino)
{
	return &g_by_file[file_hash(dev, ino) & (FLOCK_HASH_SIZE - 1)];
}

static struct flock_rec **owner_bucket(const void *owner)
{
	return &g_by_owner[flock_mix((uint64_t)(uintptr_t)owner) &
			   (FLOCK_HASH_SIZE - 1)];
}

static struct wait_queue_head *file_wq(uint64_t dev, uint64_t ino)
{
	/* The upper bits: the lower ones already pick the record bucket. */
	return &g_flock_wq[(file_hash(dev, ino) >> 32) & (FLOCK_WAITQS - 1)];
}

/* ---- the tables; g_flock_lock held -------------------------------------- */

static void rec_link(struct flock_rec *r)
{
	struct flock_rec **fb = file_bucket(r->dev, r->ino);
	struct flock_rec **ob = owner_bucket(r->owner);

	r->f_next = *fb;
	if (r->f_next)
		r->f_next->f_pprev = &r->f_next;
	*fb = r;
	r->f_pprev = fb;

	r->o_next = *ob;
	if (r->o_next)
		r->o_next->o_pprev = &r->o_next;
	*ob = r;
	r->o_pprev = ob;

	__atomic_add_fetch(&g_flock_count, 1, __ATOMIC_RELEASE);
}

static void rec_unlink(struct flock_rec *r)
{
	*r->f_pprev = r->f_next;
	if (r->f_next)
		r->f_next->f_pprev = r->f_pprev;
	*r->o_pprev = r->o_next;
	if (r->o_next)
		r->o_next->o_pprev = r->o_pprev;
	r->f_next = r->o_next = NULL;
	r->f_pprev = r->o_pprev = NULL;
	__atomic_sub_fetch(&g_flock_count, 1, __ATOMIC_RELEASE);
}

/* The lock `owner' holds on (dev, ino), or NULL. */
static struct flock_rec *find_owned(const void *owner, uint64_t dev,
				    uint64_t ino)
{
	for (struct flock_rec *r = *owner_bucket(owner); r; r = r->o_next)
		if (r->owner == owner && r->dev == dev && r->ino == ino)
			return r;
	return NULL;
}

/* Does another description hold a lock on (dev, ino) that `type' cannot
 * coexist with?  Shared locks coexist; anything with an exclusive one does
 * not; a description's own lock never blocks it. */
static int conflicts(const void *owner, uint64_t dev, uint64_t ino, int type)
{
	for (struct flock_rec *r = *file_bucket(dev, ino); r; r = r->f_next) {
		if (r->dev != dev || r->ino != ino || r->owner == owner)
			continue;
		if (type == FLOCK_EX || r->type == FLOCK_EX)
			return 1;
	}
	return 0;
}

/* One attempt at taking `type'.  Returns 0 (held now) or -EAGAIN.
 *
 * A lock of the other mode held by the same description is dropped first,
 * whatever the outcome, and put on the *dropped list (through f_next) for the
 * caller to free; *woke is set when waiters must be told the file lost a
 * lock.  *spare is the record a new lock is made of (NULL once used). */
static int attempt_locked(const void *owner, uint64_t dev, uint64_t ino,
			  int type, struct flock_rec **spare,
			  struct flock_rec **dropped, int *woke)
{
	struct flock_rec *r = find_owned(owner, dev, ino);

	if (r) {
		if (r->type == type)
			return 0;
		rec_unlink(r);
		/* Usually the only record dropped in a call.  A second one
		 * means another thread of the description took a lock while
		 * this call waited; it goes on the list as well. */
		r->f_next = *dropped;
		*dropped = r;
		*woke = 1;
	}
	if (conflicts(owner, dev, ino, type))
		return -EAGAIN;
	r = *spare;
	*spare = NULL;
	r->dev = dev;
	r->ino = ino;
	r->owner = owner;
	r->type = type;
	rec_link(r);
	return 0;
}

/* ---- requests ----------------------------------------------------------- */

int flock_parse_cmd(unsigned int cmd, int *type, int *nonblock)
{
	if (cmd & LOCK_MAND)
		return 1;
	*nonblock = (cmd & LOCK_NB) != 0;
	switch (cmd & ~(unsigned int)LOCK_NB) {
	case LOCK_SH:
		*type = FLOCK_SH;
		return 0;
	case LOCK_EX:
		*type = FLOCK_EX;
		return 0;
	case LOCK_UN:
		*type = 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static int flock_unlock(const void *owner, uint64_t dev, uint64_t ino)
{
	struct flock_rec *r;
	uint64_t flags;

	spin_lock_irqsave(&g_flock_lock, &flags);
	r = find_owned(owner, dev, ino);
	if (r)
		rec_unlink(r);
	spin_unlock_irqrestore(&g_flock_lock, flags);
	if (r) {
		wake_up_all(file_wq(dev, ino));
		kfree(r);
	}
	return 0;
}

/* One locked attempt, the wake-up it owes and nothing else. */
static int attempt(const void *owner, uint64_t dev, uint64_t ino, int type,
		   struct flock_rec **spare, struct flock_rec **dropped)
{
	uint64_t flags;
	int woke = 0;
	int r;

	spin_lock_irqsave(&g_flock_lock, &flags);
	r = attempt_locked(owner, dev, ino, type, spare, dropped, &woke);
	spin_unlock_irqrestore(&g_flock_lock, flags);
	if (woke)
		wake_up_all(file_wq(dev, ino));
	return r;
}

int flock_set(const void *owner, uint64_t dev, uint64_t ino, int type,
	      int nonblock)
{
	struct flock_rec *spare, *dropped = NULL;
	struct wq_waiter w;
	int r;

	if (type == 0)
		return flock_unlock(owner, dev, ino);
	if (type != FLOCK_SH && type != FLOCK_EX)
		return -EINVAL;

	/* Allocated before the lock is taken (the allocator may sleep), and
	 * freed after it is dropped when it was not needed. */
	spare = kalloc(sizeof(*spare));
	if (!spare)
		return -ENOLCK;

	r = attempt(owner, dev, ino, type, &spare, &dropped);
	if (r == -EAGAIN && !nonblock) {
		wq_waiter_init(&w, file_wq(dev, ino), 0, WQ_WAIT_INTERRUPTIBLE);
		for (;;) {
			/* Queued and asleep-to-be first, then the look: a
			 * release after the look wakes this waiter. */
			wq_waiter_prepare(&w);
			r = attempt(owner, dev, ino, type, &spare, &dropped);
			if (r == 0) {
				wq_waiter_finish(&w);
				break;
			}
			r = wq_waiter_sleep(&w);
			if (r < 0) {
				/* -ERESTARTSYS, off the queue already.  A
				 * waiter whose lock came free as the signal
				 * arrived takes it rather than failing. */
				if (attempt(owner, dev, ino, type, &spare,
					    &dropped) == 0)
					r = 0;
				break;
			}
		}
	}
	if (spare)
		kfree(spare);
	while (dropped) {
		struct flock_rec *next = dropped->f_next;

		kfree(dropped);
		dropped = next;
	}
	return r;
}

void flock_release_owner(const void *owner)
{
	struct flock_rec *gone = NULL, *r, *next;
	uint64_t flags;

	if (__atomic_load_n(&g_flock_count, __ATOMIC_ACQUIRE) == 0)
		return;

	spin_lock_irqsave(&g_flock_lock, &flags);
	for (r = *owner_bucket(owner); r; r = next) {
		next = r->o_next;
		if (r->owner != owner)
			continue;
		rec_unlink(r);
		r->o_next = gone; /* off both chains: reused as the list */
		gone = r;
	}
	spin_unlock_irqrestore(&g_flock_lock, flags);

	for (r = gone; r; r = next) {
		next = r->o_next;
		wake_up_all(file_wq(r->dev, r->ino));
		kfree(r);
	}
}

#ifdef FLOCK_HOST_TEST
int flock_query(const void *owner, uint64_t dev, uint64_t ino)
{
	struct flock_rec *r;
	uint64_t flags;
	int type;

	spin_lock_irqsave(&g_flock_lock, &flags);
	r = find_owned(owner, dev, ino);
	type = r ? r->type : 0;
	spin_unlock_irqrestore(&g_flock_lock, flags);
	return type;
}

long flock_count(void)
{
	return __atomic_load_n(&g_flock_count, __ATOMIC_ACQUIRE);
}

int flock_any(void)
{
	return __atomic_load_n(&g_flock_count, __ATOMIC_ACQUIRE) != 0;
}
#endif

/* ---- descriptors and the system call ------------------------------------ */

#ifndef FLOCK_HOST_TEST
/* The identity a lock is keyed on: the file's (st_dev, st_ino).  Device
 * nodes are not files of a filesystem with inode numbers: their device
 * number names them, with inode values no filesystem hands out.  0, or -1
 * when the file has no identity. */
static int flock_file_id(vfs_file_t *f, uint64_t *dev, uint64_t *ino)
{
	struct kstat st;

	mm_memset(&st, 0, sizeof(st));
	if (vfs_fstat(f, &st) != ST_OK) {
		mm_memset(&st, 0, sizeof(st));
		if (devfs_fstat(f, &st) != 0)
			return -1;
		if (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) {
			st.st_dev = st.st_rdev;
			st.st_ino = S_ISBLK(st.st_mode) ? ~0ULL : ~0ULL - 1;
		}
	}
	*dev = st.st_dev;
	*ino = st.st_ino;
	return 0;
}

/* flock(fd, operation).  The descriptor is held for the whole call, waits
 * included, so its description cannot be released underneath it.
 *
 * Only a descriptor backed by an open file description of its own (a
 * vfs_file: a file of a filesystem or a device node) is locked; its lock
 * goes with the description's last reference (vfs_close()).  A pipe, a
 * socket, an epoll set, a standard descriptor still on the console, or a
 * file without an identity accepts the call and locks nothing. */
int64_t sys_flock(uint64_t fd, uint64_t cmd)
{
	task_t *cur = sched_current();
	vfs_file_t *f;
	uint64_t dev, ino;
	int type, nonblock, r;

	/* The operation is checked before the descriptor, as the interface
	 * defines the order of the two errors. */
	r = flock_parse_cmd((unsigned int)cmd, &type, &nonblock);
	if (r != 0)
		return r < 0 ? r : 0;
	if (!cur)
		return -EBADF;
	/* An unsigned int in the interface: the upper half is not looked at,
	 * and a negative descriptor is one no table holds. */
	f = fdget(cur, (int)(unsigned int)fd);
	if (!f)
		return task_fd_is_console(cur, (unsigned int)fd) ? 0 : -EBADF;
	if (!fd_is_special(f) && file_is_path_only(f)) {
		fdput(f);
		return -EBADF;
	}
	if (fd_is_special(f) || flock_file_id(f, &dev, &ino) != 0) {
		fdput(f);
		return 0;
	}
	r = flock_set(f, dev, ino, type, nonblock);
	fdput(f);
	return r;
}
#endif
