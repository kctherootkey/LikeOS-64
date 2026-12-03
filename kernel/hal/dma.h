// LikeOS -- generic DMA memory API
//
// Memory a bus-mastering device reads or writes: coherent buffers (rings,
// descriptor tables, status pages) that the device and the CPU share for
// their whole life, streaming mappings of buffers that already exist
// (packets, firmware chunks) for the length of one transfer, and pools of
// small fixed-size coherent blocks.
//
// Platform facts this rests on:
//   * there is no IOMMU: the bus address of a buffer is its physical
//     address;
//   * PCI(e) DMA is cache coherent on x86, so the "sync" calls are memory
//     barriers, nothing more;
//   * a device addresses only memory below its DMA mask (32-bit devices
//     below 4 GB, older ones less).  Coherent memory is allocated below the
//     mask or not at all.  A streaming mapping of a buffer the device
//     cannot reach -- above the mask, or not physically contiguous (a slab
//     object in a non-linear mapping, a buffer spanning pages that are not
//     neighbours) -- goes through a bounce buffer: low, contiguous pages
//     the data is copied to before the device reads it (TO_DEVICE,
//     BIDIRECTIONAL) and copied back from after it wrote it (FROM_DEVICE,
//     BIDIRECTIONAL), at unmap or sync time.
//
// Context: every call is usable from any context (interrupts off, spinlocks
// held) unless stated: the page allocator's lock is interrupt safe, the
// coherent memory and pool chunks come from the direct map (no page-table
// work, no TLB shootdown), and the bookkeeping of bounce buffers and pool
// chunks uses preallocated records when interrupts are off.
// kdma_pool_create / kdma_pool_destroy sleep.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_HAL_DMA_H
#define KERNEL_HAL_DMA_H

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h> /* spinlock_t */

#ifndef DMA_BIT_MASK
#define DMA_BIT_MASK(n) (((n) >= 64) ? ~0ULL : ((1ULL << (n)) - 1))
#endif

typedef uint64_t dma_addr_t;

/* Returned by the mapping calls when the buffer could not be mapped. */
#define DMA_MAPPING_ERROR (~(dma_addr_t)0)

enum dma_data_direction {
	DMA_BIDIRECTIONAL = 0,
	DMA_TO_DEVICE = 1,
	DMA_FROM_DEVICE = 2,
	DMA_NONE = 3,
};

static inline int valid_dma_direction(int dir)
{
	return dir == DMA_BIDIRECTIONAL || dir == DMA_TO_DEVICE ||
	       dir == DMA_FROM_DEVICE;
}

/* ---- coherent memory ------------------------------------------------------
 *
 * Zeroed, physically contiguous, below `mask', aligned to the smallest
 * power-of-two number of pages that holds `size' (capped at 4 MB) -- the
 * conventional guarantee rings are laid out against.  *handle gets the bus
 * address.  NULL (handle DMA_MAPPING_ERROR) when no such memory is free.
 * Any context. */
void *kdma_alloc_coherent(uint64_t mask, size_t size, dma_addr_t *handle);
/* Free what kdma_alloc_coherent returned (the same size).  Any context. */
void kdma_free_coherent(size_t size, void *vaddr, dma_addr_t handle);

/* ---- streaming mappings ---------------------------------------------------
 *
 * Map `size' bytes at kernel address `vaddr' for one transfer in direction
 * `dir'.  Returns the bus address or DMA_MAPPING_ERROR (no memory for a
 * bounce buffer, bad arguments).  The buffer belongs to the device until
 * kdma_unmap() (or between kdma_sync_for_device() and
 * kdma_sync_for_cpu()).  Any context. */
dma_addr_t kdma_map(uint64_t mask, void *vaddr, size_t size,
		    enum dma_data_direction dir);
/* The same for a physical range (a page the caller owns). */
dma_addr_t kdma_map_phys(uint64_t mask, uint64_t phys, size_t size,
			 enum dma_data_direction dir);
/* End the mapping (`size' and `dir' as mapped).  Any context. */
void kdma_unmap(dma_addr_t addr, size_t size, enum dma_data_direction dir);
/* Give the CPU / the device ownership of [addr, addr + size) of a live
 * mapping (a part of it, at an offset, is fine).  Any context. */
void kdma_sync_for_cpu(dma_addr_t addr, size_t size,
		       enum dma_data_direction dir);
void kdma_sync_for_device(dma_addr_t addr, size_t size,
			  enum dma_data_direction dir);
static inline int kdma_mapping_error(dma_addr_t addr)
{
	return addr == DMA_MAPPING_ERROR;
}

/* ---- pools of small coherent blocks ----------------------------------------
 *
 * Blocks of `size' bytes aligned to `align' (a power of two, 0 = 8) that
 * never cross a multiple of `boundary' (a power of two >= size, 0 =
 * none).  Carved out of coherent chunks below the mask; a chunk is kept
 * until the pool is destroyed. */
struct kdma_pool;
/* NULL on bad arguments or no memory.  May sleep. */
struct kdma_pool *kdma_pool_create(const char *name, uint64_t mask,
				   size_t size, size_t align, size_t boundary);
/* Destroy; WARNs about blocks still allocated (their memory is then
 * leaked rather than handed back under a device).  May sleep. */
void kdma_pool_destroy(struct kdma_pool *pool);
/* A block (not zeroed) and its bus address; NULL when the pool is empty
 * and cannot grow.  Any context. */
void *kdma_pool_alloc(struct kdma_pool *pool, dma_addr_t *handle);
void kdma_pool_free(struct kdma_pool *pool, void *vaddr, dma_addr_t addr);
/* Block size and blocks in use (statistics, tests). */
size_t kdma_pool_block_size(const struct kdma_pool *pool);
uint32_t kdma_pool_in_use(const struct kdma_pool *pool);

/* ---- statistics -------------------------------------------------------------- */
struct kdma_stats {
	uint64_t coherent_bytes; /* coherent memory in use */
	uint64_t maps; /* streaming mappings made */
	uint64_t bounces; /* ... of which through a bounce buffer */
	uint64_t bounce_live; /* bounce buffers in use now */
	uint64_t failures; /* allocations or mappings that failed */
};
void kdma_get_stats(struct kdma_stats *out);

#endif /* KERNEL_HAL_DMA_H */
