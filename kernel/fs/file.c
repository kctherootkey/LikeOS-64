// LikeOS -- the file-descriptor table and fd-surgery syscalls.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/rcu.h>
#include <kernel/uapi/anonfd.h>
#include <kernel/fs/devfs.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/pipe.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/mm/memory.h>
#include <kernel/fs/file.h>
#include <kernel/ke/syscalls.h>

static int64_t sys_dup_from(uint64_t oldfd, int from);

/* The descriptor table is SHARED between the threads of a process
 * (CLONE_FILES), so the lock below serialises slot bookkeeping across them.
 * A task that owns its table privately has no files_struct and needs none.
 *
 * Which table a task has can change while somebody else is looking at it: a
 * process's first thread makes the private table a shared one, an exec gives
 * up a table it shares with another process (files_exec_unshare()), and an
 * exiting task drops its table.  So the lock taken is the table the task has
 * AFTER the lock is held -- re-read under it, and retried when it moved -- and
 * whether one was taken at all travels in `flags' (FDS_LOCKED, a bit the saved
 * interrupt state never uses), instead of being decided again at unlock from a
 * pointer that may have changed in between.  Whoever replaces or drops a
 * task's table does it holding the old table's lock, so it cannot move under
 * a holder. */
#define FDS_LOCKED (1ULL << 63)

void fds_lock(task_t *task, uint64_t *flags)
{
	for (;;) {
		files_struct_t *f;

		/* The table read here may be let go by its task, and freed,
		 * before its lock is reached; it is freed only after a grace
		 * period (files_struct_put()), and this is a reader until the
		 * lock -- which holds interrupts off, a reader too -- is in
		 * hand. */
		rcu_read_lock();
		f = rcu_dereference(task->files);
		if (!f) {
			rcu_read_unlock();
			*flags = 0;
			return;
		}
		spin_lock_irqsave(&f->lock, flags);
		rcu_read_unlock();
		if (__atomic_load_n(&task->files, __ATOMIC_ACQUIRE) == f) {
			*flags |= FDS_LOCKED;
			return;
		}
		spin_unlock_irqrestore(&f->lock, *flags);
	}
}

void fds_unlock(task_t *task, uint64_t flags)
{
	if (flags & FDS_LOCKED)
		spin_unlock_irqrestore(&task->files->lock, flags & ~FDS_LOCKED);
}

/* Make sure descriptor `fd' has storage in `task's table: the chunk of slots
 * it falls in, past the built-in ones, is allocated (outside the table lock
 * -- the allocator must never run under it) and published once under it.
 * 0, -ENOMEM, or -EBADF for a number past TASK_MAX_FDS. */
int fd_ensure_slot(task_t *task, unsigned fd)
{
	unsigned ci;
	struct fd_chunk *c;
	uint64_t flags = 0;

	if (fd < TASK_FDS_INLINE)
		return 0;
	if (fd >= TASK_MAX_FDS)
		return -EBADF;
	ci = (fd - TASK_FDS_INLINE) / TASK_FD_CHUNK;
	fds_lock(task, &flags);
	c = __atomic_load_n(&task_fd_ext(task)[ci], __ATOMIC_ACQUIRE);
	fds_unlock(task, flags);
	if (c)
		return 0;
	c = kcalloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	fds_lock(task, &flags);
	if (!task_fd_ext(task)[ci]) {
		__atomic_store_n(&task_fd_ext(task)[ci], c, __ATOMIC_RELEASE);
		c = NULL;
	}
	fds_unlock(task, flags);
	if (c)
		kfree(c); /* somebody else published one first */
	return 0;
}

/* The chunks of a table that is going away: every entry still in one is
 * released, then the chunk itself.  Nothing else can reach the table. */
void fd_ext_release(struct fd_chunk **ext)
{
	for (unsigned ci = 0; ci < TASK_FD_CHUNKS; ci++) {
		struct fd_chunk *c = ext[ci];

		if (!c)
			continue;
		ext[ci] = NULL;
		for (unsigned i = 0; i < TASK_FD_CHUNK; i++) {
			vfs_file_t *e = c->fd[i];

			c->fd[i] = NULL;
			if (e)
				fd_release_entry(e);
		}
		kfree_rcu(c, rcu);
	}
}

/* Install `file` in the lowest free descriptor >= `from` and return it, or
 * -EMFILE (the caller still owns `file` then).  0/1/2 are eligible once the
 * process has closed them -- POSIX defines "lowest free descriptor" over the
 * whole table, and the classic way to put a terminal on stdin is close(0)
 * followed by open() or dup() landing back on 0.  Refusing to allocate there
 * left the pty on fd 3 and the program's stdio still on whatever it inherited
 * (this is what gave xterm's shell no prompt: its output went to the console).
 *
 * Claiming the slot and storing the object are ONE atomic step on purpose.
 * The old split — scan for a free number, then open the file, then store it —
 * handed the same number to two threads of the same process opening
 * concurrently, and one of the two objects was simply lost.  The object is
 * always built BEFORE this call, so nothing sleeps under the lock and no
 * half-installed slot is ever visible to another thread.  `fdflags' is the
 * new descriptor's flag byte (FD_CLOEXEC), set in the same step. */
