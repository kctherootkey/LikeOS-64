// LikeOS -- mmap, munmap and brk.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/fs/device.h>
#include <kernel/uapi/anonfd.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/rwsem.h>
#include <kernel/ke/pipe.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/shm.h>
#include <kernel/dev/video/fbdev.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/fs/file.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h>

/* The mmap region table lives in the mm layer: mm_find_mmap_region(),
 * mm_alloc_mmap_region() and mm_unmap_range_and_regions() (kernel/mm/memory.c,
 * declared in kernel/mm/memory.h). */

/* Where a mapping that names no address of its own goes: the highest gap
 * below the ceiling that holds it, so that a range given back is used again
 * and the area never marches anywhere.  The ceiling is exec's random choice
 * (kernel/mm/layout.h); below the program itself there is room as well, for
 * when everything above it is taken.  mremap's move asks here too. */
uint64_t mmap_find_gap(task_t *cur, uint64_t length)
{
	return mm_region_gap_below(cur, cur->mmap_ceiling, USER_ADDR_MIN,
				   length);
}

/* MAP_32BIT: the same below 2 GB, for code whose jumps and pointers have 32
 * bits. */
static uint64_t mmap_find_gap_low(task_t *cur, uint64_t length)
{
	uint64_t ceiling = LAYOUT_LOW_END - cur->mmap_low_offset;

	return mm_region_gap_below(cur, ceiling, LAYOUT_LOW_START, length);
}

/* Would [start, end) reach into the range kept clear below the stack? */
bool meets_stack_guard(const task_t *cur, uint64_t start, uint64_t end)
{
	uint64_t low = cur->user_stack_top - cur->user_stack_size;

	return cur->user_stack_top && start < low && end > low - LAYOUT_GUARD;
}

/* The address a program asks for without MAP_FIXED: taken if it is free, else
 * the kernel chooses (0). */
static uint64_t mmap_hint(task_t *cur, uint64_t addr, uint64_t length,
			  uint64_t flags)
{
	addr = layout_page_down(addr);
	if (addr && addr < USER_ADDR_MIN)
		addr = USER_ADDR_MIN;
	if (!user_range_valid(addr, length) ||
	    ((flags & MAP_32BIT) && addr + length > LAYOUT_LOW_END) ||
	    !mm_range_is_free(cur, addr, addr + length) ||
	    meets_stack_guard(cur, addr, addr + length))
		return 0;
	return addr;
}

/* The heap grows from `from' to `to', both page-aligned, unless something is
 * in the way.  No pages yet: they are zero-filled at the first touch. */
static bool brk_grow(task_t *cur, uint64_t from, uint64_t to)
{
	const uint64_t prot = PROT_READ | PROT_WRITE;
	const uint64_t flags = MAP_PRIVATE | MAP_ANONYMOUS;
	mmap_region_t *r;

	/* A page stays free behind it, so that running over the end of the
	 * heap faults. */
	if (!mm_range_is_free(cur, from, to + PAGE_SIZE) ||
	    meets_stack_guard(cur, from, to + PAGE_SIZE))
		return false;

	/* The usual case: the heap's record is made longer. */
	r = from > cur->brk_start ? mm_find_mmap_region(cur, from - 1) : NULL;
	if (r && r->prot == prot && r->flags == flags && r->lazy && !r->file &&
	    !r->device && !r->no_write) {
		mm_region_resize(cur, r, r->start, to - r->start);
		return true;
	}

	r = mm_alloc_mmap_region(cur);
	if (!r)
		return false;
	r->start = from;
	r->length = to - from;
	r->prot = prot;
	r->flags = flags;
	r->fd = -1;
	r->lazy = true;
	mm_region_insert(cur, r);
	mm_merge_region_neighbours(cur, r);
	return true;
}

static int64_t sys_brk_locked(uint64_t new_brk)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	/* Threads share the leader's heap — all brk bookkeeping (and the
	 * fault handler's validity check) goes through the group leader. */
	cur = task_mm_owner(cur);

	// If new_brk is 0, return current break
	if (new_brk == 0) {
		return (int64_t)cur->brk;
	}

	// Validate new break is reasonable
	if (new_brk < cur->brk_start) {
		return (int64_t)cur->brk; // Can't shrink below start
	}

	if (new_brk > TASK_SIZE - PAGE_SIZE) {
		return (int64_t)cur->brk; // Past the end of the address space
	}

	/* The heap is a mapping like any other: moving the break up makes its
	 * region longer, as far as nothing else lies in the way, and moving it
	 * down is an unmap of what lay above it. */
	uint64_t from = PAGE_ALIGN(cur->brk);
	uint64_t to = PAGE_ALIGN(new_brk);

	if (to > from && !brk_grow(cur, from, to))
		return (int64_t)cur->brk;
	if (to < from && mm_unmap_range_and_regions(cur, to, from - to) < 0)
		return (int64_t)cur->brk;
	cur->brk = new_brk;
	return (int64_t)new_brk;
}

