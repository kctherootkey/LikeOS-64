/* LikeOS POSIX shared memory objects — see kernel/mm/shm.h.
 *
 * Locking: one spinlock covers the table and every object's fields.  Nothing is
 * allocated or freed while it is held — the page array is large enough to take
 * the slab's big-allocation path, which does a cross-CPU TLB shootdown, and
 * that cannot run with interrupts disabled.  So:
 *
 *   - resizes claim the object with its `resizing` flag, drop the lock, do all
 *     allocation, then re-take the lock only to install the result;
 *   - teardown detaches the storage under the lock and frees it afterwards.
 *
 * Reading obj->pages unlocked during a resize is safe because `resizing`
 * excludes the only other writer.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/mm/shm.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/slab.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/cred.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/syscalls.h>
#include <kernel/fs/file.h>
#include <kernel/fs/devfs.h>

/* The object table: chunks of SHM_CHUNK descriptors, the first
 * g_shm_nchunks of them published (in order, under g_shm_lock), never
 * freed -- so a descriptor pointer stays valid, and an id (index + 1) names
 * the same slot, for good. */
static shm_object_t *g_shm_chunks[SHM_MAX_OBJECTS / SHM_CHUNK];
static int g_shm_nchunks;
static spinlock_t g_shm_lock;
static int g_shm_ready;
static unsigned long g_shm_next_ino = 1;

void shm_init(void)
{
	if (g_shm_ready)
		return;
	spinlock_init(&g_shm_lock, "shm");
	g_shm_ready = 1;
}

unsigned long shm_max_pages(void)
{
	unsigned long ram = (unsigned long)mm_get_usable_pages();
	unsigned long cap = (unsigned long)(SHM_MAX_BYTES / PAGE_SIZE);

	return ram && ram < cap ? ram : cap;
}

/* Descriptors there are to look at. */
static int shm_nslots(void)
{
	return __atomic_load_n(&g_shm_nchunks, __ATOMIC_ACQUIRE) * SHM_CHUNK;
}

/* Descriptor `i' (below shm_nslots()). */
static shm_object_t *shm_slot(int i)
{
	shm_object_t *c = __atomic_load_n(&g_shm_chunks[i / SHM_CHUNK],
					  __ATOMIC_ACQUIRE);

	return &c[i % SHM_CHUNK];
}

/* Another chunk of descriptors, allocated with no lock held and published
 * under it.  0 when there is room now, -ENOMEM when there is none. */
static int shm_table_grow(void)
{
	int seen = shm_nslots() / SHM_CHUNK;
	shm_object_t *c;
	uint64_t f;

	if (seen >= SHM_MAX_OBJECTS / SHM_CHUNK)
		return -ENOMEM;
	c = (shm_object_t *)kcalloc(SHM_CHUNK, sizeof(*c));
	if (!c)
		return -ENOMEM;
	spin_lock_irqsave(&g_shm_lock, &f);
	if (g_shm_nchunks == seen) {
		__atomic_store_n(&g_shm_chunks[seen], c, __ATOMIC_RELEASE);
		__atomic_store_n(&g_shm_nchunks, seen + 1, __ATOMIC_RELEASE);
		c = NULL;
	}
	spin_unlock_irqrestore(&g_shm_lock, f);
	kfree(c); /* NULL, or somebody else grew it first */
	return 0;
}

static int shm_name_eq(const shm_object_t *o, const char *name)
{
	int i = 0;

	for (; i < SHM_NAME_MAX && o->name[i] && name[i]; i++)
		if (o->name[i] != name[i])
			return 0;
	return (i < SHM_NAME_MAX) && o->name[i] == '\0' && name[i] == '\0';
}

/* Caller holds g_shm_lock. */
static shm_object_t *shm_find_locked(const char *name)
{
	int n = shm_nslots();

	for (int i = 0; i < n; i++) {
		shm_object_t *o = shm_slot(i);
		if (o->in_use && !o->unlinked && shm_name_eq(o, name))
			return o;
	}
	return NULL;
}

