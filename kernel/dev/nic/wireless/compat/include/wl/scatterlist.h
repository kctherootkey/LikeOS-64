/* LikeOS wireless compat layer -- scatter lists (scatterlist.h) and their
 * DMA mapping, and the device core dump hooks that take one.
 *
 * A struct scatterlist names a piece of a page; arrays of them are joined
 * into one list by a chain entry (sg_chain) and the last entry carries the
 * end mark (sg_init_table / sg_mark_end), as drivers expect.  struct page *
 * is the direct-map address of the page (wl/slab.h).  dma_map_sg maps each
 * entry with kdma (bounce buffers where the device mask needs them) and
 * never merges entries: the mapped count equals the entry count.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_SCATTERLIST_H
#define WL_SCATTERLIST_H

#include <wl/compat.h>

struct scatterlist {
	unsigned long page_link; /* page | SG_CHAIN | SG_END */
	unsigned int offset;
	unsigned int length;
	dma_addr_t dma_address;
	unsigned int dma_length;
	unsigned int wl_dma_dir; /* direction of the mapping, 0: none */
};

struct sg_table {
	struct scatterlist *sgl; /* the list */
	unsigned int nents; /* entries mapped */
	unsigned int orig_nents; /* entries in the list */
};

#define SG_CHAIN 0x01UL
#define SG_END 0x02UL
#define SG_PAGE_LINK_MASK (SG_CHAIN | SG_END)

