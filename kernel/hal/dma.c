// LikeOS -- generic DMA memory API (see dma.h)
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/hal/dma.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h> /* errno values */

/* ==========================================================================
 * Physical memory helpers
 * ========================================================================== */

/* Largest alignment kdma_alloc_coherent promises (4 MB, in pages). */
#define KDMA_MAX_ALIGN_PAGES 1024u

static spinlock_t kdma_lock = SPINLOCK_INIT("kdma");
static struct kdma_stats kdma_st;

static void kdma_stat_add(uint64_t *field, int64_t delta)
{
	__atomic_fetch_add(field, (uint64_t)delta, __ATOMIC_RELAXED);
}

/* [phys, phys + len) addressable by the device and inside the direct map. */
static bool kdma_range_ok(uint64_t phys, uint64_t len, uint64_t mask)
{
	if (!phys || !len)
		return false;
	if (phys + len - 1 < phys) /* wraps */
		return false;
	if (phys + len - 1 > mask)
		return false;
	return is_phys_in_direct_map(phys + len - 1);
}

static size_t kdma_pages(size_t size)
{
	return (size + PAGE_SIZE - 1) / PAGE_SIZE;
}

static size_t kdma_align_pages(size_t pages)
{
	size_t a = 1;

	while (a < pages && a < KDMA_MAX_ALIGN_PAGES)
		a <<= 1;
	return a;
}

/* Contiguous direct-mapped pages below the mask, or 0.
 *
 * The ordinary allocation prefers memory below 4 GB (next fit), which is
 * what masks of 32 bits and more need.  A narrower mask (30-bit DMA
 * engines of old Broadcom cores, 24-bit ISA-era parts) and an ordinary
 * run that came back above the mask (low memory fragmented, the run
 * served from above 4 GB) take the mask-limited allocation: first fit
 * from the bottom of memory, never above the mask. */
static uint64_t kdma_get_pages(size_t pages, size_t align_pages, uint64_t mask)
{
	uint64_t p = 0;
	uint64_t len = (uint64_t)pages * PAGE_SIZE;

	if (mask >= DMA_BIT_MASK(32)) {
		if (align_pages > 1)
			p = mm_allocate_contiguous_pages_aligned(pages,
								 align_pages);
		else
			p = mm_allocate_contiguous_pages(pages);
		if (p && kdma_range_ok(p, len, mask) &&
		    !(p & (align_pages * PAGE_SIZE - 1)))
			return p;
		if (p) {
			mm_free_contiguous_pages(p, pages);
			p = 0;
		}
	}
	p = mm_allocate_contiguous_pages_below(pages, align_pages, mask);
	if (!p)
		return 0;
	if (!kdma_range_ok(p, len, mask) ||
	    (p & (align_pages * PAGE_SIZE - 1))) {
		/* cannot happen: the limited allocation honours both */
		WARN_ON_ONCE(1);
		mm_free_contiguous_pages(p, pages);
		return 0;
	}
	return p;
}

/* ==========================================================================
 * Coherent memory
 * ========================================================================== */

void *kdma_alloc_coherent(uint64_t mask, size_t size, dma_addr_t *handle)
{
	size_t pages;
	uint64_t p;

	if (handle)
		*handle = DMA_MAPPING_ERROR;
	if (!size || !handle || size > (1ULL << 40))
		goto fail;
	if (!mask)
		mask = DMA_BIT_MASK(32);
	pages = kdma_pages(size);
	p = kdma_get_pages(pages, kdma_align_pages(pages), mask);
	if (!p)
		goto fail;
	kmemset(phys_to_virt(p), 0, pages * PAGE_SIZE);
	kdma_stat_add(&kdma_st.coherent_bytes, (int64_t)(pages * PAGE_SIZE));
	*handle = p;
	return phys_to_virt(p);
fail:
	kdma_stat_add(&kdma_st.failures, 1);
	return NULL;
}

void kdma_free_coherent(size_t size, void *vaddr, dma_addr_t handle)
{
	size_t pages;

	if (!vaddr || !size)
		return;
	if (WARN_ON(virt_to_phys(vaddr) != handle))
		return; /* leak rather than free somebody else's pages */
	pages = kdma_pages(size);
	mm_free_contiguous_pages(handle, pages);
	kdma_stat_add(&kdma_st.coherent_bytes, -(int64_t)(pages * PAGE_SIZE));
}

