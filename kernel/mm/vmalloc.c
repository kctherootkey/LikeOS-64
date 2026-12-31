/*
 * The kernel's vmalloc area, and the kernel stacks in it.  See vmalloc.h.
 *
 * One balanced tree holds all pieces by address, and each knows the free
 * space in front of it and the largest such space below it in the tree: the
 * first gap that is large enough, the piece an address belongs to, adding one
 * and removing one are a walk down the tree each.  A free gap has no node, so
 * a piece costs one allocation, and nothing is ever joined.
 *
 * The page tables are changed without a lock: a table of the kernel's half
 * is never taken away again, and an entry belongs to whoever has the address.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/dev/rand/hwrand.h>
#include <kernel/dev/rand/random.h>
#include <kernel/io/console.h>
#include <kernel/ke/preempt.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/uapi/bug.h>

#define LARGE_PAGE (512ULL * PAGE_SIZE)

/* This many unmapped pages are worth a flush on all processors. */
#define VM_LAZY_PAGES 512

struct vm_piece {
	uint64_t start;
	uint64_t end; /* behind the unmapped page */
	uint64_t gap; /* free bytes in front of `start' */
	uint64_t max_gap; /* the largest gap here and below in the tree */
	struct vm_piece *child[2];
	struct vm_piece *next; /* given back */
	uint8_t height;
	bool owns; /* its pages go with it */
	bool large; /* put in the window for these */
	bool dead;
};

/* A page given back.  Nobody else has it, so the list is kept in the pages
 * themselves (seen through the direct map). */
struct vm_dead_page {
	uint64_t next; /* physical address, 0: the last */
	uint64_t slot; /* the stack's, plus 1; 0: none, or not its last page */
};

struct vm_dead_list {
	uint64_t first, last;
};

/* Where pieces are put: at base plus something below `span', or below four
 * times what is in use. */
struct vm_window {
	uint64_t base;
	uint64_t span;
	uint64_t used;
};

/* Everything here is changed under this lock. */
static spinlock_t vm_lock = SPINLOCK_INIT("vmalloc");
static struct vm_piece *vm_tree;
static struct vm_piece vm_end; /* no piece: its gap is the space at the end */
static uint64_t vm_start;
static struct vm_window vm_small = { .span = 1ULL << 30 };
static struct vm_window vm_large = { .span = 64ULL << 30 };
static struct vm_piece *vm_dead;
static struct vm_dead_list vm_dead_pages;
static uint64_t vm_lazy; /* pages unmapped since the last flush began */
static uint64_t vm_early_key[2];
static bool vm_fixed; /* nothing is drawn at random */

/* ---- random numbers ---- */

static uint64_t vm_random(void)
{
	static uint64_t pool[8];
	static unsigned int left;
	uint64_t v;

	if (vm_fixed)
		return 0;
	if (!left) {
		if (random_get_bytes(pool, sizeof(pool), 0) !=
		    (int)sizeof(pool)) {
			/* The framebuffer is mapped before random_init(). */
			static uint64_t n;
			uint64_t t[2] = { hw_jitter_sample(), n++ };

			return siphash_2_4((const uint8_t *)vm_early_key, t,
					   sizeof(t));
		}
		left = 8;
	}
	v = pool[--left];
	pool[left] = 0;
	return v;
}

uint64_t vmalloc_random(void)
{
	uint64_t flags, v;

	spin_lock_irqsave(&vm_lock, &flags);
	v = vm_random();
	spin_unlock_irqrestore(&vm_lock, flags);
	return v;
}

/* ---- the tree ---- */

static inline int height(const struct vm_piece *p)
{
	return p ? p->height : 0;
}

static struct vm_piece *update(struct vm_piece *p)
{
	uint64_t max = p->gap;

	for (int i = 0; i < 2; i++)
		if (p->child[i] && p->child[i]->max_gap > max)
			max = p->child[i]->max_gap;
	p->max_gap = max;
	p->height = (uint8_t)(1 + (height(p->child[0]) > height(p->child[1]) ?
					   height(p->child[0]) :
					   height(p->child[1])));
	return p;
}