/* Caller holds g_shm_lock.  Detaches the storage and hands it back so the
 * caller can release it after unlocking. */
static uint64_t *shm_detach_locked(shm_object_t *obj, unsigned long *n_out)
{
	uint64_t *p = obj->pages;

	*n_out = obj->npages;
	obj->pages = NULL;
	obj->npages = 0;
	obj->size = 0;
	obj->in_use = 0;
	obj->unlinked = 0;
	obj->resizing = 0;
	obj->name[0] = '\0';
	return p;
}

/* Called with the lock DROPPED. */
static void shm_free_detached(uint64_t *pages, unsigned long n)
{
	if (!pages)
		return;
	for (unsigned long i = 0; i < n; i++)
		if (pages[i]) {
			mm_free_physical_page(pages[i]);
			mm_shmem_account(-1);
		}
	kfree(pages);
}

shm_object_t *shm_lookup_get(const char *name)
{
	shm_object_t *o;
	uint64_t f;

	if (!name || !*name)
		return NULL;
	shm_init();
	spin_lock_irqsave(&g_shm_lock, &f);
	o = shm_find_locked(name);
	if (o)
		o->refs++;
	spin_unlock_irqrestore(&g_shm_lock, f);
	return o;
}

shm_object_t *shm_create_get(const char *name, unsigned mode)
{
	shm_object_t *o = NULL;
	task_t *cur = sched_current();
	uint64_t f;
	int n;

	if (!name || !*name)
		return NULL;
	shm_init();
	for (;;) {
		int slots;

		spin_lock_irqsave(&g_shm_lock, &f);
		if (shm_find_locked(name)) {
			spin_unlock_irqrestore(&g_shm_lock, f);
			return NULL; /* caller reports EEXIST */
		}
		slots = shm_nslots();
		for (int i = 0; i < slots; i++) {
			if (!shm_slot(i)->in_use) {
				o = shm_slot(i);
				break;
			}
		}
		if (o)
			break;
		spin_unlock_irqrestore(&g_shm_lock, f);
		/* Full: more descriptors, made with no lock held. */
		if (shm_table_grow() < 0)
			return NULL; /* table full */
	}

	n = 0;
	while (name[n] && n < SHM_NAME_MAX - 1) {
		o->name[n] = name[n];
		n++;
	}
	o->name[n] = '\0';
	/* Decided with the name, under the same lock: a memfd or a POSIX
	 * object is never one. */
	o->sysv = n > 5 && o->name[0] == 's' && o->name[1] == 'y' &&
		  o->name[2] == 's' && o->name[3] == 'v' && o->name[4] == '.';
	o->in_use = 1;
	o->unlinked = 0;
	o->resizing = 0;
	o->refs = 1;
	o->size = 0;
	o->npages = 0;
	o->pages = NULL;
	o->mode = mode & 0777;
	o->uid = cur ? cur->cred.euid : 0;
	o->gid = cur ? cur->cred.egid : 0;
	/* The slot may have been a sealed memfd before: its seals must not
	 * outlive it, or this object could never be given a size. */
	o->seals = 0;
	o->sealable = 0;
	o->ino = g_shm_next_ino++;
	spin_unlock_irqrestore(&g_shm_lock, f);
	return o;
}

void shm_put(shm_object_t *obj)
{
	uint64_t *dead = NULL;
	unsigned long dead_n = 0;
	uint64_t f;

	if (!obj)
		return;
	spin_lock_irqsave(&g_shm_lock, &f);
	if (obj->refs > 0)
		obj->refs--;
	/* Name gone and last user departed: nothing can reach it again. */
	if (obj->refs == 0 && obj->unlinked)
		dead = shm_detach_locked(obj, &dead_n);
	spin_unlock_irqrestore(&g_shm_lock, f);
	shm_free_detached(dead, dead_n);
}