int64_t sys_brk(uint64_t new_brk)
{
	RUN_WRITE_LOCKED(sys_brk_locked(new_brk));
}

// SYS_MMAP - map memory
/* `given' is a backing file named by the KERNEL rather than by a
 * descriptor: a driver mapping one of its own objects into the calling
 * process from an ioctl (the graphics driver's legacy object-mapping
 * call returns an address rather than an offset).  With `given' set, `fd'
 * is ignored and the record carries no descriptor number. */
/* The contents of a shared mapping of a plain file, read BEFORE the address
 * space is locked.  Reading a file takes the filesystem's locks, and a thread
 * holding one of those may be faulting on this address space -- waiting for
 * the very lock mmap holds for writing.  So the pages are filled first and
 * the locked part only maps them; what it does not use is freed afterwards
 * (mmap_prefill_release).  Read by position, so the descriptor's own offset
 * -- which belongs to the program -- is left where it was. */
struct mmap_prefill {
	uint64_t *pages;
	uint64_t n;
	/* The file a shared mapping of this call writes back to (held), or
	 * NULL; see mmap_writeback_file(). */
	vfs_file_t *wb;
};

/* Filesystems whose shared file mappings write back (statfs f_type). */
#define MMAP_WB_EXT4_MAGIC 0xEF53UL
#define MMAP_WB_FAT_MAGIC 0x4d44UL

/* Will a MAP_SHARED mapping of `fd' write what is stored into it back to the
 * file?  Only a regular file on a disk filesystem (ext4, FAT32), through a
 * descriptor open for writing -- a read-only one can never be written
 * through, nor an O_APPEND one, whose writes all go to the end of the file.
 * Everything else keeps its own semantics: anonymous memory,
 * /dev/shm and memfd objects and device mappings map their real pages, and a
 * file on tmpfs or a pseudo filesystem stays the copy it always was.
 *
 * Asked before the address-space lock is taken, because the filesystem
 * answers under its own locks.  Returns the file with a reference held (the
 * mapping is only made writing-back if the descriptor still names this very
 * file under the lock), or NULL. */
static vfs_file_t *mmap_writeback_file(uint64_t flags, uint64_t fd)
{
	task_t *cur = sched_current();
	struct vfs_statfs sfs;
	struct kstat st;
	vfs_file_t *file;

	if (!cur || !(flags & MAP_SHARED) || (flags & MAP_ANONYMOUS) ||
	    (int64_t)fd < 0)
		return NULL;
	file = fdget(cur, (int)fd);
	if (!file)
		return NULL;
	if (fd_is_special(file) || devfs_shm_object(file) ||
	    devfs_is_fb0(file) || device_file_ops(file) ||
	    !file_may_write(file) || (file->flags & O_APPEND))
		goto no;
	mm_memset(&st, 0, sizeof(st));
	if (vfs_fstat(file, &st) != ST_OK || !S_ISREG(st.st_mode))
		goto no;
	mm_memset(&sfs, 0, sizeof(sfs));
	if (vfs_fstatfs(file, &sfs) != ST_OK ||
	    (sfs.f_type != MMAP_WB_EXT4_MAGIC && sfs.f_type != MMAP_WB_FAT_MAGIC))
		goto no;
	return file; /* fdget's reference, released by mmap_prefill_release */
no:
	fdput(file);
	return NULL;
}

static void mmap_prefill(struct mmap_prefill *pre, uint64_t fd, uint64_t length,
			 uint64_t offset)
{
	task_t *cur = sched_current();
	vfs_file_t *file;
	uint64_t n = length / PAGE_SIZE;

	pre->pages = NULL;
	pre->n = 0;
	if (!cur || !n || (offset & (PAGE_SIZE - 1)))
		return;
	file = fdget(cur, (int)fd);
	if (!file)
		return;
	if (fd_is_special(file) || devfs_shm_object(file) || devfs_is_fb0(file) ||
	    device_file_ops(file)) {
		fdput(file);
		return;
	}
	pre->pages = kalloc(n * sizeof(uint64_t));
	if (!pre->pages) {
		fdput(file);
		return;
	}
	for (uint64_t i = 0; i < n; i++) {
		uint64_t phys = mm_allocate_physical_page();

		if (!phys)
			break;
#if DEBUG
		mm_memset(phys_to_virt(phys), 0, PAGE_SIZE);
#endif
		long got = vfs_pread(file, phys_to_virt(phys), PAGE_SIZE,
				     (long)(offset + i * PAGE_SIZE));
		if (got < (long)PAGE_SIZE)
			mm_memset((uint8_t *)phys_to_virt(phys) + (got > 0 ? got : 0), 0,
				  PAGE_SIZE - (uint64_t)(got > 0 ? got : 0));
		pre->pages[pre->n++] = phys;
	}
	fdput(file);
}