int fd_install_from_flags(task_t *task, vfs_file_t *file, int from,
			  uint8_t fdflags)
{
	if (from < 0)
		from = 0;
	for (;;) {
		unsigned limit = task_nofile_limit(task);
		uint64_t flags = 0;
		int ret = -EMFILE, need = -1;

		fds_lock(task, &flags);
		for (unsigned i = (unsigned)from; i < limit; i++) {
			struct vfs_file **slot = task_fd_slot(task, i);

			if (!slot) {
				/* No storage this far up yet: made below,
				 * outside the lock, then the scan goes on
				 * from here. */
				need = (int)i;
				break;
			}
			if (task_fd_slot_free(task, i)) {
				*slot = file;
				/* A freed slot keeps its old flag byte, so set
				 * it here rather than inheriting a stale
				 * FD_CLOEXEC -- and, for 0/1/2, rather than
				 * staying marked closed. */
				task_set_fd_flags(task, i, fdflags);
				ret = (int)i;
				break;
			}
		}
		fds_unlock(task, flags);
		if (need >= 0) {
			int rc = fd_ensure_slot(task, (unsigned)need);

			if (rc < 0)
				return rc == -ENOMEM ? -ENOMEM : -EMFILE;
			from = need;
			continue;
		}
		if (ret == -EMFILE) {
			/* Said a few times per boot: a process at the limit
			 * fails in ways that name nothing -- a descriptor
			 * passed over a socket is dropped, a device handle
			 * cannot be exported -- and the program that then
			 * gives up rarely says why. */
			static int said;
			if (said < 8) {
				said++;
				kprintf("process %d (%s) has no free file descriptor: all %u in use\n",
					(int)task->tgid, task->comm, limit);
			}
		}
		return ret;
	}
}

/* Take back a descriptor this call installed a moment ago, if it still
 * holds `entry' (another thread may have closed it or put something else
 * there since).  True when it was taken back: the caller's hold is
 * then its own again, to release. */
bool fd_uninstall(task_t *task, int fd, vfs_file_t *entry)
{
	uint64_t flags = 0;
	vfs_file_t **slot;
	bool taken = false;

	fds_lock(task, &flags);
	slot = task_fd_slot(task, (unsigned)fd);
	if (slot && *slot == entry) {
		*slot = NULL;
		task_set_fd_flags(task, (unsigned)fd,
				  fd < 3 ? FD_STDIO_CLOSED : 0);
		taken = true;
	}
	fds_unlock(task, flags);
	return taken;
}

int fd_install_from(task_t *task, vfs_file_t *file, int from)
{
	return fd_install_from_flags(task, file, from, 0);
}

int fd_install(task_t *task, vfs_file_t *file)
{
	return fd_install_from(task, file, 0);
}

/* Take one more reference on whatever kind of thing `entry` is and return the
 * value to store in the new slot.  Console markers and epoll handles are not
 * refcounted and duplicate as themselves; a pipe end gets its own end object.
 * Returns NULL only when a pipe end could not be allocated. */
vfs_file_t *fd_dup_entry(vfs_file_t *entry)
{
	uint64_t marker = (uint64_t)entry;
	if (marker >= 1 && marker <= 3)
		return entry; /* console stdio marker */
	if (IS_SOCKET_FD(entry)) {
		net_socket_t *s = sock_get(SOCKET_FD_IDX(entry));
		if (s)
			__atomic_fetch_add(&s->ref_count, 1, __ATOMIC_ACQ_REL);
		return entry;
	}
	if (unix_sock_is(entry)) {
		/* Both counters together: the descriptor count that decides
		 * the hangup, and the reference that keeps the socket alive
		 * for as long as any descriptor names it. */
		unix_sock_fdget((unix_socket_t *)entry);
		return entry;
	}
	if (IS_EPOLL_FD(entry)) {
		/* The marker is the same value in both slots, but each slot is
		 * a descriptor and each descriptor holds a reference. */
		epoll_get(EPOLL_FD_IDX(entry));
		return entry;
	}
	if (pipe_is_end(entry))
		return (vfs_file_t *)pipe_dup_end((pipe_end_t *)entry);
	return vfs_dup(entry);
}

/* Drop the reference held by one descriptor slot.  Mirror of fd_dup_entry.
 *
 * Not static: a filesystem or socket object that has queued a descriptor of
 * its own -- an in-band descriptor sent over a socket and never received --
 * has to release it when it is destroyed, and it cannot know what kind of
 * thing the queued entry is. */
void fd_release_entry(vfs_file_t *entry)
{
	uint64_t marker = (uint64_t)entry;
	if (!entry || (marker >= 1 && marker <= 3))
		return; /* console stdio marker — nothing to release */
	if (IS_SOCKET_FD(entry)) {
		sock_close(SOCKET_FD_IDX(entry));
		return;
	}
	if (unix_sock_is(entry)) {
		unix_close((unix_socket_t *)entry);
		return;
	}
	if (IS_EPOLL_FD(entry)) {
		/* Drop THIS descriptor's reference.  The instance is global and
		 * the descriptor is not: marking it inactive here tore it down
		 * for every other process that had inherited the fd. */
		epoll_put(EPOLL_FD_IDX(entry));
		return;
	}
	if (pipe_is_end(entry)) {
		pipe_close_end((pipe_end_t *)entry);
		return;
	}
	vfs_close(entry);
}