void shm_get(shm_object_t *obj)
{
	uint64_t f;

	if (!obj)
		return;
	spin_lock_irqsave(&g_shm_lock, &f);
	obj->refs++;
	spin_unlock_irqrestore(&g_shm_lock, f);
}

int shm_unlink_name(const char *name)
{
	shm_object_t *o;
	uint64_t *dead = NULL;
	unsigned long dead_n = 0;
	uint64_t f;

	if (!name || !*name)
		return -EINVAL;
	shm_init();
	spin_lock_irqsave(&g_shm_lock, &f);
	o = shm_find_locked(name);
	if (!o) {
		spin_unlock_irqrestore(&g_shm_lock, f);
		return -ENOENT;
	}
	/* The name goes now; the memory stays until the last holder drops it.
	 * Creating an object and unlinking it immediately is the normal idiom —
	 * it is what stops anything being left behind if the process dies — so
	 * an unlinked object has to keep working for everyone still holding it. */
	o->unlinked = 1;
	o->name[0] = '\0';
	if (o->refs == 0)
		dead = shm_detach_locked(o, &dead_n);
	spin_unlock_irqrestore(&g_shm_lock, f);
	shm_free_detached(dead, dead_n);
	return 0;
}

/* What a resize is for: */
enum shm_resize {
	SHM_SET, /* the object is to have this size */
	SHM_ROOM, /* only room for that many bytes, the size stays */
};

/* The bytes from `from' to `to' read as zeros from now on: they were behind the
 * end of the object, whose pages stay when it gets smaller. */
static void shm_zero(shm_object_t *obj, unsigned long from, unsigned long to)
{
	while (from < to) {
		unsigned long off = from % PAGE_SIZE;
		unsigned long n = PAGE_SIZE - off;
		uint64_t phys = shm_page_phys(obj, from / PAGE_SIZE);

		if (n > to - from)
			n = to - from;
		if (phys)
			mm_memset((uint8_t *)phys_to_virt(phys) + off, 0, n);
		from += n;
	}
}

static int shm_resize(shm_object_t *obj, unsigned long size,
		      enum shm_resize what)
{
	unsigned long want, have, i;
	unsigned long was;
	uint64_t *np = NULL, *old_pages = NULL;
	uint64_t f;
	int rc = 0;

	if (!obj)
		return -EINVAL;
	if (size > SHM_MAX_BYTES)
		return -ENOMEM;
	want = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	if (want > shm_max_pages())
		return -ENOMEM;

	spin_lock_irqsave(&g_shm_lock, &f);
	if (!obj->in_use) {
		spin_unlock_irqrestore(&g_shm_lock, f);
		return -EINVAL;
	}
	while (obj->resizing) { /* somebody else's turn: soon over */
		spin_unlock_irqrestore(&g_shm_lock, f);
		sched_yield_in_kernel();
		spin_lock_irqsave(&g_shm_lock, &f);
	}
	/* Shrinking only changes the reported length; the pages stay put until
	 * the object is destroyed.
	 *
	 * Freeing them here would be a use-after-free waiting to happen: the
	 * object's reference count tracks open HANDLES, not mappings (a mapping
	 * pins the same vfs_file the descriptor does), so there is no reliable
	 * way to tell from here whether some address space is still pointing at
	 * the tail.  Holding the memory until the object goes costs a little
	 * space in a case nothing does on purpose, and is always safe. */
	if (want <= obj->npages) {
		was = obj->size;
		if (what == SHM_ROOM || size >= was) {
			if (what == SHM_SET)
				obj->size = size;
			spin_unlock_irqrestore(&g_shm_lock, f);
			return 0;
		}
		obj->size = size;
		obj->resizing = 1;
		spin_unlock_irqrestore(&g_shm_lock, f);
		shm_zero(obj, size, was);
		goto out;
	}
	obj->resizing = 1;
	have = obj->npages;
	spin_unlock_irqrestore(&g_shm_lock, f);