static void mmap_prefill_release(struct mmap_prefill *pre)
{
	if (pre->wb) {
		fdput(pre->wb);
		pre->wb = NULL;
	}
	if (!pre->pages)
		return;
	for (uint64_t i = 0; i < pre->n; i++)
		if (pre->pages[i])
			mm_free_physical_page(pre->pages[i]);
	kfree(pre->pages);
	pre->pages = NULL;
	pre->n = 0;
}

static int64_t mmap_locked(uint64_t addr, uint64_t length, uint64_t prot,
			   uint64_t flags, uint64_t fd, uint64_t offset,
			   vfs_file_t *given, struct mmap_prefill *pre)
{
	/* One exit, so the backing file's hold is released however this
	 * answers.  Anonymous mappings leave it NULL and release nothing. */
	vfs_file_t *backing = NULL;
	/* Shared, through a descriptor not open for writing: see below. */
	bool shared_ro = false;
	int64_t ret;

	task_t *cur = sched_current();
	if (!cur) {
		ret = -ENOMEM;
		goto out;
	}
	/* fd lookup below stays on the calling task; the region table,
	 * mmap_base and pml4 belong to the thread-group leader. */
	task_t *caller = cur;
	cur = task_mm_owner(cur);

	// Security: Validate length - must be non-zero and reasonable
	if (length == 0) {
		ret = -EINVAL;
		goto out;
	}

	// Security: Larger than the address space (or an overflow in PAGE_ALIGN)
	if (length > TASK_SIZE) {
		ret = -ENOMEM;
		goto out;
	}

	// Round up length to page size
	length = PAGE_ALIGN(length);

	bool is_anonymous = !given &&
			    ((flags & MAP_ANONYMOUS) || (int64_t)fd == -1);

	/* Upper bounds on one call (kernel/mm/reserve.h).  Private mappings
	 * are lazy, so a large one costs page tables only as it is touched:
	 * language runtimes reserve gigabytes -- a heap cage, a terabyte --
	 * with PROT_NONE up front and open pieces of it with mprotect().  Such
	 * a reservation is address space only and is bounded by
	 * MM_RESERVE_MAX alone; it meets the memory check below when
	 * mprotect() opens it (sys_mprotect).
	 *
	 * An accessible anonymous mapping larger than all the RAM there is
	 * can never be backed, however lazily it is filled in.  Refusing it
	 * here is the difference between a caller that can handle the answer
	 * and one that dies on a page fault half-way through its data.
	 * MAP_NORESERVE is the caller saying it knows what it is doing. */
	ret = mm_reserve_check_mmap(length, prot, flags, is_anonymous,
				    mm_get_usable_pages() * PAGE_SIZE);
	if (ret < 0)
		goto out;

	/* Resolve and validate the backing file up front (also needed for the
	 * lazy path) -- before a MAP_FIXED request tears down what is mapped
	 * there, so a refused call leaves the old mapping alone.  Only real VFS files can back a mapping — socket/pipe/
	 * epoll fd markers and stdio placeholders cannot. */
	if (given) {
		/* Held for the rest of the call like a looked-up one; fdput
		 * releases the hold either way. */
		vfs_incref(given);
		backing = given;
		fd = (uint64_t)-1;
	} else if (!is_anonymous) {
		/* Held for the rest of the call.  The region records built
		 * below take their own reference, but between this lookup and
		 * that point the descriptor can be closed by a sibling thread
		 * -- and then the reference is taken on a file that has already
		 * been released. */
		backing = fdget(caller, (int)fd);
		if (!backing) {
			ret = -EBADF;
			goto out;
		}
		if (fd_is_special(backing)) {
			ret = -ENODEV;
			goto out;
		}
		/* A mapping is access through the descriptor, and gets no
		 * more than the descriptor was opened for: reading for any
		 * mapping, writing for a shared one that may write -- its
		 * stores reach the object every other opener sees.  Only the
		 * open checked the file's permissions, and only for the mode
		 * it was asked. */
		/* Shared regardless of what was asked: a device, the
		 * framebuffer and a shared-memory object are mapped by their
		 * real pages, MAP_PRIVATE or not (below). */
		bool really_shared = (flags & MAP_SHARED) ||
				     devfs_shm_object(backing) ||
				     devfs_is_fb0(backing) ||
				     device_file_ops(backing);

		if (!file_may_read(backing) ||
		    (really_shared && (prot & PROT_WRITE) &&
		     !file_may_write(backing))) {
			ret = -EACCES;
			goto out;
		}
		shared_ro = really_shared && !file_may_write(backing);
	}

	/* A fixed range ends where the program's part of the address space
	 * does. */
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) &&
	    (addr >= TASK_SIZE || length > TASK_SIZE - addr)) {
		ret = -ENOMEM;
		goto out;
	}

	// Determine virtual address
	uint64_t vaddr;
	if (flags & MAP_FIXED_NOREPLACE) {
		/* The hint form of MAP_FIXED: take the address only if nothing
		 * is there.  Checked against the region table rather than the
		 * page tables, so an untouched lazy mapping counts as
		 * occupied, as it must. */
		if (addr == 0 || (addr & (PAGE_SIZE - 1)) || addr < 0x10000) {
			ret = -EINVAL;
			goto out;
		}
		if (!mm_range_is_free(cur, addr, addr + length)) {
			ret = -EEXIST;
			goto out;
		}
		flags |= MAP_FIXED;
	}
	if (flags & MAP_FIXED) {
		if (addr == 0 || (addr & (PAGE_SIZE - 1))) {
			ret = -EINVAL; // Invalid fixed address
			goto out;
		}
		// Security: Reject mappings below 64KB to prevent NULL deref exploits
		if (addr < 0x10000) {
			ret = -EINVAL;
			goto out;
		}
		vaddr = addr;

		/* MAP_FIXED replaces whatever is already here, so tear the old
		 * mapping down properly: free its pages AND release its region
		 * records.  Doing this for every MAP_FIXED path (rather than
		 * only the lazy one, which is all that used to unmap anything)
		 * is what keeps the region table from filling up -- rtld maps
		 * every DSO segment this way.  It also stops a stale record
		 * from shadowing the new mapping in mm_find_mmap_region(), which
		 * would report the old file and protection for these pages. */
		if (mm_unmap_range_and_regions(cur, vaddr, length) < 0) {
			ret = -ENOMEM;
			goto out;
		}
	} else {
		vaddr = mmap_hint(cur, addr, length, flags);
		if (!vaddr)
			vaddr = (flags & MAP_32BIT) ?
					mmap_find_gap_low(cur, length) :
					mmap_find_gap(cur, length);
		if (!vaddr) {
			ret = -ENOMEM;
			goto out;
		}
		/* mmap_base is a low-water mark now, kept for reporting; it is
		 * no longer the cursor, so nothing below rolls it back. */
		if (vaddr < cur->mmap_base)
			cur->mmap_base = vaddr;
	}

	/* Claim a region record only now, AFTER the MAP_FIXED teardown above:
	 * that teardown may split a record straddling the range, which takes a
	 * slot itself, and may grow (reallocate) the whole table -- a pointer
	 * taken before it could be re-handed out or left dangling. */
	mmap_region_t *region = mm_alloc_mmap_region(cur);
	if (!region) {
		/* Loud on purpose: a process that runs out of region slots
		 * fails every subsequent mmap, which downstream looks like a
		 * random allocation crash rather than a table limit -- a
		 * dlopen() failing here is reported by the loader as "cannot
		 * find", which sends the reader looking for a missing file.
		 *
		 * The breakdown says WHY the table is full, which the bare
		 * count does not: file-backed entries are libraries and their
		 * segments (four per shared object, so a large dependency graph
		 * alone accounts for hundreds), while anonymous ones are heap,
		 * thread stacks and large allocations.  Whichever dominates is
		 * where to look. */
		int n_file = 0, n_anon = 0, n_lazy = 0;
		uint64_t anon_bytes = 0;

		for (uint32_t i = 0; i < cur->mmap_capacity; i++) {
			mmap_region_t *r = &cur->mmap_regions[i];

			if (!r->in_use)
				continue;
			if (r->file) {
				n_file++;
			} else {
				n_anon++;
				anon_bytes += r->length;
			}
			if (r->lazy)
				n_lazy++;
		}
		WARN_RATELIMIT(
			1,
			"mmap: pid %d out of mmap regions (max %d): %d file-backed, %d anonymous (%llu KB), %d lazy",
			cur->id, TASK_MAX_MMAP, n_file, n_anon,
			(unsigned long long)(anon_bytes / 1024), n_lazy);
		ret = -ENOMEM;
		goto out;
	}

	/* The entries' bits for `prot'.  PROT_NONE included: the eagerly
	 * mapped device pages below get no user access then, as the lazy
	 * paths do. */
	uint64_t page_flags = mm_prot_pte_flags(prot);

	/* Device mapping: /dev/fb0 maps the framebuffer BAR itself.  Pages
	 * are mapped eagerly with PAGE_DEVICE PTEs (never freed back to the
	 * physical allocator, shared across fork) and write-combining
	 * caching (PWT selects PAT entry 1, programmed WC at boot). */
	/* Shared memory: map the OBJECT's own physical pages.  This is the one
	 * mapping in the system that is shared between processes with no fork
	 * relationship — the generic MAP_SHARED path below allocates fresh
	 * pages per process, which is fine for anonymous memory but would give
	 * every opener of a /dev/shm object its own private copy. */
	if (backing) {
		shm_object_t *sobj = devfs_shm_object(backing);
		if (sobj) {
			if (!(flags & MAP_SHARED)) {
				/* A private mapping of shared memory is legal
				 * but pointless here, and implementing it means
				 * copy-on-write over borrowed pages.  Say so
				 * rather than silently sharing. */
				ret = -EOPNOTSUPP;
				goto out;
			}
			if ((offset & (PAGE_SIZE - 1)) != 0) {
				ret = -EINVAL;
				goto out;
			}
			if ((sobj->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) &&
			    (prot & PROT_WRITE)) {
				ret = -EPERM;
				goto out;
			}
			/* Bound the mapping by the object's PAGE span, not its
			 * byte length.  `length` reaches this point already
			 * rounded up to whole pages, but ftruncate() records
			 * the exact byte size the caller set -- so comparing
			 * the two refused every object whose size was not a
			 * page multiple.  shm_set_size() makes room for
			 * ceil(size / PAGE_SIZE) pages, so the partial last
			 * page is real, and POSIX maps it (zero tail included).
			 * WebKit sizes its IPC message bodies to the byte,
			 * which is how an https response (> 4 KB encoded, so
			 * out-of-line in shared memory) could never be mapped
			 * by its own sender, while http responses stayed under
			 * the inline limit and never touched this path. */
			uint64_t obj_span = (sobj->size + PAGE_SIZE - 1) &
					    ~(uint64_t)(PAGE_SIZE - 1);
			if (offset + length > obj_span) {
				ret = -EINVAL; /* past the object's pages */
				goto out;
			}

			/* Nothing is mapped here: the mapping is a lazy device
			 * mapping, and each page is entered by the demand-fault
			 * path the first time this address space touches it --
			 * shm_fault_page() hands out the object's page, creating
			 * it (zeroed) on the first touch by anyone.  Mapping
			 * every page up front required every page to exist up
			 * front, which is what made a segment cost all of its
			 * memory, zeroed, the moment it was created.
			 *
			 * PAGE_DEVICE (added by the fault path for device
			 * records) marks the pages as ones this address space
			 * does not own: teardown never hands them back to the
			 * physical allocator and fork shares rather than copies
			 * them.  They belong to the object and are released only
			 * when it is destroyed.
			 *
			 * The record pins the object through the file, as every
			 * file mapping does; no separate object reference. */
			vfs_incref(backing);
			region->start = vaddr;
			region->length = length;
			region->prot = prot;
			region->flags = flags | MAP_SHARED;
			region->fd = (int)fd;
			region->offset = offset;
			region->lazy = true;
			region->file = backing;
			region->no_write = shared_ro;
			region->device = true;
			region->device_phys = 0;
			region->dev_obj = sobj;
			region->dev_get = NULL;
			region->dev_put = NULL;
			region->dev_dirty = NULL;
			region->dev_fault = shm_fault_page;
			region->dev_pte_extra = 0;
			mm_region_insert(cur, region);
			ret = (int64_t)vaddr;
			goto out;
		}
	}

	if (backing && devfs_is_fb0(backing)) {
		uint64_t dev_phys = fbdev_mmap_phys(offset, length);
		uint64_t dev_flags =
			page_flags | PAGE_DEVICE | PAGE_WRITE_THROUGH;

		if (!dev_phys) {
			ret = -ENODEV;
			goto out;
		}
		for (uint64_t off = 0; off < length; off += PAGE_SIZE) {
			if (!mm_map_page_in_address_space(
				    cur->pml4, vaddr + off, dev_phys + off,
				    dev_flags)) {
				for (uint64_t cl = 0; cl < off; cl += PAGE_SIZE)
					mm_unmap_page_in_address_space(
						cur->pml4, vaddr + cl);
				ret = -ENOMEM;
				goto out;
			}
		}
		vfs_incref(backing);
		region->start = vaddr;
		region->length = length;
		region->prot = prot;
		/* Force shared semantics: fork must share the device pages,
		 * never COW them. */
		region->flags = flags | MAP_SHARED;
		region->fd = (int)fd;
		region->offset = offset;
		region->lazy = false;
		region->file = backing;
		region->no_write = shared_ro;
		region->device = true;
		region->device_phys = dev_phys;
		mm_region_insert(cur, region);
		mm_merge_region_neighbours(cur, region);
		ret = (int64_t)vaddr;
		goto out;
	}

	/* Registered device nodes and anonymous device files: the driver
	 * names the pages, the address space maps them as device pages it
	 * does not own, and the driver's object is pinned by the record. */
	if (backing) {
		const struct device_ops *dops = device_file_ops(backing);
		if (dops) {
			struct device_mmap dm;
			int rc;

			if (!dops->mmap) {
				ret = -ENODEV;
				goto out;
			}
			if ((offset & (PAGE_SIZE - 1)) != 0) {
				ret = -EINVAL;
				goto out;
			}
			mm_memset(&dm, 0, sizeof(dm));
			dm.offset = offset;
			dm.length = length;
			dm.prot = prot;
			dm.flags = flags;
			rc = dops->mmap(backing, &dm);
			/* a lazy mapping names its pages at fault time instead */
			if (rc < 0 || (!dm.page_phys && !(dm.lazy && dm.fault))) {
				ret = rc < 0 ? rc : -ENODEV;
				goto out;
			}
			uint64_t dflags = page_flags | PAGE_DEVICE | dm.pte_extra;
			/* A lazy device mapping: entries are made at first
			 * touch by the demand-fault path, which asks the driver
			 * for each page; the record carries what it needs. */
			if (dm.lazy && dm.fault) {
				vfs_incref(backing);
				region->start = vaddr;
				region->length = length;
				region->prot = prot;
				region->flags = flags | MAP_SHARED;
				region->fd = (int)fd;
				region->offset = offset;
				region->lazy = true;
				region->file = backing;
				region->no_write = shared_ro;
				region->device = true;
				region->device_phys = 0;
				region->dev_obj = dm.obj;
				region->dev_get = dm.get;
				region->dev_put = dm.put;
				region->dev_dirty = NULL;
				region->dev_fault = dm.fault;
				region->dev_pte_extra = dm.pte_extra;
				mm_region_insert(cur, region);
				ret = (int64_t)vaddr;
				goto out;
			}
			/* A tracked object's new entries are born with the
			 * write bit withheld, so the first write to each page
			 * faults and is recorded; see mm_dirty_ops. */
			if (dm.dirty_ops && dm.dirty_ops->wp_new_mapping &&
			    dm.dirty_ops->wp_new_mapping(dm.obj))
				dflags = (dflags & ~(uint64_t)PAGE_WRITABLE) |
					 PAGE_DIRTY_TRACKED;
			for (uint64_t off = 0; off < length; off += PAGE_SIZE) {
				uint64_t phys = dm.page_phys(dm.obj, off / PAGE_SIZE);
				if (!phys || !mm_map_page_in_address_space(
						     cur->pml4, vaddr + off,
						     phys, dflags)) {
					for (uint64_t cl = 0; cl < off;
					     cl += PAGE_SIZE)
						mm_unmap_page_in_address_space(
							cur->pml4, vaddr + cl);
					if (dm.put)
						dm.put(dm.obj);
					ret = -ENOMEM;
					goto out;
				}
			}
			/* The driver handed us one reference on dm.obj (it
			 * took it in ->mmap); the record owns it from here. */
			vfs_incref(backing);
			region->start = vaddr;
			region->length = length;
			region->prot = prot;
			region->flags = flags | MAP_SHARED;
			region->fd = (int)fd;
			region->offset = offset;
			region->lazy = false;
			region->file = backing;
			region->no_write = shared_ro;
			region->device = true;
			region->device_phys = dm.page_phys(dm.obj, 0);
			region->dev_obj = dm.obj;
			region->dev_get = dm.get;
			region->dev_put = dm.put;
			region->dev_dirty = dm.dirty_ops;
			region->dev_fault = NULL;
			region->dev_pte_extra = dm.pte_extra;
			mm_region_insert(cur, region);
			/* The driver handed over its own reference above, so
			 * this record takes no dev_get -- but it is still a
			 * record, and the tracker counts records. */
			mm_region_census(region, 1);
			mm_merge_region_neighbours(cur, region);
			ret = (int64_t)vaddr;
			goto out;
		}
	}

	/* Demand paging: PRIVATE mappings (anonymous or file-backed) are not
	 * populated here at all — the page-fault handler materialises pages
	 * on first touch (zero-fill / file page-in).  Only MAP_SHARED stays
	 * eager: fork() must find real pages to share.
	 *
	 * MAP_FIXED over an existing mapping must not leave stale pages in
	 * place (a lazy region would otherwise never fault there and expose
	 * the old contents).  That teardown now happens for every MAP_FIXED
	 * path where vaddr is settled, above, which also stops the eager path
	 * from silently overwriting live PTEs and leaking the pages. */
	/* PROT_NONE takes the lazy path even when MAP_SHARED is asked for: the
	 * mapping has no accessible contents, so there is nothing for the eager
	 * path to share, and the fault handler above already refuses PROT_NONE
	 * regions.  Mapping it eagerly would hand out PAGE_PRESENT|PAGE_USER
	 * pages that are freely readable — i.e. PROT_NONE would not protect. */
	bool prot_none = !(prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
	if (!(flags & MAP_SHARED) || prot_none) {
		/* No unmap here: MAP_FIXED already tore down the old mapping,
		 * pages and region records both, where vaddr was settled. */
		if (backing)
			vfs_incref(backing);
		region->start = vaddr;
		region->length = length;
		region->prot = prot;
		region->flags = flags;
		region->fd = is_anonymous ? -1 : (int)fd;
		region->offset = offset;
		region->lazy = true;
		region->file = backing;
		region->no_write = shared_ro;
		/* a shared PROT_NONE mapping made accessible later writes
		 * back like the eager one below */
		region->wb_file = (flags & MAP_SHARED) && pre && pre->wb &&
				  pre->wb == backing;
		mm_region_insert(cur, region);
		mm_merge_region_neighbours(cur, region);
		ret = (int64_t)vaddr;
		goto out;
	}

	// Map pages (eager, MAP_SHARED only)
	uint64_t pages_mapped = 0;

	for (uint64_t off = 0; off < length; off += PAGE_SIZE) {
		uint64_t phys = 0;
		int filled = 0;

		/* read before the lock was taken (mmap_prefill) */
		if (backing && pre && pre->pages && off / PAGE_SIZE < pre->n) {
			phys = pre->pages[off / PAGE_SIZE];
			pre->pages[off / PAGE_SIZE] = 0;
			filled = 1;
		}
		if (!phys)
			phys = mm_allocate_physical_page();
		if (!phys) {
			// Unmap already-mapped pages on failure
			for (uint64_t cleanup = 0; cleanup < off;
			     cleanup += PAGE_SIZE) {
				mm_unmap_page_in_address_space(cur->pml4,
							       vaddr + cleanup);
			}
			ret = -ENOMEM;
			goto out;
		}

		/* No memset in production: mm_allocate_physical_page already
		 * zeroed the page (double-zeroing every anonymous page slowed
		 * each process start — rtld/malloc mmap hundreds of pages).
		 * DEBUG builds poison on alloc, so zero explicitly there:
		 * anon mmap pages must read as zero in userspace. */
#if DEBUG
		if (!filled)
			mm_memset(phys_to_virt(phys), 0, PAGE_SIZE);
#endif

		/* For file-backed mappings, the content -- read by position,
		 * leaving the descriptor's offset alone.  Normally done
		 * already, before the lock (mmap_prefill); here only when that
		 * could not be. */
		if (backing && !filled)
			(void)vfs_pread(backing, phys_to_virt(phys), PAGE_SIZE,
					(long)(offset + off));

		if (!mm_map_page_in_address_space(cur->pml4, vaddr + off, phys,
						  page_flags)) {
			mm_free_physical_page(phys);
			// Unmap already-mapped pages on failure
			for (uint64_t cleanup = 0; cleanup < off;
			     cleanup += PAGE_SIZE) {
				mm_unmap_page_in_address_space(cur->pml4,
							       vaddr + cleanup);
			}
			ret = -ENOMEM;
			goto out;
		}
		pages_mapped++;
	}

	// Record the mapping
	region->start = vaddr;
	region->length = length;
	region->prot = prot;
	region->flags = flags;
	region->fd = is_anonymous ? -1 : (int)fd;
	region->offset = offset;
	region->lazy = false;
	region->file = NULL;
	/* A shared mapping of a file on a disk filesystem: the pages above
	 * are this address space's copies of the file's, and what is written
	 * into them goes back to the file (msync, munmap, exec, exit -- see
	 * mm_region_writes_back()).  The record pins the file for that, as
	 * every file-backed record does.  Any other file keeps the plain
	 * copy it always had. */
	if (backing && pre && pre->wb == backing) {
		vfs_incref(backing);
		region->file = backing;
		region->wb_file = true;
	}
	mm_region_insert(cur, region);
	mm_merge_region_neighbours(cur, region);

	ret = (int64_t)vaddr;
	goto out;

out:
	if (backing)
		fdput(backing);
	return ret;
}