/* The child on `side' comes up. */
static struct vm_piece *rotate(struct vm_piece *p, int side)
{
	struct vm_piece *c = p->child[side];

	p->child[side] = c->child[!side];
	c->child[!side] = update(p);
	return update(c);
}

static struct vm_piece *balance(struct vm_piece *p)
{
	for (int side = 0; side < 2; side++) {
		struct vm_piece *c = p->child[side];

		if (height(c) <= height(p->child[!side]) + 1)
			continue;
		if (height(c->child[!side]) > height(c->child[side]))
			p->child[side] = rotate(c, !side);
		return rotate(p, side);
	}
	return update(p);
}

static struct vm_piece *tree_add(struct vm_piece *t, struct vm_piece *p)
{
	int side;

	if (!t)
		return update(p);
	side = p->start > t->start;
	t->child[side] = tree_add(t->child[side], p);
	return balance(t);
}

static struct vm_piece *tree_take_first(struct vm_piece *t,
					struct vm_piece **first)
{
	if (!t->child[0]) {
		*first = t;
		return t->child[1];
	}
	t->child[0] = tree_take_first(t->child[0], first);
	return balance(t);
}

static struct vm_piece *tree_remove(struct vm_piece *t, struct vm_piece *p)
{
	struct vm_piece *next;

	if (t != p) {
		int side = p->start > t->start;

		t->child[side] = tree_remove(t->child[side], p);
		return balance(t);
	}
	/* (the gap of a lone child on the right may have grown) */
	if (!p->child[0] || !p->child[1])
		return p->child[1] ? update(p->child[1]) : p->child[0];
	t = tree_take_first(p->child[1], &next);
	next->child[0] = p->child[0];
	next->child[1] = t;
	return balance(next);
}

/* The lowest piece that begins at `addr' or above. */
static struct vm_piece *tree_from(uint64_t addr)
{
	struct vm_piece *p = vm_tree, *best = NULL;

	while (p) {
		if (p->start >= addr) {
			best = p;
			p = p->child[0];
		} else {
			p = p->child[1];
		}
	}
	return best;
}

/* The lowest address from `lo' on where `size' bytes are free, 0: nowhere.
 * Only along the edge that `lo' makes can a subtree with a large enough gap
 * turn out to be of no use. */
static uint64_t tree_fit(const struct vm_piece *p, uint64_t lo, uint64_t size)
{
	while (p && p->max_gap >= size) {
		if (p->start > lo) {
			uint64_t at = tree_fit(p->child[0], lo, size);

			if (at)
				return at;
			at = p->start - p->gap;
			if (at < lo)
				at = lo;
			if (p->start - at >= size)
				return at;
		}
		p = p->child[1];
	}
	return 0;
}

static void piece_insert(struct vm_piece *p)
{
	struct vm_piece *next = tree_from(p->start);

	/* `next' stays above `p' in the tree, so its new gap is seen on the
	 * way back up. */
	p->gap = p->start - (next->start - next->gap);
	next->gap = next->start - p->end;
	p->child[0] = p->child[1] = NULL;
	vm_tree = tree_add(vm_tree, p);
}

static void piece_remove(struct vm_piece *p)
{
	tree_from(p->end)->gap += p->end - p->start + p->gap;
	vm_tree = tree_remove(vm_tree, p);
}

/* ---- giving back ---- */

static void dead_page(struct vm_dead_list *l, uint64_t phys, uint64_t slot)
{
	struct vm_dead_page *d = phys_to_virt(phys);

	d->next = 0;
	d->slot = slot;
	if (l->last)
		((struct vm_dead_page *)phys_to_virt(l->last))->next = phys;
	else
		l->first = phys;
	l->last = phys;
}

/* Nothing is mapped in [va, end) any more.  The pages go on the list, if
 * there is one. */
