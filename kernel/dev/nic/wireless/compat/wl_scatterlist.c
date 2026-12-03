/* LikeOS wireless compat layer -- scatter lists, their DMA mapping and the
 * device core dump hooks (see wl/scatterlist.h); the shared-info view of
 * linear skbs (wl/skbuff.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/scatterlist.h>

void sg_init_table(struct scatterlist *sgl, unsigned int nents)
{
	kmemset(sgl, 0, sizeof(*sgl) * nents);
	if (nents)
		sg_mark_end(&sgl[nents - 1]);
}

void sg_init_one(struct scatterlist *sg, const void *buf, unsigned int len)
{
	sg_init_table(sg, 1);
	sg_set_buf(sg, buf, len);
}

struct scatterlist *sg_next(struct scatterlist *sg)
{
	if (sg_is_last(sg))
		return NULL;
	sg++;
	if (sg_is_chain(sg))
		sg = sg_chain_ptr(sg);
	return sg;
}

int sg_nents(struct scatterlist *sg)
{
	int n = 0;

	for (; sg; sg = sg_next(sg))
		n++;
	return n;
}

struct scatterlist *sg_last(struct scatterlist *sgl, unsigned int nents)
{
	struct scatterlist *sg, *ret = NULL;
	unsigned int i;

	for_each_sg(sgl, sg, nents, i)
		ret = sg;
	return ret;
}

/* Copy between a linear buffer and the list, `skip' bytes into the list. */
static size_t wl_sg_copy(struct scatterlist *sgl, unsigned int nents,
			 void *buf, size_t buflen, long skip, bool to_list)
{
	struct scatterlist *sg;
	size_t done = 0;
	unsigned int i;

	if (skip < 0)
		return 0;
	for_each_sg(sgl, sg, nents, i) {
		size_t len, n;
		u8 *p;

		if (!sg)
			break;
		len = sg->length;
		if ((size_t)skip >= len) {
			skip -= (long)len;
			continue;
		}
		p = (u8 *)sg_virt(sg) + skip;
		len -= (size_t)skip;
		skip = 0;
		n = min_t(size_t, len, buflen - done);
		if (to_list)
			kmemcpy(p, (const u8 *)buf + done, n);
		else
			kmemcpy((u8 *)buf + done, p, n);
		done += n;
		if (done == buflen)
			break;
	}
	return done;
}

size_t sg_pcopy_from_buffer(struct scatterlist *sgl, unsigned int nents,
			    const void *buf, size_t buflen, long skip)
{
	return wl_sg_copy(sgl, nents, (void *)buf, buflen, skip, true);
}

size_t sg_pcopy_to_buffer(struct scatterlist *sgl, unsigned int nents,
			  void *buf, size_t buflen, long skip)
{
	return wl_sg_copy(sgl, nents, buf, buflen, skip, false);
}

/* One array (no chaining): enough for the tables drivers here build. */
int sg_alloc_table(struct sg_table *table, unsigned int nents, gfp_t gfp)
{
	kmemset(table, 0, sizeof(*table));
	if (!nents)
		return -EINVAL;
	table->sgl = kcalloc(nents, sizeof(*table->sgl), gfp);
	if (!table->sgl)
		return -ENOMEM;
	sg_init_table(table->sgl, nents);
	table->orig_nents = nents;
	table->nents = nents;
	return 0;
}

void sg_free_table(struct sg_table *table)
{
	kfree(table->sgl);
	table->sgl = NULL;
	table->nents = table->orig_nents = 0;
}

int wl_dma_map_sg(struct device *dev, struct scatterlist *sgl, int nents,
		  enum dma_data_direction dir)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i) {
		dma_addr_t a = kdma_map_phys(wl_dma_mask_of(dev), sg_phys(sg),
					     sg->length, dir);

		if (kdma_mapping_error(a)) {
			wl_dma_unmap_sg(dev, sgl, i, dir);
			return 0;
		}
		sg->dma_address = a;
		sg->dma_length = sg->length;
		sg->wl_dma_dir = (unsigned int)dir + 1;
	}
	return nents;
}

void wl_dma_unmap_sg(struct device *dev, struct scatterlist *sgl, int nents,
		     enum dma_data_direction dir)
{
	struct scatterlist *sg;
	int i;

	(void)dev;
	for_each_sg(sgl, sg, nents, i) {
		if (!sg->wl_dma_dir)
			continue;
		kdma_unmap(sg->dma_address, sg->dma_length, dir);
		sg->wl_dma_dir = 0;
		sg->dma_length = 0;
	}
}

void wl_dma_sync_sg(struct device *dev, struct scatterlist *sgl, int nents,
		    enum dma_data_direction dir, bool for_device)
{
	struct scatterlist *sg;
	int i;

	(void)dev;
	for_each_sg(sgl, sg, nents, i) {
		if (!sg->wl_dma_dir)
			continue;
		if (for_device)
			kdma_sync_for_device(sg->dma_address, sg->dma_length,
					     dir);
		else
			kdma_sync_for_cpu(sg->dma_address, sg->dma_length,
					  dir);
	}
}

void _devcd_free_sgtable(struct scatterlist *table)
{
	struct scatterlist *iter, *head;

	if (!table)
		return;
	/* The pages first: every entry that is not a link. */
	for (iter = table; iter; iter = sg_next(iter)) {
		struct page *page = sg_page(iter);

		if (page)
			__free_page(page);
	}
	/* Then the arrays: each ends in a link to the next or in the end. */
	head = table;
	iter = table;
	while (!sg_is_last(iter)) {
		iter++;
		if (sg_is_chain(iter)) {
			struct scatterlist *next = sg_chain_ptr(iter);

			kfree(head);
			head = next;
			iter = next;
		}
	}
	kfree(head);
}

void wl_dev_coredumpsg(struct device *dev, struct scatterlist *table,
		       size_t datalen)
{
	dev_info(dev, "device dump of %zu bytes not kept (no core dump store)\n",
		 datalen);
	_devcd_free_sgtable(table);
}

/* skb->list is the list_head view of the queue links next/prev. */
_Static_assert(__builtin_offsetof(struct sk_buff, list) ==
		       __builtin_offsetof(struct sk_buff, next) &&
	       __builtin_offsetof(struct list_head, next) == 0 &&
	       __builtin_offsetof(struct list_head, prev) ==
		       __builtin_offsetof(struct sk_buff, prev) -
			       __builtin_offsetof(struct sk_buff, next),
	       "skb->list must overlay next/prev");

/* skb_hwtstamps() of every skb: written by drivers, read by nobody. */
struct skb_shared_hwtstamps wl_skb_hwtstamps_sink;