int64_t sys_mmap(uint64_t addr, uint64_t length, uint64_t prot,
		 uint64_t flags, uint64_t fd, uint64_t offset)
{
	int64_t ret;
	struct mmap_prefill pre = { NULL, 0, NULL };

	if (flags & MAP_HUGETLB)
		return -ENOMEM;

	/* A mapping of /dev/zero is zero-filled memory of its own --
	 * private or shared as asked, like MAP_ANONYMOUS -- never pages read
	 * from the device.  The descriptor still has to be open for reading,
	 * as for any mapping. */
	if (!(flags & MAP_ANONYMOUS) && (int64_t)fd >= 0) {
		task_t *cur = sched_current();
		vfs_file_t *zf = cur ? fdget(cur, (int)fd) : NULL;

		if (zf && devfs_is_zero(zf)) {
			int readable = file_may_read(zf);

			fdput(zf);
			if (!readable)
				return -EACCES;
			flags |= MAP_ANONYMOUS;
			fd = (uint64_t)-1;
			offset = 0;
		} else if (zf) {
			fdput(zf);
		}
	}

	if ((flags & MAP_SHARED) && !(flags & MAP_ANONYMOUS) &&
	    (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) && length &&
	    length <= (1ULL << 30))
		mmap_prefill(&pre, fd, PAGE_ALIGN(length), offset);
	pre.wb = mmap_writeback_file(flags, fd);
	RUN_WRITE_LOCKED_RET(
		ret, mmap_locked(addr, length, prot, flags, fd, offset, NULL, &pre));
	mmap_prefill_release(&pre);

	/* MAP_POPULATE: touch every page now.  Done after the address-space
	 * lock is dropped because the fault handlers take it for reading
	 * themselves; nothing else can move the region in between, the
	 * caller is the only one who knows the address yet. */
	if (ret >= 0 && (flags & MAP_POPULATE))
		mm_prefault_user_range((uint64_t)ret, PAGE_ALIGN(length),
				       (prot & PROT_WRITE) != 0);
	return ret;
}

