/* LikeOS wireless compat layer -- page pools for receive rings (see
 * wl/page_pool.h).
 *
 * The pages are coherent DMA memory below the device's mask, registered
 * as owned pages with the page use counts of wl_alloc.c: the pool's
 * release hook runs when a page's last use is dropped and puts the page
 * into the pool's cache, or frees it when the cache is full or the pool
 * is gone.
 *
 * Fragments are cut from the pool's current page, which the pool holds
 * one use of; every fragment holds another.  When the current page is
 * used up the pool drops its own use, so the page comes back once the
 * last fragment of it is freed.
 *
 * Locking: pool->lock (interrupt safe) protects the current page, the
 * cache and the counters; the page use counts have their own lock in
 * wl_alloc.c, which may be taken inside pool->lock (get_page).  put_page()
 * is never called with pool->lock held: the release hook takes it.
 *
 * Lifetime: the pool struct lives until it is destroyed AND every page it
 * gave out has come back (`pages' reaches zero).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/page_pool.h>

#define WL_PP_FRAG_ALIGN 64u
#define WL_PP_CACHE_MIN 16u
#define WL_PP_CACHE_MAX 1024u

struct page_pool {
	struct page_pool_params p;
	spinlock_t lock;
	unsigned int page_size;
	struct page *cur; /* fragments are cut from here (one use held) */
	unsigned int cur_off;
	struct page **cache; /* free pages, use count zero */
	unsigned int cache_n;
	unsigned int cache_max;
	unsigned int pages; /* pages registered and not freed */
	bool destroyed; /* page_pool_destroy() finished */
	bool dying; /* page_pool_destroy() started: no caching */
};

static void wl_pp_free_pool(struct page_pool *pool)
{
	kfree(pool->cache);
	kfree(pool);
}

static void wl_pp_free_page(struct page_pool *pool, struct page *page)
{
	wl_page_unregister(page);
	kdma_free_coherent(pool->page_size, page,
			   (dma_addr_t)virt_to_phys(page));
}

/* The last use of a pool page is gone (any context). */
static void wl_pp_release(struct page *page, void *arg)
{
	struct page_pool *pool = arg;
	unsigned long flags;
	bool free_pool;

	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->dying && pool->cache_n < pool->cache_max) {
		pool->cache[pool->cache_n++] = page;
		spin_unlock_irqrestore(&pool->lock, flags);
		return;
	}
	pool->pages--;
	free_pool = pool->destroyed && !pool->pages;
	spin_unlock_irqrestore(&pool->lock, flags);
	wl_pp_free_page(pool, page);
	if (free_pool)
		wl_pp_free_pool(pool);
}

/* A page with one use (the caller's): from the cache, else new. */
static struct page *wl_pp_new_page(struct page_pool *pool, gfp_t gfp)
{
	unsigned long flags;
	struct page *page = NULL;
	dma_addr_t handle;
	void *vaddr;

	spin_lock_irqsave(&pool->lock, flags);
	if (pool->cache_n) {
		page = pool->cache[--pool->cache_n];
		get_page(page);
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	if (page)
		return page;

	(void)gfp;
	/* Below both masks: the device reads the buffer as a streaming
	 * mapping would be. */
	vaddr = kdma_alloc_coherent(min(wl_dma_mask_of(pool->p.dev),
					wl_dma_coherent_mask_of(pool->p.dev)),
				    pool->page_size, &handle);
	if (!vaddr)
		return NULL;
	/* No IOMMU: the bus address is the physical one, which is what
	 * page_pool_get_dma_addr() hands out. */
	if (WARN_ONCE(handle != (dma_addr_t)virt_to_phys(vaddr),
		      "wifi: page pool: bus address is not physical\n") ||
	    wl_page_register(vaddr, pool->p.order, wl_pp_release, pool)) {
		kdma_free_coherent(pool->page_size, vaddr, handle);
		return NULL;
	}
	spin_lock_irqsave(&pool->lock, flags);
	pool->pages++;
	spin_unlock_irqrestore(&pool->lock, flags);
	return vaddr;
}

struct page_pool *page_pool_create(const struct page_pool_params *params)
{
	struct page_pool *pool;
	unsigned int n;