	/* ---- unlocked from here; `resizing` keeps other resizers out ---- */
	np = (uint64_t *)kalloc(want * sizeof(uint64_t));
	if (!np) {
		rc = -ENOMEM;
		goto out;
	}
	for (i = 0; i < want; i++)
		np[i] = 0;

	/* No memory is committed here.  A slot stays empty until the first
	 * access to that page faults it in (shm_fault_page()), zeroed -- the
	 * contents an object starts with are zeros either way.  A segment is
	 * typically sized for the largest thing it may ever hold and written
	 * only as far as it needs; allocating, zeroing and mapping all of it
	 * up front cost a frame's worth of pages for every frame a video sink
	 * sent, and memory nobody touched for everything else.
	 *
	 * The existing entries are carried over under the lock: a fault may be
	 * filling a slot of the old array right now, and a copy taken without
	 * the lock would lose that page. */
	spin_lock_irqsave(&g_shm_lock, &f);
	for (i = 0; i < have; i++)
		np[i] = obj->pages ? obj->pages[i] : 0;
	old_pages = obj->pages;
	obj->pages = np;
	obj->npages = want;
	if (what == SHM_SET)
		obj->size = size;
	obj->resizing = 0;
	spin_unlock_irqrestore(&g_shm_lock, f);
	if (old_pages)
		kfree(old_pages); /* the array only; its pages moved to np */
	return 0;

out:
	spin_lock_irqsave(&g_shm_lock, &f);
	obj->resizing = 0;
	spin_unlock_irqrestore(&g_shm_lock, f);
	return rc;
}

int shm_set_size(shm_object_t *obj, unsigned long size)
{
	return shm_resize(obj, size, SHM_SET);
}

int shm_reserve(shm_object_t *obj, unsigned long bytes)
{
	return shm_resize(obj, bytes, SHM_ROOM);
}

void shm_written_to(shm_object_t *obj, unsigned long end)
{
	uint64_t f;

	spin_lock_irqsave(&g_shm_lock, &f);
	if (end > obj->size && end <= obj->npages * PAGE_SIZE)
		obj->size = end;
	spin_unlock_irqrestore(&g_shm_lock, f);
}

uint64_t shm_page_phys(shm_object_t *obj, unsigned long index)
{
	uint64_t p = 0;
	uint64_t f;

	if (!obj)
		return 0;
	spin_lock_irqsave(&g_shm_lock, &f);
	if (obj->pages && index < obj->npages)
		p = obj->pages[index];
	spin_unlock_irqrestore(&g_shm_lock, f);
	return p;
}

/* The page at `index', allocated on first use.
 *
 * The demand-fault path of a shared-memory mapping calls this for each page
 * the first time an address space touches it (the mapping is a lazy device
 * mapping: see mmap.c).  The first access by ANY sharer allocates the page;
 * everyone after that gets the same one.  Past the object's pages it
 * refuses, and the access is a genuine fault.
 *
 * The page is taken with the lock dropped -- the allocator has its own --
 * and installed only if the slot is still empty; a sharer that raced and
 * lost gives its page back. */
uint64_t shm_fault_page(void *o, uint64_t index)
{
	shm_object_t *obj = (shm_object_t *)o;
	uint64_t p, mine;
	uint64_t f;

	if (!obj)
		return 0;
	spin_lock_irqsave(&g_shm_lock, &f);
	if (!obj->in_use || !obj->pages || index >= obj->npages) {
		spin_unlock_irqrestore(&g_shm_lock, f);
		return 0;
	}
	p = obj->pages[index];
	spin_unlock_irqrestore(&g_shm_lock, f);
	if (p)
		return p;

	mine = mm_allocate_physical_page();
	if (!mine)
		return 0;
#if DEBUG
	/* A debug build hands pages out poisoned, not zeroed. */
	mm_memset(phys_to_virt(mine), 0, PAGE_SIZE);
#endif

	spin_lock_irqsave(&g_shm_lock, &f);
	if (obj->in_use && obj->pages && index < obj->npages) {
		p = obj->pages[index];
		if (!p) {
			obj->pages[index] = mine;
			p = mine;
			mine = 0;
		}
	} else {
		p = 0;
	}
	spin_unlock_irqrestore(&g_shm_lock, f);
	if (mine)
		mm_free_physical_page(mine);
	else if (p)
		mm_shmem_account(1); /* ours went in */
	return p;
}