/* A mapping of `file' made on the caller's behalf from inside the kernel
 * (a driver ioctl that answers with an address): the same as mmap(2) of
 * that file with no address hint, except that no descriptor is named.
 * Returns the address or a negative errno. */
int64_t mm_mmap_file(vfs_file_t *file, uint64_t length, uint64_t prot,
		     uint64_t flags, uint64_t offset)
{
	int64_t ret;

	if (!file)
		return -EBADF;
	RUN_WRITE_LOCKED_RET(ret, mmap_locked(0, length, prot, flags,
					      (uint64_t)-1, offset, file, NULL));
	return ret;
}

// SYS_MUNMAP - unmap memory
static int64_t sys_munmap_locked(uint64_t addr, uint64_t length)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;
	cur = task_mm_owner(cur); // regions/pml4 live on the group leader

	if (addr == 0 || length == 0) {
		return -EINVAL;
	}
	if (addr & (PAGE_SIZE - 1)) {
		return -EINVAL;
	}

	if (addr >= TASK_SIZE || length > TASK_SIZE - addr) {
		return -EINVAL;
	}

	length = PAGE_ALIGN(length);

	/* Handles the common case of a single munmap call covering multiple
	 * contiguous MAP_FIXED regions (e.g. the full span of a DSO). */
	int found = mm_unmap_range_and_regions(cur, addr, length);

	return found < 0 ? found : found ? 0 : -EINVAL;
}