/* Read descriptor `fd` and take a reference on whatever it holds, with the
 * read and the reference-take in ONE locked region.
 *
 * fd_dup_entry() alone is not enough, because its caller has to read the slot
 * first: between that read and the reference being taken, a sibling thread
 * sharing this descriptor table can close the same descriptor and drop the
 * last reference.  The duplicate then names an object that is already being
 * destroyed.  While a socket was identified by a table index that was merely
 * re-checked for liveness, this was survivable; once it is a counted object,
 * this is the one remaining hole through which a dead one can be brought back.
 *
 * Every kind but one takes its reference with a single atomic, so the whole
 * operation fits inside the lock.  A pipe end is the exception: duplicating it
 * allocates a second end object, and the allocator must never run with this
 * lock held -- it can unmap a slab page and wait for every processor to
 * acknowledge the shootdown, which a processor spinning here with interrupts
 * off cannot do.  So that case allocates unlocked and then re-reads the slot
 * to confirm the descriptor still names the same object, discarding the
 * duplicate if it does not.  That check narrows the window rather than closing
 * it -- reading the candidate's magic is itself unsynchronised -- which is
 * exactly the behaviour pipes have today, and is left for a separate change.
 */
vfs_file_t *fd_dup_entry_at(task_t *cur, int fd)
{
	uint64_t flags;
	vfs_file_t *entry;
	vfs_file_t *copy = NULL;

	if (!cur || fd < 0 || fd >= TASK_MAX_FDS)
		return NULL;

	fds_lock(cur, &flags);
	entry = task_fd_get(cur, (unsigned)fd);
	if (entry && !pipe_is_end(entry))
		copy = fd_dup_entry(entry);
	fds_unlock(cur, flags);

	if (copy || !entry)
		return copy;

	copy = fd_dup_entry(entry);
	if (!copy)
		return NULL;

	fds_lock(cur, &flags);
	int same = (task_fd_get(cur, (unsigned)fd) == entry);
	fds_unlock(cur, flags);
	if (!same) {
		fd_release_entry(copy);
		return NULL;
	}
	return copy;
}

/* ------------------------------------------------------------------------
 * fdget / fdput -- the only safe way to use what a descriptor names.
 *
 * The rule this enforces: a descriptor number is not a thing, it is a slot,
 * and the slot can be emptied by any other thread of the process at any
 * instant.  Reading the slot and then using what was in it are two steps, and
 * between them a sibling thread's close() can release the last reference and
 * destroy the object.  What follows is a use-after-free in whatever the caller
 * did next -- an fstat that read ->ops out of the allocator's poison, a read
 * that followed a freed pipe end, a file released a second time when the task
 * that copied it exited.  All three were seen, all three from the same shape
 * of code, and there are enough descriptor lookups in this kernel that fixing
 * them one crash at a time is not a strategy.
 *
 * So: the lookup and the reference are ONE step, taken under the lock that
 * close() holds while it empties the slot, and the reference -- not the slot
 * -- is what keeps the object alive for as long as the caller needs it.  The
 * lock is dropped before the caller does anything, because most of what
 * callers do can sleep and this is a spinlock with interrupts off.
 *
 * The invariant that makes the reference-take safe: the table itself holds a
 * reference on every entry, and an entry is removed from the table under this
 * lock BEFORE that reference is dropped.  So a non-NULL slot, read under the
 * lock, always names a live object.
 *
 * Descriptors here are not all one type -- a slot may hold a real file, a
 * socket, a UNIX socket, an epoll instance, a pipe end, or one of the numeric
 * console markers -- so each kind is held and released through its own
 * counter.  Callers get the raw entry back and dispatch on it as they always
 * have; what changes is only that it cannot die underneath them.
 *
 * A task with no shared descriptor table has no other thread that could close
 * anything, and fds_lock() is a no-op for it.  The reference is still taken,
 * so that callers need no second code path.
 * ------------------------------------------------------------------------ */

/* Take a hold of the kind this entry needs; release it with fdput().
 *
 * Two callers, and the same precondition stated two ways.  fdget() calls it
 * with the table locked, so the table's own reference is what keeps the entry
 * live across the count.  Anyone else must ALREADY hold a reference, and is
 * asking for a second one that outlives the first -- which is what a poller
 * registered on an object's wait queue needs, since the entry stays linked
 * after the scan that put it there has released its hold.  Either way the
 * object is live when the count is taken, and the only failure is an entry
 * that names nothing, which only the UNIX-socket marker can report.
 *
 * Deliberately the LOOKUP hold rather than the descriptor one: for a UNIX
 * socket the descriptor count is what decides when the peer sees a hangup, and
 * a second holder that is not a second descriptor must not move it.  fdput()
 * is the matching release for exactly this reason. */
int fdhold(vfs_file_t *entry)
{
	uint64_t marker = (uint64_t)entry;

	if (marker >= 1 && marker <= 3)
		return 1; /* console stdio marker: no object to hold */
	if (IS_SOCKET_FD(entry)) {
		net_socket_t *s = sock_get(SOCKET_FD_IDX(entry));

		if (!s)
			return 0;
		__atomic_fetch_add(&s->ref_count, 1, __ATOMIC_ACQ_REL);
		return 1;
	}
	if (unix_sock_is(entry))
		return unix_sock_lookup_hold((unix_socket_t *)entry) != NULL;
	if (IS_EPOLL_FD(entry))
		return epoll_tryget(EPOLL_FD_IDX(entry));
	if (pipe_is_end(entry))
		return pipe_end_hold((pipe_end_t *)entry) ? 1 : 0;
	vfs_incref(entry);
	return 1;
}

