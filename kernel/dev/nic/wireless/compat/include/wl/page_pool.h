/* LikeOS wireless compat layer -- page pools (page_pool/helpers.h,
 * page_pool/types.h) for receive rings.
 *
 * A pool hands out receive buffers: whole pages or fragments of a page
 * (page_pool_alloc_frag), each holding one use of its page.  The pages
 * are DMA memory below the device's mask (no bounce buffer, no mapping
 * per buffer; the bus address of a page is its physical address, so
 * page_pool_get_dma_addr() needs no lookup).  A page whose last use is
 * dropped -- put_page() from skb_add_rx_frag(), wl_free_frag() from
 * build_skb(), page_pool_put_full_page() -- goes back to its pool's cache
 * (up to pool_size pages) or is freed.  A destroyed pool frees the pages
 * still out when they come back.  Every call works in any context.
 *
 * Differences from the conventional pool: the pool argument of the put
 * calls is not needed (the page knows its pool), DMA syncs are barriers
 * (PCIe is cache coherent here), there are no statistics, and frames
 * built from pool buffers are copied into the skb (skbs are linear), so
 * a buffer is back in the pool as soon as the frame is built.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_PAGE_POOL_H
#define WL_PAGE_POOL_H

#include <wl/compat.h>

#define PP_FLAG_DMA_MAP BIT(0)
#define PP_FLAG_DMA_SYNC_DEV BIT(1)
#define PP_FLAG_SYSTEM_POOL BIT(2)
#define PP_FLAG_ALLOW_UNREADABLE_NETMEM BIT(3)
#define PP_FLAG_ALL                                                      \
	(PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV | PP_FLAG_SYSTEM_POOL |  \
	 PP_FLAG_ALLOW_UNREADABLE_NETMEM)

#ifndef NUMA_NO_NODE
#define NUMA_NO_NODE (-1)
#endif

struct napi_struct;
struct net_device;

struct page_pool_params {
	unsigned int order;
	unsigned int pool_size;
	int nid;
	struct device *dev;
	struct napi_struct *napi;
	enum dma_data_direction dma_dir;
	unsigned int max_len;
	unsigned int offset;
	unsigned int flags;
	struct net_device *netdev;
	unsigned int queue_idx;
};

struct page_pool_stats {
	u64 wl_unused;
};

struct page_pool;

/* The pool, or ERR_PTR(-EINVAL / -ENOMEM).  May sleep. */
struct page_pool *page_pool_create(const struct page_pool_params *params);
/* Destroy; pages still out are freed when their last use is dropped. */
void page_pool_destroy(struct page_pool *pool);
/* A fragment of `size' bytes: the page, its offset in *offset.  NULL
 * when no memory is free or size exceeds the pool's page size. */
struct page *page_pool_alloc_frag(struct page_pool *pool,
				  unsigned int *offset, unsigned int size,
				  gfp_t gfp);
/* A whole page (of the pool's order). */
struct page *page_pool_alloc_pages(struct page_pool *pool, gfp_t gfp);
/* Drop one use of a pool page (from any pool). */
void wl_page_pool_put(struct page *page);

static inline struct page *page_pool_dev_alloc_pages(struct page_pool *pool)
{
	return page_pool_alloc_pages(pool, GFP_ATOMIC | __GFP_NOWARN);
}
static inline struct page *page_pool_dev_alloc_frag(struct page_pool *pool,
						    unsigned int *offset,
						    unsigned int size)
{
	return page_pool_alloc_frag(pool, offset, size,
				    GFP_ATOMIC | __GFP_NOWARN);
}
static inline void page_pool_put_full_page(struct page_pool *pool,
					   struct page *page,
					   bool allow_direct)
{
	(void)pool;
	(void)allow_direct;
	wl_page_pool_put(page);
}
static inline void page_pool_put_page(struct page_pool *pool,
				      struct page *page,
				      unsigned int dma_sync_size,
				      bool allow_direct)
{
	(void)pool;
	(void)dma_sync_size;
	(void)allow_direct;
	wl_page_pool_put(page);
}
static inline void page_pool_recycle_direct(struct page_pool *pool,
					    struct page *page)
{
	(void)pool;
	wl_page_pool_put(page);
}
static inline dma_addr_t page_pool_get_dma_addr(const struct page *page)
{
	return (dma_addr_t)virt_to_phys((void *)page);
}
enum dma_data_direction page_pool_get_dma_dir(const struct page_pool *pool);

/* The pool a page belongs to, as drivers spell it.  The put calls above
 * do not need it: ->pp is NULL. */
struct wl_page_pool_desc {
	struct page_pool *pp;
};
static inline const struct wl_page_pool_desc *
pp_page_to_nmdesc(const struct page *page)
{
	static const struct wl_page_pool_desc wl_pp_desc = { .pp = NULL };

	(void)page;
	return &wl_pp_desc;
}

/* Frames from pool buffers are copied: nothing to recycle on free. */
#define skb_mark_for_recycle(skb) do { (void)(skb); } while (0)

/* No statistics. */
static inline bool page_pool_get_stats(const struct page_pool *pool,
				       struct page_pool_stats *stats)
{
	(void)pool;
	(void)stats;
	return false;
}
static inline int page_pool_ethtool_stats_get_count(void)
{
	return 0;
}
static inline u8 *page_pool_ethtool_stats_get_strings(u8 *data)
{
	return data;
}
static inline u64 *page_pool_ethtool_stats_get(u64 *data, const void *stats)
{
	(void)stats;
	return data;
}

#endif /* WL_PAGE_POOL_H */