	if (!params || params->order > 4)
		return ERR_PTR(-EINVAL);
	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return ERR_PTR(-ENOMEM);
	pool->p = *params;
	if (!(pool->p.flags & PP_FLAG_DMA_MAP))
		pool->p.dma_dir = DMA_BIDIRECTIONAL;
	pool->page_size = (unsigned int)PAGE_SIZE << params->order;
	n = clamp_t(unsigned int, params->pool_size, WL_PP_CACHE_MIN,
		    WL_PP_CACHE_MAX);
	pool->cache = kcalloc(n, sizeof(*pool->cache), GFP_KERNEL);
	if (!pool->cache) {
		kfree(pool);
		return ERR_PTR(-ENOMEM);
	}
	pool->cache_max = n;
	spin_lock_init(&pool->lock);
	return pool;
}

void page_pool_destroy(struct page_pool *pool)
{
	struct page *cur;
	unsigned long flags;
	unsigned int i, n;
	bool free_pool;

	if (IS_ERR_OR_NULL(pool))
		return;
	spin_lock_irqsave(&pool->lock, flags);
	pool->dying = true;
	cur = pool->cur;
	pool->cur = NULL;
	n = pool->cache_n;
	pool->cache_n = 0;
	spin_unlock_irqrestore(&pool->lock, flags);
	/* Nothing adds to the cache any more: free what it holds. */
	for (i = 0; i < n; i++)
		wl_pp_free_page(pool, pool->cache[i]);
	spin_lock_irqsave(&pool->lock, flags);
	pool->pages -= n;
	spin_unlock_irqrestore(&pool->lock, flags);
	/* The pool's use of the current page (freed now unless fragments
	 * of it are still out). */
	if (cur)
		put_page(cur);
	spin_lock_irqsave(&pool->lock, flags);
	pool->destroyed = true;
	free_pool = !pool->pages;
	spin_unlock_irqrestore(&pool->lock, flags);
	if (free_pool)
		wl_pp_free_pool(pool);
}

struct page *page_pool_alloc_frag(struct page_pool *pool,
				  unsigned int *offset, unsigned int size,
				  gfp_t gfp)
{
	struct page *page, *old;
	unsigned long flags;

	if (!pool || !offset || !size)
		return NULL;
	size = ALIGN(size, WL_PP_FRAG_ALIGN);
	if (size > pool->page_size)
		return NULL;
	for (;;) {
		spin_lock_irqsave(&pool->lock, flags);
		if (pool->cur && pool->cur_off + size <= pool->page_size) {
			page = pool->cur;
			*offset = pool->cur_off;
			pool->cur_off += size;
			/* under the lock: the pool's use keeps the page
			 * from being released meanwhile */
			get_page(page);
			spin_unlock_irqrestore(&pool->lock, flags);
			return page;
		}
		old = pool->cur;
		pool->cur = NULL;
		spin_unlock_irqrestore(&pool->lock, flags);
		if (old)
			put_page(old);
		page = wl_pp_new_page(pool, gfp);
		if (!page)
			return NULL;
		spin_lock_irqsave(&pool->lock, flags);
		if (pool->dying) {
			/* destroyed meanwhile: a page installed now would
			 * never be released (the pool's use of it is gone) */
			spin_unlock_irqrestore(&pool->lock, flags);
			put_page(page);
			return NULL;
		}
		if (!pool->cur) {
			pool->cur = page;
			pool->cur_off = 0;
			page = NULL;
		}
		spin_unlock_irqrestore(&pool->lock, flags);
		/* another caller installed a page meanwhile */
		if (page)
			put_page(page);
	}
}

struct page *page_pool_alloc_pages(struct page_pool *pool, gfp_t gfp)
{
	if (!pool)
		return NULL;
	return wl_pp_new_page(pool, gfp);
}

void wl_page_pool_put(struct page *page)
{
	if (page)
		put_page(page);
}

enum dma_data_direction page_pool_get_dma_dir(const struct page_pool *pool)
{
	return pool ? pool->p.dma_dir : DMA_FROM_DEVICE;
}