static void unmap(uint64_t va, uint64_t end, struct vm_dead_list *l)
{
	while (va < end) {
		uint64_t size, *e = mm_leaf_entry(va, &size);

		if (!e || size > PAGE_SIZE) {
			if (e)
				__atomic_store_n(e, 0, __ATOMIC_RELAXED);
			va = (va & ~(size - 1)) + size;
			continue;
		}
		do {
			uint64_t old = *e;

			__atomic_store_n(e, 0, __ATOMIC_RELAXED);
			if (l && (old & PAGE_PRESENT))
				dead_page(l, old & PTE_ADDR_MASK, 0);
			e++;
			va += PAGE_SIZE;
		} while (va < end && (va & (LARGE_PAGE - 1)));
	}
}

/* These wait for the next flush, together with what is there already. */
static void vm_dead_add(struct vm_piece *first, struct vm_piece *last,
			const struct vm_dead_list *l, uint64_t pages)
{
	uint64_t flags;

	spin_lock_irqsave(&vm_lock, &flags);
	if (first) {
		last->next = vm_dead;
		vm_dead = first;
	}
	if (l->first) {
		if (vm_dead_pages.last)
			((struct vm_dead_page *)phys_to_virt(
				 vm_dead_pages.last))->next = l->first;
		else
			vm_dead_pages.first = l->first;
		vm_dead_pages.last = l->last;
	}
	__atomic_store_n(&vm_lazy, vm_lazy + pages, __ATOMIC_RELAXED);
	spin_unlock_irqrestore(&vm_lock, flags);
}

static void stack_slots_free(const uint64_t *slot, unsigned int n);

static void vm_flush(bool always)
{
	struct vm_piece *p, *dead;
	struct vm_dead_list pages;
	uint64_t phys, flags, batch[MM_FREE_BATCH_MAX];
	unsigned int n = 0;
	bool done = true;

	spin_lock_irqsave(&vm_lock, &flags);
	dead = vm_dead;
	pages = vm_dead_pages;
	vm_dead = NULL;
	vm_dead_pages.first = vm_dead_pages.last = 0;
	always |= vm_lazy != 0;
	vm_lazy = 0;
	spin_unlock_irqrestore(&vm_lock, flags);
	if (!always)
		return;

	if (sched_is_smp())
		done = smp_tlb_shootdown_kernel_sync(); /* this one too */
	else
		mm_flush_all_tlb();
	if (!done) {
		/* A processor did not answer and may still use all of this.
		 * It counts as one page, so that not everybody who comes by
		 * waits for that processor again. */
		for (p = dead; p && p->next; p = p->next)
			;
		vm_dead_add(dead, p, &pages, 1);
		return;
	}

	while (dead) {
		/* (a few at a time: interrupts are off) */
		struct vm_piece *gone = dead;

		spin_lock_irqsave(&vm_lock, &flags);
		for (int i = 0; dead && i < 16; i++) {
			piece_remove(dead);
			dead = dead->next;
		}
		spin_unlock_irqrestore(&vm_lock, flags);
		while (gone != dead) {
			p = gone;
			gone = p->next;
			kfree(p);
		}
	}
	phys = pages.first;
	while (phys) {
		uint64_t slot[MM_FREE_BATCH_MAX];
		unsigned int slots = 0;

		for (n = 0; phys && n < MM_FREE_BATCH_MAX; n++) {
			struct vm_dead_page *d = phys_to_virt(phys);

			batch[n] = phys;
			phys = d->next;
			if (d->slot)
				slot[slots++] = d->slot - 1;
			d->next = d->slot = 0;
		}
		mm_free_physical_pages_batch(batch, n);
		if (slots)
			stack_slots_free(slot, slots);
	}
}

void vmalloc_flush(void)
{
	might_sleep();
	vm_flush(true);
}

/* Enough has come together, and here is somebody who may wait for the other
 * processors. */
static inline void vm_flush_if_due(void)
{
	if (__atomic_load_n(&vm_lazy, __ATOMIC_RELAXED) >= VM_LAZY_PAGES &&
	    preemptible())
		vm_flush(false);
}