int shm_enumerate(unsigned idx, char *name, size_t cap)
{
	unsigned seen = 0;
	int found = 0;
	uint64_t f;

	if (!name || cap == 0)
		return 0;
	shm_init();
	spin_lock_irqsave(&g_shm_lock, &f);
	int slots = shm_nslots();

	for (int i = 0; i < slots; i++) {
		shm_object_t *o = shm_slot(i);
		if (!o->in_use || o->unlinked)
			continue;
		if (seen == idx) {
			size_t n = 0;
			while (o->name[n] && n < cap - 1) {
				name[n] = o->name[n];
				n++;
			}
			name[n] = '\0';
			found = 1;
			break;
		}
		seen++;
	}
	spin_unlock_irqrestore(&g_shm_lock, f);
	return found;
}

/* ================= System V IPC view ================================= */

/* SysV segments live in the same table under a synthesised name, so a segment
 * created either way is the same object and `ls /dev/shm` shows both. */
static void shm_sysv_name(int key, char *out, size_t cap)
{
	static const char pfx[] = "sysv.";
	unsigned long v = (unsigned long)(unsigned int)key;
	char digits[16];
	size_t n = 0, i = 0;

	while (pfx[i] && n < cap - 1)
		out[n++] = pfx[i++];
	i = 0;
	do {
		digits[i++] = (char)('0' + (v % 10));
		v /= 10;
	} while (v && i < sizeof(digits));
	while (i > 0 && n < cap - 1)
		out[n++] = digits[--i];
	out[n] = '\0';
}

int shm_id_of(const shm_object_t *obj)
{
	int chunks = __atomic_load_n(&g_shm_nchunks, __ATOMIC_ACQUIRE);

	if (!obj)
		return -1;
	for (int c = 0; c < chunks; c++) {
		shm_object_t *base = __atomic_load_n(&g_shm_chunks[c],
						     __ATOMIC_ACQUIRE);

		if (obj >= base && obj < base + SHM_CHUNK)
			/* Identifiers start at 1 so 0 is never a valid
			 * segment. */
			return c * SHM_CHUNK + (int)(obj - base) + 1;
	}
	return -1;
}

shm_object_t *shm_by_id_get(int id)
{
	shm_object_t *o;
	uint64_t f;

	if (id < 1 || id > shm_nslots())
		return NULL;
	shm_init();
	spin_lock_irqsave(&g_shm_lock, &f);
	o = shm_slot(id - 1);
	if (!o->in_use) {
		spin_unlock_irqrestore(&g_shm_lock, f);
		return NULL;
	}
	o->refs++;
	spin_unlock_irqrestore(&g_shm_lock, f);
	return o;
}

int shm_name_of(const shm_object_t *obj, char *name, size_t cap)
{
	uint64_t f;
	size_t n = 0;

	if (!obj || !name || cap == 0)
		return -EINVAL;
	spin_lock_irqsave(&g_shm_lock, &f);
	while (obj->name[n] && n < cap - 1) {
		name[n] = obj->name[n];
		n++;
	}
	name[n] = '\0';
	spin_unlock_irqrestore(&g_shm_lock, f);
	return n ? 0 : -ENOENT;
}

