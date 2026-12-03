/* LikeOS wireless compat layer -- the DMA API on struct device
 * (dma-mapping.h, dmapool.h), over the generic one in kernel/hal/dma.h.
 *
 * The device's DMA masks (dma_set_mask_and_coherent) decide where its
 * coherent memory comes from and when a streaming mapping bounces.  No
 * IOMMU: bus addresses are physical.  Every call is usable in any context
 * except dma_pool_create/destroy (process context).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_DMA_MAPPING_H
#define WL_DMA_MAPPING_H

#include <wl/types.h>
#include <wl/device.h>
#include <wl/slab.h>

#define DMA_ATTR_WEAK_ORDERING (1UL << 1)
#define DMA_ATTR_WRITE_COMBINE (1UL << 2)
#define DMA_ATTR_NO_KERNEL_MAPPING (1UL << 4)
#define DMA_ATTR_SKIP_CPU_SYNC (1UL << 5)
#define DMA_ATTR_FORCE_CONTIGUOUS (1UL << 6)
#define DMA_ATTR_ALLOC_SINGLE_PAGES (1UL << 7)
#define DMA_ATTR_NO_WARN (1UL << 8)

static inline u64 wl_dma_mask_of(const struct device *dev)
{
	return dev && dev->dma_mask && *dev->dma_mask ? *dev->dma_mask :
							 DMA_BIT_MASK(32);
}
static inline u64 wl_dma_coherent_mask_of(const struct device *dev)
{
	return dev && dev->coherent_dma_mask ? dev->coherent_dma_mask :
					       DMA_BIT_MASK(32);
}

/* ---- coherent memory ---- */
static inline void *dma_alloc_coherent(struct device *dev, size_t size,
				       dma_addr_t *handle, gfp_t gfp)
{
	(void)gfp;
	return kdma_alloc_coherent(wl_dma_coherent_mask_of(dev), size, handle);
}
static inline void dma_free_coherent(struct device *dev, size_t size,
				     void *vaddr, dma_addr_t handle)
{
	(void)dev;
	kdma_free_coherent(size, vaddr, handle);
}
#define dma_zalloc_coherent(d, s, h, g) dma_alloc_coherent(d, s, h, g)
#define dma_alloc_attrs(d, s, h, g, a) dma_alloc_coherent(d, s, h, g)
#define dma_free_attrs(d, s, v, h, a) dma_free_coherent(d, s, v, h)
#define dma_alloc_wc(d, s, h, g) dma_alloc_coherent(d, s, h, g)
#define dma_free_wc(d, s, v, h) dma_free_coherent(d, s, v, h)
#define dma_alloc_noncoherent(d, s, h, dir, g) dma_alloc_coherent(d, s, h, g)
#define dma_free_noncoherent(d, s, v, h, dir) dma_free_coherent(d, s, v, h)
/* Managed: freed when the driver unbinds. */
void *dmam_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle,
			  gfp_t gfp);
void dmam_free_coherent(struct device *dev, size_t size, void *vaddr,
			dma_addr_t handle);