/* `pages' were unmapped: remember what can be used again after a flush. */
static void vm_give_back(struct vm_piece *p, struct vm_dead_list *l,
			 uint64_t pages)
{
	vm_dead_add(p, p, l, pages);
	vm_flush_if_due();
}

/* ---- pieces ---- */

/* Room for `pages' and the unmapped one behind them.  With `large' the
 * address has the same distance from a multiple of 2 MB as `phys'. */
static struct vm_piece *piece_new(uint64_t pages, bool large, uint64_t phys)
{
	struct vm_window *w = large ? &vm_large : &vm_small;
	uint64_t bytes = (pages + 1) * PAGE_SIZE;
	uint64_t need = bytes + (large ? LARGE_PAGE - PAGE_SIZE : 0);
	struct vm_piece *p;

	vm_flush_if_due();
	if (!pages || pages > VMALLOC_MAX_BYTES / PAGE_SIZE)
		return NULL;
	p = kalloc(sizeof(*p));
	if (!p)
		return NULL;
	for (int again = 0;; again = 1) {
		uint64_t flags, span, at;

		spin_lock_irqsave(&vm_lock, &flags);
		span = w->used * 4 > w->span ? w->used * 4 : w->span;
		at = tree_fit(vm_tree,
			      w->base + PAGE_ALIGN_DOWN(vm_random() % span),
			      need);
		if (!at)
			at = tree_fit(vm_tree, vm_start, need);
		if (at) {
			if (large)
				at += (phys - at) & (LARGE_PAGE - 1);
			p->start = at;
			p->end = at + bytes;
			p->large = large;
			p->dead = false;
			piece_insert(p);
			w->used += bytes;
		}
		spin_unlock_irqrestore(&vm_lock, flags);
		if (at)
			return p;
		if (again || !vm_lazy || !preemptible())
			break;
		vm_flush(false); /* what was given back may be enough */
	}
	kfree(p);
	return NULL;
}

/* The piece that begins at `addr'; it is out of use from now on. */
static struct vm_piece *piece_take(uint64_t addr, bool owns)
{
	struct vm_piece *p;
	uint64_t flags;

	spin_lock_irqsave(&vm_lock, &flags);
	p = tree_from(addr);
	if (p && (p->start != addr || p == &vm_end || p->dead ||
		  p->owns != owns))
		p = NULL;
	if (p) {
		p->dead = true;
		(p->large ? &vm_large : &vm_small)->used -= p->end - p->start;
	}
	spin_unlock_irqrestore(&vm_lock, flags);
	return p;
}

static void piece_free(struct vm_piece *p)
{
	struct vm_dead_list l = { 0, 0 };

	unmap(p->start, p->end - PAGE_SIZE, p->owns ? &l : NULL);
	vm_give_back(p, &l, (p->end - p->start) / PAGE_SIZE - 1);
}

/* Maps the page of each address: `phys' names them, or they are new ones.
 * What is mapped already when that fails is for the caller to take away. */
static bool map_pages(uint64_t va, const uint64_t *phys, size_t n,
		      uint64_t flags)
{
	uint64_t *e = NULL;

	for (size_t i = 0; i < n; i++, va += PAGE_SIZE, e++) {
		uint64_t page;

		if (!i || !(va & (LARGE_PAGE - 1)))
			e = mm_kernel_entry(va, false);
		if (!e)
			return false;
		page = phys ? phys[i] : mm_allocate_physical_page();
		if (!page)
			return false;
		__atomic_store_n(e, page | flags, __ATOMIC_RELAXED);
	}
	return true;
}

#define VM_MEMORY (PAGE_PRESENT | PAGE_WRITABLE | PAGE_GLOBAL | PAGE_NO_EXECUTE)

void *vmalloc(size_t size)
{
	size_t n = size / PAGE_SIZE + (size % PAGE_SIZE != 0);
	struct vm_piece *p = piece_new(n, false, 0);

	if (!p)
		return NULL;
	p->owns = true;
	if (!map_pages(p->start, NULL, n, VM_MEMORY)) {
		vfree((void *)p->start);
		return NULL;
	}
	return (void *)p->start;
}

