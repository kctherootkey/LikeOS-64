// LikeOS -- the paths a task keeps and its filesystem context (see
// task_path.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/task_path.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h> /* errno values */
#include <kernel/mm/memory.h>
#include <kernel/uapi/bug.h>

/* Every task's pointers -- its own three paths, its fs_struct pointer -- and
 * the paths inside every fs_struct change under this one lock (rarely: chdir,
 * chroot, exec, clone, exit), and a reader takes its reference under it.  A
 * leaf: nothing is taken inside it, and nothing is allocated or freed under
 * it.  The task-list lock may be held around it (mount.c's busy check,
 * task_fs_shared_outside). */
static spinlock_t g_task_path_lock = SPINLOCK_INIT("task_path");

struct task_path *task_path_new(const char *s)
{
	unsigned long len = 0;
	struct task_path *p;

	while (s[len])
		len++;
	if (len >= VFS_MAX_PATH)
		return NULL; /* (no caller makes one: paths come from buffers) */
	p = (struct task_path *)kalloc(sizeof(*p) + len + 1);
	if (!p)
		return NULL;
	p->refs = 1;
	p->len = len;
	mm_memcpy(p->s, s, len + 1);
	return p;
}

void task_path_put(struct task_path *p)
{
	if (!p)
		return;
	long left = __atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL);

	WARN_ON(left < 0);
	if (left == 0)
		kfree(p);
}

static void task_path_get(struct task_path *p)
{
	if (p)
		__atomic_add_fetch(&p->refs, 1, __ATOMIC_ACQ_REL);
}

/* Where `t's path `kind' lives: the shared context when it has one, its own
 * fields otherwise.  Under g_task_path_lock (the `fs' pointer may be set or
 * cleared meanwhile otherwise). */
static struct task_path **task_path_slot(struct task *t,
					 enum task_path_kind kind)
{
	switch (kind) {
	case TASK_PATH_CWD:
		return t->fs ? &t->fs->cwd : &t->fs_cwd;
	case TASK_PATH_ROOT:
		return t->fs ? &t->fs->root : &t->fs_root;
	default:
		return &t->fs_exe;
	}
}

/* (Own path: only the task itself replaces it, so the pointer read here stays
 * valid for as long as the task uses the string.) */
const char *task_exe(const struct task *t)
{
	const struct task_path *p =
		t ? __atomic_load_n(&t->fs_exe, __ATOMIC_ACQUIRE) : NULL;

	return p ? p->s : "";
}

int task_in_chroot(struct task *t)
{
	uint64_t fl;
	int jailed;

	if (!t)
		return 0;
	/* chroot("/") stores no root, so a root that is set is never empty:
	 * whether there is one is the whole answer.
	 *
	 * The caller's own context needs no lock: only the task itself sets
	 * or drops its `fs' pointer, so the context it names stays alive, and
	 * the root in it is one pointer whose value alone is asked.  Every
	 * open, stat and access asks this; the global lock taken for it was
	 * a line every processor's path lookups bounced between them. */
	if (t == sched_current()) {
		struct fs_struct *fs = __atomic_load_n(&t->fs, __ATOMIC_ACQUIRE);

		return __atomic_load_n(fs ? &fs->root : &t->fs_root,
				       __ATOMIC_ACQUIRE) != NULL;
	}
	spin_lock_irqsave(&g_task_path_lock, &fl);
	jailed = *task_path_slot(t, TASK_PATH_ROOT) != NULL;
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	return jailed;
}

struct task_path *task_path_ref(struct task *t, enum task_path_kind kind)
{
	struct task_path *p;
	uint64_t fl;

	if (!t)
		return NULL;
	spin_lock_irqsave(&g_task_path_lock, &fl);
	p = *task_path_slot(t, kind);
	task_path_get(p);
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	return p;
}

void task_path_set(struct task *t, enum task_path_kind kind,
		   struct task_path *np)
{
	struct task_path **slot, *old;
	uint64_t fl;