vfs_file_t *fdget(task_t *task, int fd)
{
	uint64_t flags;
	vfs_file_t *entry;

	if (!task || fd < 0 || fd >= TASK_MAX_FDS)
		return NULL;

	fds_lock(task, &flags);
	entry = task_fd_get(task, (unsigned)fd);
	if (entry && !fdhold(entry))
		entry = NULL;
	fds_unlock(task, flags);
	return entry;
}

/* Release a hold taken by fdget().
 *
 * Not the same as fd_release_entry(), and the difference matters for UNIX
 * sockets: releasing a DESCRIPTOR drops the count that decides when the peer
 * sees a hangup, while releasing a lookup must not.  Using the descriptor
 * release here would hang up a socket that nobody had closed. */
void fdput(vfs_file_t *entry)
{
	uint64_t marker = (uint64_t)entry;

	if (!entry || (marker >= 1 && marker <= 3))
		return;
	if (IS_SOCKET_FD(entry)) {
		sock_close(SOCKET_FD_IDX(entry));
		return;
	}
	if (unix_sock_is(entry)) {
		unix_sock_put_ref((unix_socket_t *)entry);
		return;
	}
	if (IS_EPOLL_FD(entry)) {
		epoll_put(EPOLL_FD_IDX(entry));
		return;
	}
	if (pipe_is_end(entry)) {
		pipe_close_end((pipe_end_t *)entry);
		return;
	}
	vfs_close(entry);
}

/* Copy `src`'s whole descriptor table into `dst`, taking a reference for each
 * entry -- what fork() owes every descriptor the child inherits.
 *
 * One implementation because there were two, and both had the same bug: they
 * read a slot and took its reference as separate steps, so a sibling thread's
 * close() in between released the last reference and the child inherited an
 * entry naming a dead object -- which it released a second time on the way
 * out.
 *
 * Two passes, and the reason is the allocator.  Duplicating a pipe end MAKES
 * one, and the allocator must never run under the descriptor-table lock: it
 * can unmap a slab page and then wait for every processor to acknowledge the
 * shootdown, which a processor spinning for this lock with interrupts off can
 * never do.  So the locked pass takes a HOLD on the end -- which allocates
 * nothing -- and the second pass, with the lock dropped, makes the duplicate
 * and lets the hold go.  The hold is what makes the second pass safe: the end
 * cannot be destroyed between the two.
 *
 * `dst` is not reachable by anything else while this runs -- a child is not
 * scheduled until fork has finished with it -- so only `src` needs locking.
 */
/* Set in a copy's flag byte while its slot holds a pipe end still to be
 * duplicated (the second pass); never seen outside fd_table_copy(). */
#define FD_COPY_PENDING 0x80

static int fd_table_copy(vfs_file_t **dtab, uint8_t *dflags,
			 struct fd_chunk **dext, task_t *src)
{
	uint64_t flags;
	int tries = 0, missing;

	/* The copy's chunks, one for each the source has, made before the
	 * source's table is locked.  A chunk the source grows meanwhile is
	 * caught under the lock and sends this round again; one the
	 * allocator cannot give leaves those descriptors out of the copy,
	 * reported as -ENOMEM (fork goes on without them, as an
	 * out-of-memory fork has always done for a pipe end). */
	for (;;) {
		missing = 0;

		for (unsigned ci = 0; ci < TASK_FD_CHUNKS; ci++)
			if (!dext[ci] &&
			    __atomic_load_n(&task_fd_ext(src)[ci],
					    __ATOMIC_ACQUIRE))
				dext[ci] = kcalloc(1, sizeof(struct fd_chunk));
		fds_lock(src, &flags);
		for (unsigned ci = 0; ci < TASK_FD_CHUNKS; ci++)
			if (task_fd_ext(src)[ci] && !dext[ci])
				missing = 1;
		if (!missing || ++tries >= 3)
			break;
		fds_unlock(src, flags);
	}

	unsigned span = task_fd_span(src);

	for (unsigned i = 0; i < span; i++) {
		uint8_t *dfp;
		vfs_file_t **dslot = fdt_slot(dtab, dext, i, &dfp);
		vfs_file_t *e = task_fd_get(src, i);

		if (!dslot)
			continue; /* no chunk on either side, or none made */
		if (!dfp)
			dfp = &dflags[i];
		*dfp = task_get_fd_flags(src, i) & ~FD_COPY_PENDING;
		*dslot = NULL;
		if (!e)
			continue;
		if (pipe_is_end(e)) {
			if (pipe_end_hold((pipe_end_t *)e)) {
				/* Stands in for the duplicate until the second
				 * pass, and carries the hold that keeps it
				 * alive until then. */
				*dslot = e;
				*dfp |= FD_COPY_PENDING;
			}
			continue;
		}
		*dslot = fd_dup_entry(e);
	}
	fds_unlock(src, flags);

	for (unsigned i = 0; i < span; i++) {
		uint8_t *dfp;
		vfs_file_t **dslot = fdt_slot(dtab, dext, i, &dfp);
		pipe_end_t *held;

		if (!dslot)
			continue;
		if (!dfp)
			dfp = &dflags[i];
		if (!(*dfp & FD_COPY_PENDING))
			continue;
		*dfp &= ~FD_COPY_PENDING;
		held = (pipe_end_t *)*dslot;
		/* A failed duplicate leaves the child without that descriptor,
		 * which is what an out-of-memory fork has always done here --
		 * never a slot naming somebody else's object. */
		*dslot = (vfs_file_t *)pipe_dup_end(held);
		pipe_close_end(held);
	}
	return missing ? -ENOMEM : 0;
}