int64_t sys_munmap(uint64_t addr, uint64_t length)
{
	RUN_WRITE_LOCKED(sys_munmap_locked(addr, length));
}

/* msync(2).  A shared mapping of a file on a disk filesystem has what was
 * stored into it written to the file (MS_ASYNC as well: written here, before
 * the call returns, so read() sees it at once); MS_SYNC also flushes the file
 * to the medium; MS_INVALIDATE then shows the file's current contents in the
 * mapping.  Every other kind of mapping has nothing to write and succeeds.
 *
 * EINVAL: an unaligned address, an unknown flag, or MS_ASYNC with MS_SYNC.
 * ENOMEM: part of the range is not mapped (the mapped rest is still done). */
int64_t sys_msync(uint64_t addr, uint64_t length, uint64_t flags)
{
	uint64_t end;

	if (flags & ~(uint64_t)(MS_ASYNC | MS_INVALIDATE | MS_SYNC))
		return -EINVAL;
	if (addr & (PAGE_SIZE - 1))
		return -EINVAL;
	if ((flags & MS_ASYNC) && (flags & MS_SYNC))
		return -EINVAL;
	if (length > ~0ULL - (PAGE_SIZE - 1))
		return -ENOMEM;
	length = PAGE_ALIGN(length);
	end = addr + length;
	if (end < addr)
		return -ENOMEM;
	if (end == addr)
		return 0;
	return mm_msync(addr, end, (int)flags);
}