shm_object_t *shm_sysv_get(int key, unsigned long size, int create, int excl,
			   unsigned mode, int *out_id)
{
	char nm[SHM_NAME_MAX];
	shm_object_t *o = NULL;

	shm_init();

	/* IPC_PRIVATE always makes a fresh segment: the key is not a name, so
	 * it must never collide with another caller's. */
	if (key == SHM_SYSV_KEY_PRIVATE) {
		static unsigned long priv_seq;
		uint64_t f;
		unsigned long seq;

		spin_lock_irqsave(&g_shm_lock, &f);
		seq = ++priv_seq;
		spin_unlock_irqrestore(&g_shm_lock, f);
		shm_sysv_name((int)(0x40000000u | (unsigned)seq), nm,
			      sizeof(nm));
		o = shm_create_get(nm, mode);
	} else {
		shm_sysv_name(key, nm, sizeof(nm));
		o = shm_lookup_get(nm);
		if (o && excl) {
			shm_put(o);
			return NULL; /* caller reports EEXIST */
		}
		if (!o) {
			if (!create)
				return NULL; /* caller reports ENOENT */
			o = shm_create_get(nm, mode);
		}
	}
	if (!o)
		return NULL;

	/* shmget() fixes the size at creation; an existing segment keeps the
	 * size it already has, and asking for more than it holds is an error
	 * the caller reports as EINVAL. */
	if (size && o->size < size) {
		if (shm_set_size(o, size) != 0) {
			shm_put(o);
			return NULL;
		}
	}
	if (out_id)
		*out_id = shm_id_of(o);
	return o;
}

/* ================= System V shared memory ============================
 *
 * These sit on top of the same objects /dev/shm exposes, so a segment is a
 * segment however it was created.  shmat() deliberately goes through the
 * filesystem path rather than mapping the object directly: that reuses the
 * region/vfs_file reference machinery, so detaching, exec and process exit all
 * release the segment through paths that already work, instead of needing
 * three new teardown hooks.
 */
/* SysV IPC permission check, the reference algorithm.
 *
 * `flag` carries the requested access in its low nine bits, as the shm* calls
 * define it.  Those are collapsed to one rwx triple, and compared against the
 * triple that applies to this caller -- owner, group, or other.  Root passes
 * regardless, as CAP_IPC_OWNER does there.
 *
 * Without this, shmget() on an existing key handed out an id no matter who
 * owned the segment or what its mode said.
 */
static int ipc_perm_ok(const shm_object_t *o, task_t *cur, unsigned int flag)
{
	unsigned int requested, granted;

	if (!o || !cur)
		return 0;
	if (cred_is_root(&cur->cred))
		return 1;

	requested = ((flag >> 6) | (flag >> 3) | flag) & 0007;
	granted = o->mode & 0777;

	if (cur->cred.euid == o->uid)
		granted >>= 6;
	else if (cred_in_group(&cur->cred, o->gid))
		granted >>= 3;

	return (requested & ~granted & 0007) == 0;
}

/* May this caller administer the segment (IPC_RMID / IPC_SET)?
 *
 * Ownership, not mode: the reference requires the effective uid to match the
 * segment's owner or creator, or the caller to be privileged.  Mode bits do
 * NOT grant this -- a world-writable segment is still only its owner's to
 * destroy. */
static int ipc_owner_ok(const shm_object_t *o, task_t *cur)
{
	if (!o || !cur)
		return 0;
	return cred_is_root(&cur->cred) || cur->cred.euid == o->uid;
}