void *vzalloc(size_t size)
{
	void *addr = vmalloc(size);

#if DEBUG /* else a new page is empty */
	if (addr)
		mm_memset(addr, 0, size);
#endif
	return addr;
}

void vfree(const void *addr)
{
	struct vm_piece *p;

	if (!addr)
		return;
	p = piece_take((uint64_t)addr, true);
	if (!WARN(!p, "vfree of %p, which vmalloc did not return", addr))
		piece_free(p);
}

void *vmap(const uint64_t *phys, size_t n, uint64_t flags)
{
	struct vm_piece *p = piece_new(n, false, 0);

	if (!p)
		return NULL;
	p->owns = false;
	if (!map_pages(p->start, phys, n, flags)) {
		vunmap((void *)p->start);
		return NULL;
	}
	return (void *)p->start;
}

static void unmap_piece(uint64_t addr, const char *what)
{
	struct vm_piece *p = piece_take(addr, false);

	if (!WARN(!p, "%s of %p, where nothing was mapped", what,
		  (void *)addr))
		piece_free(p);
}

void vunmap(const void *addr)
{
	if (addr)
		unmap_piece((uint64_t)addr, "vunmap");
}

/* ---- device memory ---- */

#define MSR_MTRR_CAP 0xFE
#define MSR_MTRR_DEF_TYPE 0x2FF
#define MSR_MTRR_PHYS_BASE(i) (0x200 + 2 * (i))
#define MSR_MTRR_PHYS_MASK(i) (0x201 + 2 * (i))
#define MTRR_MAX 16

struct mtrr_ranges {
	unsigned int n; /* MTRR_MAX + 1: more than fit here */
	uint64_t base[MTRR_MAX], mask[MTRR_MAX];
};