void fd_table_clone(task_t *dst, task_t *src)
{
	(void)fd_table_copy(dst->fd_table, dst->fd_flags, dst->fd_ext, src);
}

/* exec, after its other threads are gone: a descriptor table still shared is
 * shared with another PROCESS (a clone with CLONE_FILES and not CLONE_THREAD),
 * and the close-on-exec pass and everything the new image does to its table
 * must not reach into that process's.  Give the caller a copy of its own --
 * each file is held again exactly as fork does it -- and let go of the shared
 * one.  `spare' (may be NULL) is a table made beforehand; it is used or freed.
 * 0, or -ENOMEM with nothing changed. */
int files_exec_unshare(task_t *cur, files_struct_t *spare)
{
	files_struct_t *old = cur->files;
	files_struct_t *nf;
	uint64_t flags;

	if (!old || __atomic_load_n(&old->refcount, __ATOMIC_SEQ_CST) <= 1) {
		if (spare)
			kfree(spare); /* never published */
		return 0;
	}
	nf = spare ? spare : files_struct_create();
	if (!nf)
		return -ENOMEM;
	/* A copy that could not take every descriptor is no copy: the
	 * caller would lose descriptors it never closed. */
	if (fd_table_copy(nf->fd_table, nf->fd_flags, nf->fd_ext, cur) != 0) {
		files_struct_put(nf);
		return -ENOMEM;
	}
	/* Under the old table's lock: see fds_lock(). */
	spin_lock_irqsave(&old->lock, &flags);
	__atomic_store_n(&cur->files, nf, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&old->lock, flags);
	files_struct_put(old);
	return 0;
}

/* True for descriptors not backed by a real vfs_file_t: the stdio console dup
 * markers (1-3), pipe ends, epoll instances, and network / UNIX sockets.  These
 * carry no on-disk metadata, so fchmod/fchown/fsync are no-ops on them — and,
 * importantly, their "pointer" must never be dereferenced as a vfs_file_t.
 *
 * EVERY fd syscall that reaches into the VFS has to ask this first.  They did
 * not, and they did not agree with each other about which markers to look for:
 * fstat() checked none of them and took the kernel down on an ordinary fstat of
 * an AF_UNIX socket (0x30009 = UNIX_SOCKET_FD_BASE + 9), lseek() caught the
 * console markers but not sockets, ftruncate() checked nothing at all, and
 * epoll descriptors were absent from this predicate entirely. */
int fd_is_special(vfs_file_t *file)
{
	uint64_t marker = (uint64_t)file;
	if (marker >= 1 && marker <= 3)
		return 1;
	if (unix_sock_is(file))
		return 1;
	if (IS_SOCKET_FD(file))
		return 1;
	if (IS_EPOLL_FD(file))
		return 1;
	if (pipe_is_end(file))
		return 1;
	return 0;
}