int64_t sys_shmget(uint64_t key, uint64_t size, uint64_t shmflg)
{
	shm_object_t *o;
	int id = -1;
	int create = (shmflg & IPC_CREAT) != 0;
	int excl = (shmflg & IPC_EXCL) != 0;

	if (size > SHM_MAX_BYTES ||
	    (size + PAGE_SIZE - 1) / PAGE_SIZE > shm_max_pages())
		return -EINVAL;

	int existed = 0;
	o = shm_sysv_get((int)key, size, create, excl,
			 (unsigned)(shmflg & 0777), &id);
	if (!o) {
		if (excl && create)
			return -EEXIST;
		if (!create)
			return -ENOENT;
		return -ENOSPC;
	}
	/* The segment pre-existed if this caller did not just create it: a
	 * fresh one is owned by the caller and always passes the check below,
	 * so testing unconditionally is both correct and simpler. */
	(void)existed;
	if (!ipc_perm_ok(o, sched_current(), (unsigned)(shmflg & 0777))) {
		shm_put(o);
		return -EACCES;
	}
	/* An existing segment smaller than requested cannot satisfy the call. */
	if (size && o->size < size) {
		shm_put(o);
		return -EINVAL;
	}
	shm_put(o); /* the id keeps it findable; no reference is held here */
	return id;
}

int64_t sys_shmat(uint64_t shmid, uint64_t shmaddr, uint64_t shmflg)
{
	shm_object_t *o = shm_by_id_get((int)shmid);
	char name[SHM_NAME_MAX];
	char path[SHM_NAME_MAX + 16];
	unsigned long size;
	int prot;
	int removed;
	int64_t r;

	if (!o)
		return -EINVAL;
	/* A segment marked for removal (IPC_RMID) has no name any more but
	 * still exists while it is attached, and its id still attaches it:
	 * that is how a segment is handed to another process after the
	 * creator removed it so nothing is left behind (MIT-SHM does this).
	 * Then the object itself is opened below, keeping this reference. */
	removed = shm_name_of(o, name, sizeof(name)) != 0;
	size = o->size;
	if (!removed)
		shm_put(o);
	/* Without a name only a System V segment is reachable by id: a memfd
	 * or an unlinked POSIX object shares the table but is no segment, and
	 * stays the business of whoever holds a descriptor for it. */
	if (removed && !o->sysv) {
		shm_put(o);
		return -EINVAL;
	}
	if (size == 0) {
		if (removed)
			shm_put(o);
		return -EINVAL;
	}

	{
		static const char pfx[] = "/dev/shm/";
		size_t i = 0, n = 0;
		while (pfx[i])
			path[n++] = pfx[i++];
		i = 0;
		while (name[i] && n < sizeof(path) - 1)
			path[n++] = name[i++];
		path[n] = '\0';
	}

	prot = PROT_READ | ((shmflg & SHM_RDONLY) ? 0 : PROT_WRITE);

	/* Attaching needs read, and write unless SHM_RDONLY was asked for.
	 * The vfs_open below enforces the same thing through the node's mode,
	 * but only for the access it is opened with -- which is why the open
	 * must match the request rather than always being O_RDWR. */
	{
		unsigned int want = (shmflg & SHM_RDONLY) ? 0444 : 0666;
		shm_object_t *co = shm_by_id_get((int)shmid);
		int ok = ipc_perm_ok(co, sched_current(), want);
		if (co)
			shm_put(co);
		if (!ok) {
			if (removed)
				shm_put(o);
			return -EACCES;
		}
	}

	/* Open the object and map it.  sys_mmap takes the descriptor route, so
	 * install one, map through it, then drop it: the mapping keeps its own
	 * reference on the file, exactly as an mmap after close would. */
	{
		vfs_file_t *f = NULL;
		int fd;
		/* Opened to match the requested access.  It was always O_RDWR,
		 * so a legitimate read-only attach to a segment the caller may
		 * only read was refused by the VFS permission check. */
		int oflags = (shmflg & SHM_RDONLY) ? O_RDONLY : O_RDWR;
		if (removed) {
			if (devfs_shm_handle(o, oflags, &f) != 0 || !f)
				return -ENOMEM;
		} else if (vfs_open(path, oflags, &f) != ST_OK || !f)
			return -EINVAL;
		fd = fd_install(sched_current(), f);
		if (fd < 0) {
			vfs_close(f);
			return -EMFILE;
		}
		r = sys_mmap(shmaddr, size, (uint64_t)prot, MAP_SHARED,
			     (uint64_t)fd, 0);
		sys_close((uint64_t)fd);
	}
	return r;
}