/* ==========================================================================
 * Streaming mappings and bounce buffers
 * ========================================================================== */

/* A live bounce buffer.  Records come from a static pool so a mapping can
 * be made with interrupts off.  (A host test whose packet buffers all
 * bounce, the receive rings of a driver kept full, raises the count.) */
#ifndef KDMA_BOUNCE_RECORDS
#define KDMA_BOUNCE_RECORDS 2048
#endif

struct kdma_bounce {
	struct kdma_bounce *next; /* live list / free list */
	uint64_t bus; /* bounce pages (phys == bus) */
	size_t size; /* bytes mapped */
	size_t pages;
	void *orig; /* the caller's buffer (kernel address) */
	int dir;
};

static struct kdma_bounce kdma_records[KDMA_BOUNCE_RECORDS];
static struct kdma_bounce *kdma_free_records;
static struct kdma_bounce *kdma_live;
static int kdma_records_ready;
static volatile uint32_t kdma_nr_live;

static void kdma_records_init_locked(void)
{
	if (kdma_records_ready)
		return;
	for (int i = KDMA_BOUNCE_RECORDS - 1; i >= 0; i--) {
		kdma_records[i].next = kdma_free_records;
		kdma_free_records = &kdma_records[i];
	}
	kdma_records_ready = 1;
}

/* The bus address of [vaddr, vaddr + size) when it is physically
 * contiguous and known, else 0. */
static uint64_t kdma_virt_contig(void *vaddr, size_t size)
{
	uint64_t a = (uint64_t)vaddr, end = a + size - 1, p0, page;

	if (end < a)
		return 0;
	if (is_direct_map_addr(a) && is_direct_map_addr(end))
		return a - PHYS_MAP_BASE;
	/* Anything else (the kernel image with the network stack's static
	 * packet buffers, the slab) through the page tables, page by page:
	 * the walk answers 0 for a page it cannot resolve (one inside a
	 * large mapping), and such a buffer bounces.  Excluding the kernel
	 * image as a whole made every packet the stack sends from its
	 * static pool bounce. */
	p0 = mm_get_physical_address(a);
	if (!p0)
		return 0;
	for (page = (a & ~(uint64_t)(PAGE_SIZE - 1)) + PAGE_SIZE; page <= end;
	     page += PAGE_SIZE) {
		uint64_t p = mm_get_physical_address(page);

		if (p != p0 + (page - a))
			return 0;
	}
	return p0;
}

static void kdma_copy_to_bounce(const struct kdma_bounce *b, size_t off,
				size_t len)
{
	kmemcpy((uint8_t *)phys_to_virt(b->bus) + off,
		(const uint8_t *)b->orig + off, len);
}

static void kdma_copy_from_bounce(const struct kdma_bounce *b, size_t off,
				  size_t len)
{
	kmemcpy((uint8_t *)b->orig + off,
		(const uint8_t *)phys_to_virt(b->bus) + off, len);
}

static dma_addr_t kdma_bounce_map(uint64_t mask, void *vaddr, size_t size,
				  enum dma_data_direction dir)
{
	struct kdma_bounce *b;
	uint64_t flags, bus;
	size_t pages = kdma_pages(size);

	bus = kdma_get_pages(pages, 1, mask);
	if (!bus)
		return DMA_MAPPING_ERROR;
	spin_lock_irqsave(&kdma_lock, &flags);
	kdma_records_init_locked();
	b = kdma_free_records;
	if (b)
		kdma_free_records = b->next;
	spin_unlock_irqrestore(&kdma_lock, flags);
	if (!b) {
		mm_free_contiguous_pages(bus, pages);
		return DMA_MAPPING_ERROR;
	}
	b->bus = bus;
	b->size = size;
	b->pages = pages;
	b->orig = vaddr;
	b->dir = dir;
	/* The device may read any of it: never hand it stale memory. */
	if (dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL)
		kdma_copy_to_bounce(b, 0, size);
	else
		kmemset(phys_to_virt(bus), 0, size);
	spin_lock_irqsave(&kdma_lock, &flags);
	b->next = kdma_live;
	kdma_live = b;
	__atomic_fetch_add(&kdma_nr_live, 1, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&kdma_lock, flags);
	kdma_stat_add(&kdma_st.bounces, 1);
	kdma_stat_add(&kdma_st.bounce_live, 1);
	return bus;
}