static inline bool sg_is_chain(const struct scatterlist *sg)
{
	return sg->page_link & SG_CHAIN;
}
static inline bool sg_is_last(const struct scatterlist *sg)
{
	return sg->page_link & SG_END;
}
static inline struct scatterlist *sg_chain_ptr(const struct scatterlist *sg)
{
	return (struct scatterlist *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}
static inline struct page *sg_page(const struct scatterlist *sg)
{
	return (struct page *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}
static inline void sg_assign_page(struct scatterlist *sg, struct page *page)
{
	sg->page_link = (sg->page_link & SG_END) | (unsigned long)page;
}
static inline void sg_set_page(struct scatterlist *sg, struct page *page,
			       unsigned int len, unsigned int offset)
{
	sg_assign_page(sg, page);
	sg->offset = offset;
	sg->length = len;
}
static inline void *sg_virt(const struct scatterlist *sg)
{
	return (u8 *)page_address(sg_page(sg)) + sg->offset;
}
static inline void sg_set_buf(struct scatterlist *sg, const void *buf,
			      unsigned int len)
{
	sg_set_page(sg, virt_to_page(buf), len,
		    (unsigned int)((unsigned long)buf & ~PAGE_MASK));
}
static inline void sg_mark_end(struct scatterlist *sg)
{
	sg->page_link |= SG_END;
	sg->page_link &= ~SG_CHAIN;
}
static inline void sg_unmark_end(struct scatterlist *sg)
{
	sg->page_link &= ~SG_END;
}
static inline dma_addr_t sg_phys(const struct scatterlist *sg)
{
	return page_to_phys(sg_page(sg)) + sg->offset;
}
#define sg_dma_address(sg) ((sg)->dma_address)
#define sg_dma_len(sg) ((sg)->dma_length)

/* Entry `prv_nents - 1' of `prv' becomes a link to `sgl'. */
static inline void sg_chain(struct scatterlist *prv, unsigned int prv_nents,
			    struct scatterlist *sgl)
{
	struct scatterlist *link = &prv[prv_nents - 1];

	link->offset = 0;
	link->length = 0;
	link->page_link = ((unsigned long)sgl | SG_CHAIN) & ~SG_END;
}

void sg_init_table(struct scatterlist *sgl, unsigned int nents);
void sg_init_one(struct scatterlist *sg, const void *buf, unsigned int len);
struct scatterlist *sg_next(struct scatterlist *sg);
int sg_nents(struct scatterlist *sg);
struct scatterlist *sg_last(struct scatterlist *sgl, unsigned int nents);
size_t sg_pcopy_from_buffer(struct scatterlist *sgl, unsigned int nents,
			    const void *buf, size_t buflen, long skip);
size_t sg_pcopy_to_buffer(struct scatterlist *sgl, unsigned int nents,
			  void *buf, size_t buflen, long skip);
#define sg_copy_from_buffer(sgl, nents, buf, len)                        \
	sg_pcopy_from_buffer((sgl), (nents), (buf), (len), 0)
#define sg_copy_to_buffer(sgl, nents, buf, len)                          \
	sg_pcopy_to_buffer((sgl), (nents), (buf), (len), 0)
int sg_alloc_table(struct sg_table *table, unsigned int nents, gfp_t gfp);
void sg_free_table(struct sg_table *table);

#define for_each_sg(sglist, sg, nr, __i)                                 \
	for ((__i) = 0, (sg) = (sglist); (__i) < (nr);                   \
	     (__i)++, (sg) = sg_next(sg))
#define for_each_sgtable_sg(sgt, sg, i)                                  \
	for_each_sg((sgt)->sgl, sg, (sgt)->orig_nents, i)
#define for_each_sgtable_dma_sg(sgt, sg, i)                              \
	for_each_sg((sgt)->sgl, sg, (sgt)->nents, i)

/* DMA: the number of mapped entries (= nents), 0 on failure (nothing
 * stays mapped). */
int wl_dma_map_sg(struct device *dev, struct scatterlist *sgl, int nents,
		  enum dma_data_direction dir);
void wl_dma_unmap_sg(struct device *dev, struct scatterlist *sgl, int nents,
		     enum dma_data_direction dir);
void wl_dma_sync_sg(struct device *dev, struct scatterlist *sgl, int nents,
		    enum dma_data_direction dir, bool for_device);
#define dma_map_sg(dev, sgl, nents, dir) wl_dma_map_sg((dev), (sgl), (nents), (dir))
#define dma_map_sg_attrs(dev, sgl, nents, dir, a) wl_dma_map_sg((dev), (sgl), (nents), (dir))
#define dma_unmap_sg(dev, sgl, nents, dir) wl_dma_unmap_sg((dev), (sgl), (nents), (dir))
#define dma_unmap_sg_attrs(dev, sgl, nents, dir, a) wl_dma_unmap_sg((dev), (sgl), (nents), (dir))
#define dma_sync_sg_for_cpu(dev, sgl, nents, dir) wl_dma_sync_sg((dev), (sgl), (nents), (dir), false)
#define dma_sync_sg_for_device(dev, sgl, nents, dir) wl_dma_sync_sg((dev), (sgl), (nents), (dir), true)
/* 0 or -errno; sgt->nents set. */
static inline int dma_map_sgtable(struct device *dev, struct sg_table *sgt,
				  enum dma_data_direction dir,
				  unsigned long attrs)
{
	int n = wl_dma_map_sg(dev, sgt->sgl, (int)sgt->orig_nents, dir);

	(void)attrs;
	if (n <= 0)
		return -ENOMEM;
	sgt->nents = (unsigned int)n;
	return 0;
}
static inline void dma_unmap_sgtable(struct device *dev, struct sg_table *sgt,
				     enum dma_data_direction dir,
				     unsigned long attrs)
{
	(void)attrs;
	wl_dma_unmap_sg(dev, sgt->sgl, (int)sgt->orig_nents, dir);
}

/* Device core dumps: there is no place to keep them here.  Each call logs
 * the size of the dump that was dropped and frees the memory as the
 * API promises. */
void wl_dev_coredumpsg(struct device *dev, struct scatterlist *table,
		       size_t datalen);
/* Free a chained list of page-sized entries and the lists themselves (as
 * built by drivers for dev_coredumpsg). */
void _devcd_free_sgtable(struct scatterlist *table);

#endif /* WL_SCATTERLIST_H */