int64_t sys_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg)
{
	/* One exit, so the hold taken further down is released on every
	 * path.  The arms that answer before the lookup leave it NULL. */
	vfs_file_t *file = NULL;
	int64_t ret;

	task_t *cur = sched_current();
	if (!cur) {
		ret = -EFAULT;
		goto out;
	}
	if (fd >= TASK_MAX_FDS) {
		ret = -EBADF;
		goto out;
	}

	/* F_GETFD/F_SETFD are per-descriptor-slot flags stored in fd_flags[].
	 * They must still REJECT a descriptor that is not open: programs probe
	 * with fcntl(fd, F_GETFD, 0) == -1 to find out whether a descriptor
	 * exists (a shell does this to decide whether a redirection has to
	 * save the previous descriptor or merely close it afterwards).
	 * Answering "open" for every slot below the table size sent bash down
	 * the save path for a closed fd, where the following F_DUPFD failed
	 * with EBADF and aborted the whole redirection. */
	if (cmd == F_GETFD || cmd == F_SETFD) {
		if (!task_fd_get(cur, (unsigned)fd) &&
		    !task_fd_is_console(cur, fd)) {
			ret = -EBADF;
			goto out;
		}
		if (cmd == F_GETFD)
			/* Masked: FD_STDIO_CLOSED shares this byte and is
			 * kernel-internal, not part of the fd flags POSIX
			 * defines. */
			return (int64_t)(task_get_fd_flags(cur, (unsigned)fd) &
					 FD_CLOEXEC);
		task_set_fd_flags(cur, (unsigned)fd,
				  (uint8_t)((uint32_t)arg & FD_CLOEXEC));
		ret = 0;
		goto out;
	}

	/* memfd seals. */
	if (cmd == F_ADD_SEALS || cmd == F_GET_SEALS) {
		vfs_file_t *sf = fdget(cur, (int)fd);
		unsigned out = 0;
		int r;

		if (!sf) {
			ret = -EBADF;
			goto out;
		}
		if (fd_is_special(sf)) {
			fdput(sf);
			ret = -EINVAL;
			goto out;
		}
		r = devfs_shm_seals(sf, cmd == F_ADD_SEALS, (unsigned)arg, &out);
		fdput(sf);
		ret = r < 0 ? r : (cmd == F_GET_SEALS ? (int64_t)out : 0);
		goto out;
	}

	/* Advisory record locks.  Placed here, ahead of the per-descriptor-type
	 * blocks, because locking is a property of the FILE and applies to any
	 * descriptor that has one -- and because the marker descriptors below
	 * (sockets, epoll, pipes) have no file to lock and must fall through to
	 * their own handling rather than reach this. */
	if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW) {
		/* Held across frlock_fcntl(), which identifies the file by the
		 * inode behind it and can wait for a conflicting lock. */
		vfs_file_t *lf = fdget(cur, (int)fd);
		k_flock_t kfl;
		int fr;

		if (!lf) {
			ret = -EBADF;
			goto out;
		}
		if (fd_is_special(lf)) {
			fdput(lf);
			ret = -EBADF;
			goto out;
		}
		if (!arg || !validate_user_ptr(arg, sizeof(kfl))) {
			fdput(lf);
			ret = -EFAULT;
			goto out;
		}
		if (copy_from_user(&kfl, (void *)arg, sizeof(kfl)) != 0) {
			fdput(lf);
			ret = -EFAULT;
			goto out;
		}
		fr = frlock_fcntl(lf, (int)cmd, &kfl, cur);
		fdput(lf);
		if (fr == 0 && cmd == F_GETLK &&
		    copy_to_user((void *)arg, &kfl, sizeof(kfl)) != 0) {
			ret = -EFAULT;
			goto out;
		}
		ret = fr;
		goto out;
	}

	/* F_DUPFD/F_DUPFD_CLOEXEC: duplicate onto the lowest free descriptor
	 * >= arg.  Handled here, ahead of the per-descriptor-type blocks
	 * below, so it works for EVERY kind of descriptor - sys_dup2 already
	 * knows how to duplicate console markers, sockets, pipes and files.
	 * A shell saves a standard descriptor this way (fcntl(1, F_DUPFD, 10))
	 * before pointing it somewhere else for a builtin, so without this
	 * every redirection in the current shell fails. */
	/* F_DUPFD_QUERY: do the two descriptors name the same open file
	 * description (one made from the other by dup)?  The graphics
	 * library asks this of the device descriptors it is handed, to
	 * share one screen between them; without an answer it assumes
	 * they differ and opens the device again for each. */
	if (cmd == F_DUPFD_QUERY) {
		if ((int64_t)arg < 0 || arg >= TASK_MAX_FDS) {
			ret = -EBADF;
			goto out;
		}
		vfs_file_t *ea = task_fd_get(cur, (unsigned)fd);
		vfs_file_t *eb = task_fd_get(cur, (unsigned)arg);
		int a_open = ea || task_fd_is_console(cur, fd);
		int b_open = eb || task_fd_is_console(cur, arg);
		if (!a_open || !b_open) {
			ret = -EBADF;
			goto out;
		}
		if (fd == arg)
			ret = 1;
		else
			ret = (ea && ea == eb) ? 1 : 0;
		goto out;
	}

	if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
		if ((int64_t)arg < 0 || arg >= task_nofile_limit(cur)) {
			ret = -EINVAL;
			goto out;
		}
		/* Source must be open.  0/1/2 stay open as console markers
		 * even when their fd_table slot is NULL. */
		if (!task_fd_get(cur, (unsigned)fd) &&
		    !task_fd_is_console(cur, fd)) {
			ret = -EBADF;
			goto out;
		}
		int64_t newfd = sys_dup_from(fd, (int)arg);
		if (newfd < 0) {
			ret = newfd;
			goto out;
		}
		/* POSIX: the copy does NOT inherit FD_CLOEXEC; F_DUPFD clears
		 * it (sys_dup_from already did) and F_DUPFD_CLOEXEC sets it. */
		if (cmd == F_DUPFD_CLOEXEC)
			task_set_fd_flags(cur, (unsigned)newfd, FD_CLOEXEC);
		ret = newfd;
		goto out;
	}

	/* Held for the rest of the call: the arms below read the file's flags
	 * and hand it to its own filesystem. */
	file = fdget(cur, (int)fd);

	// Handle console markers: only when fd_table entry is NULL
	if (task_fd_is_console(cur, fd)) {
		if (cmd == F_GETFL) {
			uint32_t fl = (fd == STDIN_FD) ? O_RDONLY : O_WRONLY;
			fl |= (cur->console_flags & O_NONBLOCK);
			ret = fl;
			goto out;
		}
		if (cmd == F_SETFL) {
			cur->console_flags =
				(cur->console_flags & ~O_NONBLOCK) |
				((uint32_t)arg & O_NONBLOCK);
			ret = 0;
			goto out;
		}
		ret = -EINVAL;
		goto out;
	}

	if (!file) {
		ret = -EBADF;
		goto out;
	}

	// Console markers stored in fd_table by dup2 (oldfd+1: 1=stdin, 2=stdout, 3=stderr)
	{
		uintptr_t mv = (uintptr_t)file;
		if (mv >= 1 && mv <= 3) {
			if (cmd == F_GETFL) {
				uint32_t fl = (mv == 1) ? O_RDONLY : O_WRONLY;
				fl |= (cur->console_flags & O_NONBLOCK);
				ret = fl;
				goto out;
			}
			if (cmd == F_SETFL) {
				cur->console_flags =
					(cur->console_flags & ~O_NONBLOCK) |
					((uint32_t)arg & O_NONBLOCK);
				ret = 0;
				goto out;
			}
			ret = -EINVAL;
			goto out;
		}
	}

	// Socket fd markers
	if (IS_SOCKET_FD(file)) {
		int idx = SOCKET_FD_IDX(file);
		ret = sock_fcntl_net(idx, (int)cmd, (unsigned long)arg);
		goto out;
	}

	// UNIX socket fd markers
	if (unix_sock_is(file)) {
		unix_socket_t *us = (unix_socket_t *)file;
		if (!us) {
			ret = -EBADF;
			goto out;
		}
		if (cmd == F_GETFL) {
			uint32_t fl = O_RDWR;
			if (us->nonblock)
				fl |= O_NONBLOCK;
			ret = fl;
			goto out;
		}
		if (cmd == F_SETFL) {
			us->nonblock = ((uint32_t)arg & O_NONBLOCK) ? 1 : 0;
			ret = 0;
			goto out;
		}
		ret = -EINVAL;
		goto out;
	}

	// Epoll fd markers
	if (IS_EPOLL_FD(file)) {
		if (cmd == F_GETFL) {
			ret = O_RDWR;
			goto out;
		}
		ret = -EINVAL;
		goto out;
	}

	if (pipe_is_end(file)) {
		pipe_end_t *end = (pipe_end_t *)file;
		if (cmd == 3) {
			uint32_t fl = end->is_read ? O_RDONLY : O_WRONLY;
			if (end->flags & O_NONBLOCK)
				fl |= O_NONBLOCK;
			ret = fl;
			goto out;
		}
		if (cmd == 4) {
			end->flags = (end->flags & ~O_NONBLOCK) |
				     ((uint32_t)arg & O_NONBLOCK);
			ret = 0;
			goto out;
		}
		if (cmd == F_GETPIPE_SZ) {
			ret = (int64_t)end->pipe->size;
			goto out;
		}
		if (cmd == F_SETPIPE_SZ) {
			ret = pipe_resize(end->pipe, arg);
			goto out;
		}
		ret = -EINVAL;
		goto out;
	}

	if (cmd == 3) { // F_GETFL
		ret = file->flags;
		goto out;
	}
	if (cmd == 4) { // F_SETFL
		/* F_SETFL changes O_APPEND, O_NONBLOCK and O_DIRECT; the
		 * access mode and the creation flags are ignored.  O_DIRECT
		 * is the same flag open() accepts: kept in the file's flags,
		 * where a filesystem that does direct I/O reads it and
		 * F_GETFL reports it.  O_ASYNC (no SIGIO delivery here) and
		 * O_NOATIME are not taken. */
		const uint32_t SETTABLE = O_APPEND | O_NONBLOCK | O_DIRECT;
		file->flags =
			(file->flags & ~SETTABLE) | ((uint32_t)arg & SETTABLE);
		ret = 0;
		goto out;
	}
	ret = -EINVAL;
	goto out;