dma_addr_t kdma_map(uint64_t mask, void *vaddr, size_t size,
		    enum dma_data_direction dir)
{
	uint64_t phys;
	dma_addr_t r;

	if (!vaddr || !size || !valid_dma_direction(dir)) {
		kdma_stat_add(&kdma_st.failures, 1);
		return DMA_MAPPING_ERROR;
	}
	if (!mask)
		mask = DMA_BIT_MASK(32);
	kdma_stat_add(&kdma_st.maps, 1);
	phys = kdma_virt_contig(vaddr, size);
	if (phys && phys + size - 1 <= mask) {
		__asm__ volatile("mfence" ::: "memory");
		return phys;
	}
	r = kdma_bounce_map(mask, vaddr, size, dir);
	if (r == DMA_MAPPING_ERROR)
		kdma_stat_add(&kdma_st.failures, 1);
	return r;
}

dma_addr_t kdma_map_phys(uint64_t mask, uint64_t phys, size_t size,
			 enum dma_data_direction dir)
{
	dma_addr_t r;

	if (!size || !valid_dma_direction(dir) ||
	    !is_phys_in_direct_map(phys + size - 1)) {
		kdma_stat_add(&kdma_st.failures, 1);
		return DMA_MAPPING_ERROR;
	}
	if (!mask)
		mask = DMA_BIT_MASK(32);
	kdma_stat_add(&kdma_st.maps, 1);
	if (phys + size - 1 <= mask && phys + size - 1 >= phys) {
		__asm__ volatile("mfence" ::: "memory");
		return phys;
	}
	r = kdma_bounce_map(mask, phys_to_virt(phys), size, dir);
	if (r == DMA_MAPPING_ERROR)
		kdma_stat_add(&kdma_st.failures, 1);
	return r;
}

/* The live bounce record covering `addr' (unlink when `take'), or NULL.
 * Called with kdma_lock held. */
static struct kdma_bounce *kdma_find_locked(dma_addr_t addr, int take)
{
	struct kdma_bounce **pp;

	for (pp = &kdma_live; *pp; pp = &(*pp)->next) {
		struct kdma_bounce *b = *pp;

		if (addr >= b->bus && addr < b->bus + b->size) {
			if (take) {
				*pp = b->next;
				b->next = NULL;
			}
			return b;
		}
	}
	return NULL;
}

void kdma_unmap(dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
	struct kdma_bounce *b;
	uint64_t flags;

	if (addr == DMA_MAPPING_ERROR || !size)
		return;
	__asm__ volatile("mfence" ::: "memory");
	if (!__atomic_load_n(&kdma_nr_live, __ATOMIC_ACQUIRE))
		return; /* nothing bounces: the mapping was direct */
	spin_lock_irqsave(&kdma_lock, &flags);
	b = kdma_find_locked(addr, 0);
	if (b && b->bus != addr) {
		/* An address inside a bounce buffer that is not its start:
		 * a sync-style address passed to unmap.  Leave it. */
		WARN_ON_ONCE(1);
		b = NULL;
	}
	if (b) {
		(void)kdma_find_locked(addr, 1);
		__atomic_fetch_sub(&kdma_nr_live, 1, __ATOMIC_RELEASE);
	}
	spin_unlock_irqrestore(&kdma_lock, flags);
	if (!b)
		return;
	WARN_ON_ONCE(size != b->size || (int)dir != b->dir);
	if (b->dir == DMA_FROM_DEVICE || b->dir == DMA_BIDIRECTIONAL)
		kdma_copy_from_bounce(b, 0, b->size);
	mm_free_contiguous_pages(b->bus, b->pages);
	kdma_stat_add(&kdma_st.bounce_live, -1);
	spin_lock_irqsave(&kdma_lock, &flags);
	b->orig = NULL;
	b->next = kdma_free_records;
	kdma_free_records = b;
	spin_unlock_irqrestore(&kdma_lock, flags);
}