/* ---- streaming mappings ---- */
static inline dma_addr_t dma_map_single(struct device *dev, void *ptr,
					size_t size,
					enum dma_data_direction dir)
{
	return kdma_map(wl_dma_mask_of(dev), ptr, size, dir);
}
static inline void dma_unmap_single(struct device *dev, dma_addr_t addr,
				    size_t size, enum dma_data_direction dir)
{
	(void)dev;
	kdma_unmap(addr, size, dir);
}
#define dma_map_single_attrs(d, p, s, dir, a) dma_map_single(d, p, s, dir)
#define dma_unmap_single_attrs(d, a, s, dir, at) dma_unmap_single(d, a, s, dir)
static inline dma_addr_t dma_map_page(struct device *dev, struct page *page,
				      size_t offset, size_t size,
				      enum dma_data_direction dir)
{
	return kdma_map_phys(wl_dma_mask_of(dev), page_to_phys(page) + offset,
			     size, dir);
}
#define dma_map_page_attrs(d, p, o, s, dir, a) dma_map_page(d, p, o, s, dir)
static inline void dma_unmap_page(struct device *dev, dma_addr_t addr,
				  size_t size, enum dma_data_direction dir)
{
	(void)dev;
	kdma_unmap(addr, size, dir);
}
#define dma_unmap_page_attrs(d, a, s, dir, at) dma_unmap_page(d, a, s, dir)
static inline dma_addr_t dma_map_resource(struct device *dev,
					  phys_addr_t phys, size_t size,
					  enum dma_data_direction dir,
					  unsigned long attrs)
{
	(void)dev;
	(void)size;
	(void)dir;
	(void)attrs;
	return phys;
}
#define dma_unmap_resource(d, a, s, dir, at) do { (void)(d); } while (0)
static inline void dma_sync_single_for_cpu(struct device *dev,
					   dma_addr_t addr, size_t size,
					   enum dma_data_direction dir)
{
	(void)dev;
	kdma_sync_for_cpu(addr, size, dir);
}
static inline void dma_sync_single_for_device(struct device *dev,
					      dma_addr_t addr, size_t size,
					      enum dma_data_direction dir)
{
	(void)dev;
	kdma_sync_for_device(addr, size, dir);
}
#define dma_sync_single_range_for_cpu(d, a, off, s, dir)                 \
	dma_sync_single_for_cpu(d, (a) + (off), s, dir)
#define dma_sync_single_range_for_device(d, a, off, s, dir)              \
	dma_sync_single_for_device(d, (a) + (off), s, dir)
static inline int dma_mapping_error(struct device *dev, dma_addr_t addr)
{
	(void)dev;
	return kdma_mapping_error(addr) ? -ENOMEM : 0;
}
#define dma_get_cache_alignment() 64
#define dma_max_mapping_size(d) ((size_t)SIZE_MAX)
#define dma_opt_mapping_size(d) ((size_t)SIZE_MAX)
#define dma_set_max_seg_size(d, s) ((void)(d), 0)
#define dma_set_seg_boundary(d, m) ((void)(d), 0)
#define dma_get_max_seg_size(d) 0x10000u
#define dma_need_sync(d, a) 0
#define dma_coerce_mask_and_coherent(d, m) dma_set_mask_and_coherent(d, m)
#define dma_addressing_limited(d) (wl_dma_mask_of(d) < DMA_BIT_MASK(64))
#define DEFINE_DMA_UNMAP_ADDR(name) dma_addr_t name
#define DEFINE_DMA_UNMAP_LEN(name) u32 name
#define dma_unmap_addr(p, name) ((p)->name)
#define dma_unmap_addr_set(p, name, v) (((p)->name) = (v))
#define dma_unmap_len(p, name) ((p)->name)
#define dma_unmap_len_set(p, name, v) (((p)->name) = (v))

/* ---- pools ---- */
#define dma_pool kdma_pool
static inline struct dma_pool *dma_pool_create(const char *name,
					       struct device *dev,
					       size_t size, size_t align,
					       size_t boundary)
{
	return kdma_pool_create(name, wl_dma_coherent_mask_of(dev), size,
				align, boundary);
}
#define dma_pool_destroy(p) kdma_pool_destroy(p)
static inline void *dma_pool_alloc(struct dma_pool *pool, gfp_t gfp,
				   dma_addr_t *handle)
{
	void *p = kdma_pool_alloc(pool, handle);

	if (p && (gfp & __GFP_ZERO))
		kmemset(p, 0, kdma_pool_block_size(pool));
	return p;
}
#define dma_pool_zalloc(p, gfp, h) dma_pool_alloc((p), (gfp) | __GFP_ZERO, (h))
#define dma_pool_free(p, v, a) kdma_pool_free((p), (v), (a))
struct dma_pool *dmam_pool_create(const char *name, struct device *dev,
				  size_t size, size_t align, size_t boundary);

#endif /* WL_DMA_MAPPING_H */