out:
	if (file)
		fdput(file);
	return ret;
}

// SYS_DUP - duplicate file descriptor
int64_t sys_dup(uint64_t oldfd)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	/* Floor 0, not 3: POSIX defines dup() as "the lowest numbered
	 * available file descriptor", and close(fd)+dup(x) is the classic way
	 * to put x on a standard descriptor. */
	return sys_dup_from(oldfd, 0);
}

/* dup(oldfd) onto the lowest free descriptor >= `from`.  Shared by SYS_DUP
 * and fcntl(F_DUPFD), which differ only in that floor. */
static int64_t sys_dup_from(uint64_t oldfd, int from)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	/* Console-marker shortcut - ONLY when the descriptor really still is
	 * the console.  fds 0-2 are routinely redirected (a shell points
	 * stdout at a pipe for command substitution, then saves and restores
	 * it around a builtin's own redirection); taking this branch on the
	 * fd NUMBER alone duplicated a console marker instead of the pipe, so
	 * the restore handed stdout back to the terminal and the captured
	 * output was lost.  A non-NULL slot falls through to the normal
	 * per-type duplication below. */
	if (task_fd_is_console(cur, oldfd))
		return fd_install_from(cur, (vfs_file_t *)(oldfd + 1), from);

	if (oldfd >= TASK_MAX_FDS || task_fd_get(cur, (unsigned)oldfd) == NULL)
		return -EBADF;

	/* Take the reference BEFORE claiming a slot, so the install step stays
	 * a single locked store (and so a failed install releases cleanly).
	 * Read and reference together, so a sibling thread closing this same
	 * descriptor cannot slip between the two. */
	vfs_file_t *copy = fd_dup_entry_at(cur, (int)oldfd);
	if (!copy)
		return -EBADF; /* closed under us, or a pipe end would not dup */

	/* fd_install_from clears FD_CLOEXEC on the new slot, which is what
	 * POSIX requires of a duplicate — and what a slot recycled from a
	 * close-on-exec descriptor would otherwise have kept, making the copy
	 * vanish across the next exec. */
	int newfd = fd_install_from(cur, copy, from);
	if (newfd < 0) {
		fd_release_entry(copy);
		return newfd;
	}
	return newfd;
}