static void kdma_sync(dma_addr_t addr, size_t size, int for_cpu)
{
	struct kdma_bounce *b;
	uint64_t flags;
	size_t off, len;

	__asm__ volatile("mfence" ::: "memory");
	if (addr == DMA_MAPPING_ERROR || !size ||
	    !__atomic_load_n(&kdma_nr_live, __ATOMIC_ACQUIRE))
		return;
	spin_lock_irqsave(&kdma_lock, &flags);
	b = kdma_find_locked(addr, 0);
	if (b) {
		off = addr - b->bus;
		len = size;
		if (len > b->size - off)
			len = b->size - off;
		/* The copy runs under the lock: an unmap of the same
		 * mapping racing a sync is a driver bug, but must not turn
		 * into a use after free here. */
		if (for_cpu && (b->dir == DMA_FROM_DEVICE ||
				b->dir == DMA_BIDIRECTIONAL))
			kdma_copy_from_bounce(b, off, len);
		else if (!for_cpu && (b->dir == DMA_TO_DEVICE ||
				      b->dir == DMA_BIDIRECTIONAL))
			kdma_copy_to_bounce(b, off, len);
	}
	spin_unlock_irqrestore(&kdma_lock, flags);
}

void kdma_sync_for_cpu(dma_addr_t addr, size_t size,
		       enum dma_data_direction dir)
{
	(void)dir;
	kdma_sync(addr, size, 1);
}

void kdma_sync_for_device(dma_addr_t addr, size_t size,
			  enum dma_data_direction dir)
{
	(void)dir;
	kdma_sync(addr, size, 0);
}

/* ==========================================================================
 * Pools
 * ========================================================================== */

/* Blocks per chunk are capped so a chunk's allocation bitmap stays inline. */
#define KDMA_POOL_MAX_BLOCKS 512u
#define KDMA_POOL_STATIC_CHUNKS 256u

struct kdma_chunk {
	struct kdma_chunk *next;
	uint64_t phys;
	uint8_t *vaddr;
	uint32_t pages;
	uint32_t nblocks;
	uint32_t from_static; /* record from the static pool */
	uint32_t _pad;
	uint64_t used[KDMA_POOL_MAX_BLOCKS / 64]; /* allocated blocks */
	uint32_t offs[KDMA_POOL_MAX_BLOCKS]; /* block offsets */
};

struct kdma_pool {
	char name[32];
	uint64_t mask;
	size_t size; /* block size as allocated (>= 8) */
	size_t align;
	size_t boundary;
	size_t chunk_bytes;
	spinlock_t lock;
	struct kdma_chunk *chunks;
	void *free_list; /* linked through the free blocks */
	uint32_t nr_free;
	uint32_t nr_inuse;
};

/* Chunk records for growth with interrupts off. */
static struct kdma_chunk kdma_static_chunks[KDMA_POOL_STATIC_CHUNKS];
static uint64_t kdma_static_used[KDMA_POOL_STATIC_CHUNKS / 64];

static struct kdma_chunk *kdma_chunk_rec_alloc(void)
{
	struct kdma_chunk *c = NULL;
	uint64_t flags;

	if (!irqs_disabled()) {
		c = kalloc(sizeof(*c));
		if (c) {
			kmemset(c, 0, sizeof(*c));
			return c;
		}
	}
	spin_lock_irqsave(&kdma_lock, &flags);
	for (unsigned i = 0; i < KDMA_POOL_STATIC_CHUNKS; i++) {
		if (!(kdma_static_used[i / 64] & (1ULL << (i % 64)))) {
			kdma_static_used[i / 64] |= 1ULL << (i % 64);
			c = &kdma_static_chunks[i];
			break;
		}
	}
	spin_unlock_irqrestore(&kdma_lock, flags);
	if (c) {
		kmemset(c, 0, sizeof(*c));
		c->from_static = 1;
	}
	return c;
}

static void kdma_chunk_rec_free(struct kdma_chunk *c)
{
	uint64_t flags;

	if (!c->from_static) {
		kfree(c);
		return;
	}
	unsigned i = (unsigned)(c - kdma_static_chunks);

	spin_lock_irqsave(&kdma_lock, &flags);
	kdma_static_used[i / 64] &= ~(1ULL << (i % 64));
	spin_unlock_irqrestore(&kdma_lock, flags);
}

static int kdma_is_pow2(size_t x)
{
	return x && !(x & (x - 1));
}

