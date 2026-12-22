// LikeOS -- the paths a task keeps: working directory, chroot root and the
// executable it runs; and the filesystem context the first two belong to.
//
// Each path is an immutable, reference-counted string (struct task_path) that
// the task points to; a NULL pointer means the default ("/" for the working
// directory, none for the root and the executable).  Changing one makes a new
// string and swaps the pointer.  A path is up to VFS_MAX_PATH bytes, and
// keeping three of them inside every task_t would make each one 12 KB larger.
//
// The working directory, the root and the file-mode creation mask make up
// the task's FILESYSTEM CONTEXT.  Tasks created with CLONE_FS -- every thread
// pthread_create() makes -- share one (struct fs_struct, counted): a chdir(),
// chroot() or umask() in any of them is seen by all.  A task that shares with
// nobody keeps the three in its own task_t (fs_cwd, fs_root, umask) and has no
// fs_struct; the first CLONE_FS moves them into one.  fork() and a clone
// without CLONE_FS give the child a copy of the creator's context, whichever
// form that is in.  The executable path is always the task's own.
//
// Who may read what:
//   - a working directory or root is read as a counted reference, by its own
//     task too: task_path_ref(), dropped with task_path_put().  Another
//     thread sharing the context may replace the string at any moment, so
//     there is no such thing as a borrowed pointer to one.  Whether a task is
//     jailed at all is task_in_chroot();
//   - the executable path a task reads for itself with task_exe(), no lock
//     and no reference: only the task itself replaces it; anybody else takes
//     a reference as above;
//   - the umask is task_umask()/task_set_umask() (sched.h), for the calling
//     task.
// The pointers -- a task's own three, its fs_struct pointer and what is in
// the fs_struct -- change under one spinlock (task_path_set, clone, the
// teardown); no allocation is made under it.  task_path_new() allocates
// (kalloc) and may fail: its callers (chdir, chroot, exec) fail with ENOMEM
// before changing anything.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_TASK_PATH_H
#define KERNEL_KE_TASK_PATH_H

#include <kernel/uapi/types.h>

struct task;

struct task_path {
	long refs;
	unsigned long len; /* strlen(s) */
	char s[]; /* NUL-terminated, never changed once made */
};

/* A filesystem context shared by CLONE_FS (see above).  `refs' counts the
 * tasks pointing at it; the paths are references of their own.  Everything
 * in it is read and changed under the task-path lock, except the umask, which
 * is one word changed atomically. */
struct fs_struct {
	long refs;
	struct task_path *cwd; /* NULL: "/" */
	struct task_path *root; /* NULL: no jail */
	uint32_t umask;
};

enum task_path_kind {
	TASK_PATH_CWD = 0,
	TASK_PATH_ROOT = 1,
	TASK_PATH_EXE = 2,
};

/* A new string holding `s' (one reference), or NULL: no memory. */
struct task_path *task_path_new(const char *s);
/* Drop a reference; NULL is fine. */
void task_path_put(struct task_path *p);

/* The string of a reference, or `dflt' for none. */
static inline const char *task_path_str(const struct task_path *p,
					const char *dflt)
{
	return p ? p->s : dflt;
}

/* The calling task's own executable ("" when none). */
const char *task_exe(const struct task *t);

/* Whether `t' (the caller, or a task the caller holds) is confined by
 * chroot(). */
int task_in_chroot(struct task *t);

/* Any task's path `kind', its own included, as a counted reference
 * (task_path_put it), or NULL when it has none.  The task_t must stay valid
 * for the call (the caller's own hold on it, or the task-list lock). */
struct task_path *task_path_ref(struct task *t, enum task_path_kind kind);

/* Replace the path `kind' of `t' -- the calling task, or one whose creator
 * is still setting it up -- with `np' (whose reference passes to the task;
 * NULL: back to the default).  The old one is dropped.  A working directory
 * or root shared with other tasks (CLONE_FS) changes for all of them. */
void task_path_set(struct task *t, enum task_path_kind kind,
		   struct task_path *np);

/* fork/clone: right after the task_t copy, forget the parent's pointers
 * (nothing is held yet, so a creation that fails has nothing to give back).
 * Then, before the child can be seen, task_fs_prepare() for a CLONE_FS child
 * makes sure the creator's context is a shared one (`spare' is a
 * zero-filled fs_struct the caller allocated beforehand; it is used or
 * freed): -ENOMEM only when there was none to use.  Once the child can no
 * longer fail, task_paths_fork() gives it its references: the creator's
 * context (share != 0) or a copy of its paths and mask, and the executable.
 * Neither of the last two allocates. */
void task_paths_clear(struct task *child);
int task_fs_prepare(struct task *parent, struct fs_struct *spare);
void task_paths_fork(struct task *child, struct task *parent, int share);

/* A task giving up its filesystem context (its exit, once nothing of it
 * resolves paths any more): the shared one is dropped, its own paths too.
 * The executable path stays until the task_t goes.  Idempotent. */
void task_fs_exit(struct task *t);
/* unshare(CLONE_FS): `t' (the caller) leaves a shared context with its own
 * copy of the working directory, root and umask.  Nothing to do for a task
 * that has its own already.  Allocates nothing. */
void task_fs_unshare(struct task *t);
/* The task_t is going away: drop everything left.  Idempotent. */
void task_paths_release(struct task *t);

/* Whether `t's filesystem context is shared with a task outside its own
 * process -- a CLONE_FS child that is a process of its own, or the process
 * that made this one so.  An exec that would raise the ids of such a process
 * does not (exec.c): the other process could move its root or working
 * directory under the privileged image. */
int task_fs_shared_outside(struct task *t);

#endif /* KERNEL_KE_TASK_PATH_H */