int64_t sys_shmdt(uint64_t shmaddr)
{
	task_t *cur = sched_current();
	mmap_region_t *region;

	if (!cur || shmaddr == 0)
		return -EINVAL;
	cur = task_mm_owner(cur);
	region = mm_find_mmap_region(cur, shmaddr);
	/* Only the exact attach address detaches, as elsewhere. */
	if (!region || region->start != shmaddr)
		return -EINVAL;
	return sys_munmap(shmaddr, region->length);
}

int64_t sys_shmctl(uint64_t shmid, uint64_t cmd, uint64_t buf)
{
	/* The limits name no segment: the largest one shmget() accepts,
	 * how many there may be (in the whole system and in one process --
	 * the same table), and the total in pages.  The result is the
	 * highest slot the table has now. */
	if (cmd == IPC_INFO) {
		struct k_shminfo si;
		int n = shm_nslots();

		mm_memset(&si, 0, sizeof(si));
		si.shmmax = (uint64_t)shm_max_pages() * PAGE_SIZE;
		si.shmmin = 1;
		si.shmmni = SHM_MAX_OBJECTS;
		si.shmseg = SHM_MAX_OBJECTS;
		si.shmall = (uint64_t)mm_get_usable_pages();
		if (!buf || copy_to_user((void *)buf, &si, sizeof(si)))
			return -EFAULT;
		return n > 0 ? n - 1 : 0;
	}

	shm_object_t *o = shm_by_id_get((int)shmid);
	char name[SHM_NAME_MAX];
	int rc = 0;

	if (!o)
		return -EINVAL;

	switch (cmd) {
	case IPC_RMID:
		/* Only the owner (or root) may destroy a segment.  There was no
		 * check at all: segment ids are small integers and trivially
		 * enumerated, so any user could tear down any other user's
		 * shared memory -- including the segments the X server and its
		 * clients share through MIT-SHM. */
		if (!ipc_owner_ok(o, sched_current())) {
			shm_put(o);
			return -EPERM;
		}
		/* Mark for destruction: the name goes now, the memory when the
		 * last attachment does.  Creating a segment and removing it
		 * straight away is the normal idiom — it is what stops one
		 * being left behind if the process dies. */
		if (shm_name_of(o, name, sizeof(name)) == 0)
			rc = shm_unlink_name(name);
		else
			rc = 0; /* already removed */
		break;
	case IPC_STAT: {
		struct k_shmid_ds ds;
		/* Reading the metadata needs read access to the segment. */
		if (!ipc_perm_ok(o, sched_current(), 0444)) {
			shm_put(o);
			return -EACCES;
		}
		if (!buf || !validate_user_ptr(buf, sizeof(ds))) {
			rc = -EFAULT;
			break;
		}
		mm_memset(&ds, 0, sizeof(ds));
		ds.shm_perm.uid = o->uid;
		ds.shm_perm.gid = o->gid;
		ds.shm_perm.cuid = o->uid;
		ds.shm_perm.cgid = o->gid;
		ds.shm_perm.mode = o->mode & 0777;
		ds.shm_segsz = o->size;
		ds.shm_nattch = (uint64_t)(o->refs > 0 ? o->refs - 1 : 0);
		if (copy_to_user((void *)buf, &ds, sizeof(ds)) != 0)
			rc = -EFAULT;
		break;
	}
	case IPC_SET:
		/* Nothing here is adjustable after creation, but the ownership
		 * rule still applies: reporting success to a caller who may not
		 * administer the segment would be misleading. */
		if (!ipc_owner_ok(o, sched_current())) {
			shm_put(o);
			return -EPERM;
		}
		rc = 0;
		break;
	default:
		rc = -EINVAL;
		break;
	}
	shm_put(o);
	return rc;
}