	spin_lock_irqsave(&g_task_path_lock, &fl);
	slot = task_path_slot(t, kind);
	old = *slot;
	__atomic_store_n(slot, np, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	task_path_put(old);
}

void task_paths_clear(struct task *child)
{
	child->fs_cwd = NULL;
	child->fs_root = NULL;
	child->fs_exe = NULL;
	child->fs = NULL;
}

int task_fs_prepare(struct task *parent, struct fs_struct *spare)
{
	uint64_t fl;

	/* Only the parent itself makes its context a shared one, and it is
	 * the caller: whether it already is cannot change under us. */
	if (parent->fs) {
		if (spare)
			kfree(spare); /* never published */
		return 0;
	}
	if (!spare)
		return -ENOMEM;
	/* The caller's own paths and mask MOVE into it: from here on the
	 * shared record is the only one, for the parent as for every task
	 * that will share it. */
	spare->refs = 1;
	spin_lock_irqsave(&g_task_path_lock, &fl);
	spare->cwd = parent->fs_cwd;
	spare->root = parent->fs_root;
	spare->umask = parent->umask & 0777;
	parent->fs_cwd = NULL;
	parent->fs_root = NULL;
	__atomic_store_n(&parent->fs, spare, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	return 0;
}

void task_paths_fork(struct task *child, struct task *parent, int share)
{
	/* The parent is the calling task: its own pointers hold still, but a
	 * shared context's paths may be replaced by another of its threads at
	 * any moment, so they are read, and referenced, under the lock.  The
	 * child may already be visible to readers (elf_exec), hence the lock
	 * on its side too. */
	struct task_path *c = NULL, *r = NULL, *e = NULL;
	struct task_path *oc, *or_, *oe;
	struct fs_struct *fs = NULL;
	uint32_t mask = 0022;
	uint64_t fl;

	spin_lock_irqsave(&g_task_path_lock, &fl);
	if (parent) {
		e = parent->fs_exe;
		task_path_get(e);
		if (share && parent->fs) {
			fs = parent->fs;
			fs->refs++;
		} else {
			c = *task_path_slot(parent, TASK_PATH_CWD);
			r = *task_path_slot(parent, TASK_PATH_ROOT);
			task_path_get(c);
			task_path_get(r);
			mask = parent->fs ? parent->fs->umask : parent->umask;
		}
	}
	WARN_ON(share && !fs); /* task_fs_prepare() was not called */
	oc = child->fs_cwd;
	or_ = child->fs_root;
	oe = child->fs_exe;
	__atomic_store_n(&child->fs_cwd, c, __ATOMIC_RELEASE);
	__atomic_store_n(&child->fs_root, r, __ATOMIC_RELEASE);
	__atomic_store_n(&child->fs_exe, e, __ATOMIC_RELEASE);
	if (!fs)
		child->umask = mask & 0777;
	__atomic_store_n(&child->fs, fs, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	task_path_put(oc);
	task_path_put(or_);
	task_path_put(oe);
}

/* Drop a reference on a shared context; the last one takes its paths with
 * it.  Called with no lock held: every task that pointed here has cleared
 * its pointer under the lock before letting go, so once the count reaches
 * zero nobody can find the record any more. */
static void fs_struct_put(struct fs_struct *fs)
{
	long left;
	uint64_t fl;

	if (!fs)
		return;
	spin_lock_irqsave(&g_task_path_lock, &fl);
	left = --fs->refs;
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	WARN_ON(left < 0);
	if (left != 0)
		return;
	task_path_put(fs->cwd);
	task_path_put(fs->root);
	kfree(fs);
}

void task_fs_exit(struct task *t)
{
	struct task_path *c, *r;
	struct fs_struct *fs;
	uint64_t fl;

	if (!t)
		return;
	spin_lock_irqsave(&g_task_path_lock, &fl);
	fs = t->fs;
	c = t->fs_cwd;
	r = t->fs_root;
	t->fs = NULL;
	t->fs_cwd = NULL;
	t->fs_root = NULL;
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	task_path_put(c);
	task_path_put(r);
	fs_struct_put(fs);
}

void task_fs_unshare(struct task *t)
{
	struct task_path *c, *r, *oc, *or_;
	struct fs_struct *fs;
	uint64_t fl;

	if (!t)
		return;
	spin_lock_irqsave(&g_task_path_lock, &fl);
	fs = t->fs;
	if (!fs) {
		spin_unlock_irqrestore(&g_task_path_lock, fl);
		return;
	}
	c = fs->cwd;
	r = fs->root;
	task_path_get(c);
	task_path_get(r);
	/* Unused while the context was shared (task_fs_prepare() moved them
	 * into it); dropped below should anything have been left. */
	oc = t->fs_cwd;
	or_ = t->fs_root;
	t->umask = fs->umask & 0777;
	__atomic_store_n(&t->fs_cwd, c, __ATOMIC_RELEASE);
	__atomic_store_n(&t->fs_root, r, __ATOMIC_RELEASE);
	__atomic_store_n(&t->fs, NULL, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	WARN_ON_ONCE(oc || or_);
	task_path_put(oc);
	task_path_put(or_);
	fs_struct_put(fs);
}

void task_paths_release(struct task *t)
{
	struct task_path *e;
	uint64_t fl;

	if (!t)
		return;
	task_fs_exit(t);
	spin_lock_irqsave(&g_task_path_lock, &fl);
	e = t->fs_exe;
	t->fs_exe = NULL;
	spin_unlock_irqrestore(&g_task_path_lock, fl);
	task_path_put(e);
}

int task_fs_shared_outside(struct task *t)
{
	struct task *ldr;
	long inside = 0, refs;
	uint64_t fl, pfl;

	if (!t || !t->fs)
		return 0;
	ldr = t->group_leader ? t->group_leader : t;
	/* Every task of this process still holding the record -- running
	 * threads and those on their way out that have not let go of it yet --
	 * against the number of holders.  More holders than that: another
	 * process holds it too.  (A thread being created this very moment
	 * holds it before it is listed, and reads as an outsider: the exec
	 * then merely runs unprivileged, the safe way to be wrong.) */
	spin_lock_irqsave(&g_task_list_lock, &fl);
	spin_lock_irqsave(&g_task_path_lock, &pfl);
	for (struct task *o = sched_task_list_first_locked(); o; o = o->next)
		if ((o == ldr || o->group_leader == ldr) && o->fs == t->fs)
			inside++;
	refs = t->fs->refs;
	spin_unlock_irqrestore(&g_task_path_lock, pfl);
	spin_unlock_irqrestore(&g_task_list_lock, fl);
	return refs > inside;
}

uint32_t task_umask(struct task *t)
{
	/* The caller's own: its context cannot go away under it. */
	if (!t)
		return 0022u;
	if (t->fs)
		return __atomic_load_n(&t->fs->umask, __ATOMIC_RELAXED) & 0777;
	return t->umask & 0777;
}

uint32_t task_set_umask(struct task *t, uint32_t mask)
{
	uint32_t *slot;

	if (!t)
		return 0022u;
	/* One exchange, so two threads setting it at once each get back the
	 * mask the other replaced, never the same old value twice. */
	slot = t->fs ? &t->fs->umask : &t->umask;
	return __atomic_exchange_n(slot, mask & 0777, __ATOMIC_RELAXED) & 0777;
}