static inline uint64_t rdmsr(uint32_t msr)
{
	uint32_t lo, hi;

	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static void mtrr_read(struct mtrr_ranges *m)
{
	uint32_t a = 1, b, c = 0, d;
	unsigned int n;

	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	if (!(d & (1u << 12)) ||
	    !(rdmsr(MSR_MTRR_DEF_TYPE) & (1u << 11)))
		return;
	n = rdmsr(MSR_MTRR_CAP) & 0xFF;
	for (unsigned int i = 0; i < n; i++) {
		uint64_t mask = rdmsr(MSR_MTRR_PHYS_MASK(i));

		if (!(mask & (1u << 11)))
			continue;
		if (m->n == MTRR_MAX) {
			m->n++;
			return;
		}
		m->base[m->n] = rdmsr(MSR_MTRR_PHYS_BASE(i)) & PTE_ADDR_MASK;
		m->mask[m->n++] = mask & PTE_ADDR_MASK;
	}
}

/* May these 2 MB be one page?  Not when a range of the firmware's memory
 * types begins or ends inside: how the processor then caches the page is not
 * defined. */
static bool mtrr_same_type(const struct mtrr_ranges *m, uint64_t phys)
{
	if (m->n > MTRR_MAX || phys < 0x100000)
		return false;
	for (unsigned int i = 0; i < m->n; i++)
		if ((m->mask[i] & (LARGE_PAGE - 1)) &&
		    !((phys ^ m->base[i]) & m->mask[i] & ~(LARGE_PAGE - 1)))
			return false;
	return true;
}

/* Not under a spinlock, even with interrupts on: this can flush, which waits
 * for the other processors, and preemptible() knows nothing of spinlocks. */
void *ioremap(uint64_t phys, size_t size, uint64_t flags)
{
	uint64_t offset = phys & (PAGE_SIZE - 1), va, end;
	struct mtrr_ranges mtrr;
	struct vm_piece *p;
	bool large;

	phys -= offset;
	size += offset;
	if (size <= offset || phys + size < phys)
		return NULL;
	size = PAGE_ALIGN(size);
	large = size >= LARGE_PAGE;
	p = piece_new(size / PAGE_SIZE, large, phys);
	if (!p) {
		kprintf("ioremap: no room for %lu pages\n", size / PAGE_SIZE);
		return NULL;
	}
	p->owns = false;
	mtrr.n = 0;
	if (large)
		mtrr_read(&mtrr);
	va = p->start;
	end = va + size;
	while (va < end) {
		uint64_t *e = NULL, n = LARGE_PAGE, page = PAGE_SIZE_FLAG;

		if (large && !(va & (LARGE_PAGE - 1)) && end - va >= n &&
		    mtrr_same_type(&mtrr, phys))
			e = mm_kernel_entry(va, true);
		if (!e) {
			/* up to where a large page could begin */
			n = PAGE_SIZE;
			page = 0;
			e = mm_kernel_entry(va, false);
		}
		if (!e) {
			iounmap((void *)p->start);
			return NULL;
		}
		do {
			__atomic_store_n(e++, phys | flags | page,
					 __ATOMIC_RELAXED);
			va += n;
			phys += n;
		} while (n == PAGE_SIZE && va < end &&
			 (va & (LARGE_PAGE - 1)));
	}
	return (void *)(p->start + offset);
}

void iounmap(const volatile void *addr)
{
	if (addr)
		unmap_piece((uint64_t)addr & ~(uint64_t)(PAGE_SIZE - 1),
			    "iounmap");
}

/* ---- kernel stacks ---- */

/* The stacks of tasks are all of one size and come and go all the time.  They
 * have a piece of the area for themselves, cut into slots, the unmapped page
 * below each stack first.  A new one gets a free slot at random, out of the
 * first ones: at least 1024, and four times as many as are in use. */
#define STACK_SLOT_BYTES (PAGE_SIZE + KERNEL_STACK_SIZE)
#define STACK_SLOTS 65536
#define STACK_SLOTS_FIRST 1024
static struct vm_piece stack_area;
static uint64_t stack_used[STACK_SLOTS / 64];
static uint64_t stack_count;

/* A few stacks of ended tasks, still mapped, for the next ones. */
#define STACK_MAX_KEPT 16
static void *stack_kept[STACK_MAX_KEPT];
static unsigned int stack_kept_count;

/* A free slot, STACK_SLOTS: none.  Under vm_lock. */
static uint64_t stack_slot_take(void)
{
	uint64_t slots = STACK_SLOTS_FIRST, at, words;

	while (slots < STACK_SLOTS && slots < 4 * stack_count)
		slots *= 2;
	words = slots / 64;
	at = vm_random() & (slots - 1);
	for (uint64_t i = 0; i <= words; i++) {
		uint64_t w = (at / 64 + i) & (words - 1), free = ~stack_used[w];

		if (!i)
			free &= ~0ULL << (at % 64);
		if (!free)
			continue;
		at = (uint64_t)__builtin_ctzll(free);
		stack_used[w] |= 1ULL << at;
		stack_count++;
		return w * 64 + at;
	}
	return STACK_SLOTS;
}

static void stack_slots_free(const uint64_t *slot, unsigned int n)
{
	uint64_t flags;

	spin_lock_irqsave(&vm_lock, &flags);
	for (unsigned int i = 0; i < n; i++)
		stack_used[slot[i] / 64] &= ~(1ULL << (slot[i] % 64));
	stack_count -= n;
	spin_unlock_irqrestore(&vm_lock, flags);
}

static void stack_unmap(uint64_t base, uint64_t slot)
{
	struct vm_dead_list l = { 0, 0 };
	uint64_t flags;

	unmap(base, base + KERNEL_STACK_SIZE, &l);
	if (l.last) {
		((struct vm_dead_page *)phys_to_virt(l.last))->slot = slot + 1;
		vm_give_back(NULL, &l, KERNEL_STACK_SIZE / PAGE_SIZE);
		return;
	}
	/* never had a page */
	spin_lock_irqsave(&vm_lock, &flags);
	stack_used[slot / 64] &= ~(1ULL << (slot % 64));
	stack_count--;
	spin_unlock_irqrestore(&vm_lock, flags);
}

static void *stack_new(size_t usable_size)
{
	uint64_t flags, slot = STACK_SLOTS, base;
	void *kept = NULL;

	if (usable_size != KERNEL_STACK_SIZE)
		return vzalloc(usable_size);

	vm_flush_if_due();
	spin_lock_irqsave(&vm_lock, &flags);
	if (stack_kept_count)
		kept = stack_kept[--stack_kept_count];
	else
		slot = stack_slot_take();
	spin_unlock_irqrestore(&vm_lock, flags);
	if (kept) {
		mm_memset(kept, 0, usable_size); /* as a new one is */
		return kept;
	}
	if (slot == STACK_SLOTS)
		return vzalloc(usable_size);
	base = stack_area.start + slot * STACK_SLOT_BYTES + PAGE_SIZE;
	if (!map_pages(base, NULL, KERNEL_STACK_SIZE / PAGE_SIZE, VM_MEMORY)) {
		stack_unmap(base, slot);
		return NULL;
	}
#if DEBUG
	mm_memset((void *)base, 0, usable_size);
#endif
	return (void *)base;
}

/* Not under a spinlock: see ioremap(). */
void *mm_alloc_guarded_kstack(size_t usable_size)
{
	void *stack;

	if (!usable_size || (usable_size & (PAGE_SIZE - 1)))
		return NULL;
	stack = stack_new(usable_size);
	if (!stack && __atomic_load_n(&vm_lazy, __ATOMIC_RELAXED) &&
	    preemptible()) {
		vm_flush(false); /* what was given back may be enough */
		stack = stack_new(usable_size);
	}
	return stack;
}

void mm_free_guarded_kstack(void *stack_base, size_t usable_size)
{
	uint64_t base = (uint64_t)stack_base, flags;

	if (!stack_base || !usable_size || (usable_size & (PAGE_SIZE - 1)))
		return;
	if (usable_size == KERNEL_STACK_SIZE) {
		bool keep;

		spin_lock_irqsave(&vm_lock, &flags);
		keep = stack_kept_count < STACK_MAX_KEPT;
		if (keep)
			stack_kept[stack_kept_count++] = stack_base;
		spin_unlock_irqrestore(&vm_lock, flags);
		if (keep)
			return;
	}
	if (base > stack_area.start && base < stack_area.end)
		stack_unmap(base, (base - stack_area.start) / STACK_SLOT_BYTES);
	else
		vfree(stack_base);
}

/* ---- the beginning ---- */

/* A window's place: a random multiple of 1 GB that leaves it some room. */
static uint64_t window_base(uint64_t bytes, uint64_t room)
{
	return vm_start +
	       vm_random() % ((bytes - room) >> 30) * (1ULL << 30);
}

void vmalloc_init(uint64_t bytes, const uint64_t key[2])
{
	uint64_t at;

	vm_fixed = !key;
	if (key) {
		vm_early_key[0] = key[0];
		vm_early_key[1] = key[1];
	}
	/* The page below the first piece is to be free as well. */
	vm_start = VMALLOC_BASE + PAGE_SIZE;
	vm_end.start = vm_end.end = VMALLOC_BASE + bytes;
	vm_end.gap = vm_end.start - vm_start;
	vm_tree = update(&vm_end);

	vm_small.base = window_base(bytes, 4 * vm_small.span);
	vm_large.base = window_base(bytes, 4 * vm_large.span);
	if (vm_fixed) /* apart from the small pages */
		vm_large.base += (bytes >> 31) << 30;
	at = window_base(bytes, 4ULL << 30) +
	     PAGE_ALIGN_DOWN(vm_random() % (1ULL << 30));
	stack_area.start = at;
	stack_area.end = at + (uint64_t)STACK_SLOTS * STACK_SLOT_BYTES +
			 PAGE_SIZE;
	stack_area.dead = true; /* for nobody to free */
	piece_insert(&stack_area);
}