struct kdma_pool *kdma_pool_create(const char *name, uint64_t mask,
				   size_t size, size_t align, size_t boundary)
{
	struct kdma_pool *pool;
	size_t i;

	might_sleep();
	if (!size || size > (4u << 20))
		return NULL;
	if (!align)
		align = 8;
	if (!kdma_is_pow2(align) || (boundary && !kdma_is_pow2(boundary)))
		return NULL;
	if (size < 8)
		size = 8;
	if (boundary && boundary < size)
		return NULL;
	pool = kalloc(sizeof(*pool));
	if (!pool)
		return NULL;
	kmemset(pool, 0, sizeof(*pool));
	for (i = 0; name && name[i] && i < sizeof(pool->name) - 1; i++)
		pool->name[i] = name[i];
	spinlock_init(&pool->lock, "kdma_pool");
	pool->mask = mask ? mask : DMA_BIT_MASK(32);
	pool->size = size;
	pool->align = align;
	pool->boundary = boundary;
	/* A chunk is a page, or as many pages as one block needs. */
	pool->chunk_bytes = size <= PAGE_SIZE ? PAGE_SIZE :
						kdma_pages(size) * PAGE_SIZE;
	return pool;
}

/* Lay the blocks of a fresh chunk out: aligned, never across a boundary. */
static uint32_t kdma_chunk_layout(const struct kdma_pool *pool,
				  struct kdma_chunk *c)
{
	size_t off = 0, n = 0, bnd = pool->boundary;

	while (n < KDMA_POOL_MAX_BLOCKS) {
		off = (off + pool->align - 1) & ~(pool->align - 1);
		if (bnd && off / bnd != (off + pool->size - 1) / bnd)
			off = (off + bnd - 1) & ~(bnd - 1);
		if (off + pool->size > pool->chunk_bytes)
			break;
		c->offs[n++] = (uint32_t)off;
		off += pool->size;
	}
	return (uint32_t)n;
}