// SYS_DUP2 - duplicate file descriptor to specific fd
int64_t sys_dup2(uint64_t oldfd, uint64_t newfd)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	if (newfd >= task_nofile_limit(cur))
		return -EBADF;
	if (oldfd == newfd)
		return newfd;

	// POSIX: validate oldfd BEFORE touching newfd — "if oldfd is not a
	// valid file descriptor, the call fails and newfd is not closed".
	// fds 0-2 count as valid even when they hold console markers.
	if (!task_fd_is_console(cur, oldfd) &&
	    (oldfd >= TASK_MAX_FDS || task_fd_get(cur, (unsigned)oldfd) == NULL))
		return -EBADF;

	/* Storage for newfd, past the built-in slots: made now, while
	 * nothing has been changed yet. */
	{
		int rc = fd_ensure_slot(cur, (unsigned)newfd);

		if (rc < 0)
			return rc == -ENOMEM ? -ENOMEM : -EBADF;
	}

	/* Build the duplicate BEFORE closing newfd: a dup that cannot be made
	 * (a pipe end that fails to allocate) must not have destroyed the
	 * descriptor it was going to overwrite.
	 *
	 * Console-marker shortcut - ONLY when the descriptor really still is
	 * the console.  fds 0-2 are routinely redirected (a shell points
	 * stdout at a pipe for command substitution, then saves and restores
	 * it around a builtin's own redirection); taking this branch on the
	 * fd NUMBER alone duplicated a console marker instead of the pipe, so
	 * the restore handed stdout back to the terminal and the captured
	 * output was lost. */
	vfs_file_t *copy;
	if (task_fd_is_console(cur, oldfd)) {
		copy = (vfs_file_t *)(oldfd + 1); /* console stdio marker */
	} else {
		copy = fd_dup_entry_at(cur, (int)oldfd);
		if (!copy)
			return -EBADF;
	}

	// POSIX: dup2 implicitly closes newfd if it is open — INCLUDING fds
	// 0-2.  In a pty session those hold real refcounted vfs files (the
	// pts slave), not console markers; the old `newfd >= 3` guard (there
	// only because sys_close refuses fds 0-2) leaked one slave reference
	// every time a pipeline child dup2'ed a pipe end over its stdio.
	// Enough leaked references kept the slave alive after every process
	// on the pty had exited, the master never saw POLLHUP, and a tmux
	// window that had ever run a pipeline could not close.
	uint64_t lflags = 0;
	fds_lock(cur, &lflags);
	vfs_file_t **nslot = task_fd_slot(cur, (unsigned)newfd);
	if (!nslot) {
		/* Only a table replaced since the storage was made could lose
		 * it, and an unshare of this very thread is the only thing
		 * that replaces it.  Nothing has changed. */
		fds_unlock(cur, lflags);
		fd_release_entry(copy);
		return -EBADF;
	}
	vfs_file_t *old = *nslot;
	*nslot = copy;
	/* POSIX: the copy never inherits FD_CLOEXEC — dup2 always leaves the
	 * flag clear on newfd.  Set only here, AFTER oldfd was validated, so a
	 * failed dup2 (bad oldfd) leaves an open newfd's flags untouched.
	 * Without it a slot that previously held a close-on-exec descriptor
	 * kept the bit and the duplicate disappeared across the next exec. */
	task_set_fd_flags(cur, (unsigned)newfd, 0);
	fds_unlock(cur, lflags);
	/* Released last, and only after the slot already points at the copy:
	 * fd_release_entry can sleep (vfs_close → pagecache flush), so newfd
	 * must never be observable as empty in between. */
	fd_release_entry(old);
	return newfd;
}

// SYS_DUP3 - duplicate file descriptor with flags
int64_t sys_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags)
{
	if (oldfd == newfd)
		return -EINVAL;
	int64_t r = sys_dup2(oldfd, newfd);
	if (r >= 0) {
		task_t *c = sched_current();
		if (c)
			task_set_fd_flags(c, (unsigned)newfd,
					  (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
	}
	return r;
}

#define CLOSE_RANGE_UNSHARE (1U << 1)
#define CLOSE_RANGE_CLOEXEC (1U << 2)

/* close_range(first, last, flags): every open descriptor in [first, last]
 * closed, or with CLOSE_RANGE_CLOEXEC marked close-on-exec instead.  With
 * CLOSE_RANGE_UNSHARE a table shared with other threads becomes the
 * caller's own copy first (as unshare(CLONE_FILES)), so only the caller's
 * descriptors are affected. */
int64_t sys_close_range(uint64_t first, uint64_t last, uint64_t flags)
{
	task_t *cur = sched_current();
	unsigned span;

	if (!cur)
		return -EFAULT;
	if (flags & ~(uint64_t)(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC))
		return -EINVAL;
	if ((uint32_t)first > (uint32_t)last)
		return -EINVAL;
	first = (uint32_t)first;
	last = (uint32_t)last;
	if (flags & CLOSE_RANGE_UNSHARE) {
		int rc = files_exec_unshare(cur, NULL);

		if (rc < 0)
			return rc;
	}

	span = task_fd_span(cur);
	if (last >= span)
		last = span - 1;
	for (uint64_t fd = first; fd <= last; fd++) {
		if (flags & CLOSE_RANGE_CLOEXEC) {
			uint64_t lf = 0;

			fds_lock(cur, &lf);
			if (task_fd_get(cur, (unsigned)fd) ||
			    task_fd_is_console(cur, fd))
				task_set_fd_flags(
					cur, (unsigned)fd,
					task_get_fd_flags(cur, (unsigned)fd) |
						FD_CLOEXEC);
			fds_unlock(cur, lf);
			continue;
		}
		if (!task_fd_get(cur, (unsigned)fd) &&
		    !task_fd_is_console(cur, fd))
			continue;
		/* Each one as close() would, for its record locks and its
		 * socket shutdown; one another thread closed first is simply
		 * gone already. */
		(void)sys_close(fd);
	}
	return 0;
}