/* Add a chunk; called without the pool lock.  0 or -ENOMEM. */
static int kdma_pool_grow(struct kdma_pool *pool)
{
	struct kdma_chunk *c = kdma_chunk_rec_alloc();
	size_t pages = pool->chunk_bytes / PAGE_SIZE;
	uint64_t flags, phys;

	if (!c)
		return -ENOMEM;
	phys = kdma_get_pages(pages, kdma_align_pages(pages), pool->mask);
	if (!phys) {
		kdma_chunk_rec_free(c);
		return -ENOMEM;
	}
	c->phys = phys;
	c->vaddr = phys_to_virt(phys);
	c->pages = (uint32_t)pages;
	c->nblocks = kdma_chunk_layout(pool, c);
	if (WARN_ON(!c->nblocks)) {
		mm_free_contiguous_pages(phys, pages);
		kdma_chunk_rec_free(c);
		return -EINVAL;
	}
	kmemset(c->vaddr, 0, pool->chunk_bytes);
	kdma_stat_add(&kdma_st.coherent_bytes, (int64_t)pool->chunk_bytes);
	spin_lock_irqsave(&pool->lock, &flags);
	c->next = pool->chunks;
	pool->chunks = c;
	for (uint32_t i = c->nblocks; i-- > 0;) {
		void *blk = c->vaddr + c->offs[i];

		*(void **)blk = pool->free_list;
		pool->free_list = blk;
		pool->nr_free++;
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	return 0;
}

/* The chunk holding `vaddr' and the block index, under the pool lock. */
static struct kdma_chunk *kdma_pool_find_locked(struct kdma_pool *pool,
						void *vaddr, uint32_t *idx)
{
	uint8_t *p = vaddr;

	for (struct kdma_chunk *c = pool->chunks; c; c = c->next) {
		if (p < c->vaddr || p >= c->vaddr + pool->chunk_bytes)
			continue;
		uint32_t off = (uint32_t)(p - c->vaddr);
		/* Binary search over the sorted offsets. */
		uint32_t lo = 0, hi = c->nblocks;

		while (lo < hi) {
			uint32_t mid = (lo + hi) / 2;

			if (c->offs[mid] < off)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo < c->nblocks && c->offs[lo] == off) {
			*idx = lo;
			return c;
		}
		return NULL;
	}
	return NULL;
}

void *kdma_pool_alloc(struct kdma_pool *pool, dma_addr_t *handle)
{
	uint64_t flags;
	void *blk;

	if (handle)
		*handle = DMA_MAPPING_ERROR;
	if (!pool || !handle)
		return NULL;
	for (int tries = 0; tries < 2; tries++) {
		spin_lock_irqsave(&pool->lock, &flags);
		blk = pool->free_list;
		if (blk) {
			struct kdma_chunk *c;
			uint32_t idx;

			pool->free_list = *(void **)blk;
			pool->nr_free--;
			pool->nr_inuse++;
			c = kdma_pool_find_locked(pool, blk, &idx);
			if (c) {
				c->used[idx / 64] |= 1ULL << (idx % 64);
				*handle = c->phys +
					  (uint64_t)((uint8_t *)blk - c->vaddr);
			}
			spin_unlock_irqrestore(&pool->lock, flags);
			if (WARN_ON(!c))
				return NULL; /* free list corrupted */
			return blk;
		}
		spin_unlock_irqrestore(&pool->lock, flags);
		if (tries == 0 && kdma_pool_grow(pool) != 0)
			break;
	}
	kdma_stat_add(&kdma_st.failures, 1);
	return NULL;
}

void kdma_pool_free(struct kdma_pool *pool, void *vaddr, dma_addr_t addr)
{
	struct kdma_chunk *c;
	uint64_t flags;
	uint32_t idx;

	if (!pool || !vaddr)
		return;
	spin_lock_irqsave(&pool->lock, &flags);
	c = kdma_pool_find_locked(pool, vaddr, &idx);
	if (!c || !(c->used[idx / 64] & (1ULL << (idx % 64))) ||
	    c->phys + (uint64_t)((uint8_t *)vaddr - c->vaddr) != addr) {
		spin_unlock_irqrestore(&pool->lock, flags);
		kprintf("kdma: pool %s: bad or double free of %p (bus 0x%llx)\n",
			pool->name, vaddr, (unsigned long long)addr);
		WARN_ON_ONCE(1);
		return;
	}
	c->used[idx / 64] &= ~(1ULL << (idx % 64));
	*(void **)vaddr = pool->free_list;
	pool->free_list = vaddr;
	pool->nr_free++;
	pool->nr_inuse--;
	spin_unlock_irqrestore(&pool->lock, flags);
}

void kdma_pool_destroy(struct kdma_pool *pool)
{
	struct kdma_chunk *c, *n;

	might_sleep();
	if (!pool)
		return;
	if (pool->nr_inuse) {
		kprintf("kdma: pool %s destroyed with %u blocks in use (leaked)\n",
			pool->name, pool->nr_inuse);
		WARN_ON_ONCE(1);
	}
	for (c = pool->chunks; c; c = n) {
		int busy = 0;

		n = c->next;
		for (unsigned i = 0; i < KDMA_POOL_MAX_BLOCKS / 64; i++)
			busy |= c->used[i] != 0;
		if (!busy) {
			mm_free_contiguous_pages(c->phys, c->pages);
			kdma_stat_add(&kdma_st.coherent_bytes,
				      -(int64_t)pool->chunk_bytes);
		}
		kdma_chunk_rec_free(c);
	}
	kfree(pool);
}

size_t kdma_pool_block_size(const struct kdma_pool *pool)
{
	return pool ? pool->size : 0;
}

uint32_t kdma_pool_in_use(const struct kdma_pool *pool)
{
	return pool ? __atomic_load_n(&pool->nr_inuse, __ATOMIC_RELAXED) : 0;
}

void kdma_get_stats(struct kdma_stats *out)
{
	if (!out)
		return;
	out->coherent_bytes =
		__atomic_load_n(&kdma_st.coherent_bytes, __ATOMIC_RELAXED);
	out->maps = __atomic_load_n(&kdma_st.maps, __ATOMIC_RELAXED);
	out->bounces = __atomic_load_n(&kdma_st.bounces, __ATOMIC_RELAXED);
	out->bounce_live =
		__atomic_load_n(&kdma_st.bounce_live, __ATOMIC_RELAXED);
	out->failures = __atomic_load_n(&kdma_st.failures, __ATOMIC_RELAXED);
}
