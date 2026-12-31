/*
 * The kernel's vmalloc area: mappings that get an address of their own.
 *
 * A piece of the area is a run of pages with an unmapped page before and
 * behind it, so that running over either end is a fault and not somebody
 * else's data.  Where a piece lies is drawn at random, inside a window that
 * grows with what is in use: spread over all of the area, every piece would
 * need page tables of its own.
 *
 * What is given back is unmapped at once, but its addresses and its memory
 * are used again only after every processor has dropped its translations.
 * That is one flush for many pieces, made by whoever comes by with interrupts
 * on.  So a piece can be given back in any context.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_MM_VMALLOC_H
#define _KERNEL_MM_VMALLOC_H

#include <kernel/uapi/types.h>

/* Once, before anything else here.  `bytes': how long the area is.  `key':
 * random numbers for the time before random_init().  Without them nothing is
 * put at a random place: every start of the kernel gives the same addresses. */
void vmalloc_init(uint64_t bytes, const uint64_t key[2]);

/* Memory in pages from anywhere, one behind the other in the kernel's
 * addresses only: no device can be told where it is.  Rounded up to whole
 * pages; NULL when there is none. */
void *vmalloc(size_t size);
void *vzalloc(size_t size);
void vfree(const void *addr);

/* Map `n' pages the caller has, and has to give back himself: after vunmap()
 * and vmalloc_flush().  `flags' as in mm_map_page(). */
void *vmap(const uint64_t *phys, size_t n, uint64_t flags);
void vunmap(const void *addr);

/* Map the memory of a device, in pages of 2 MB where that is possible.
 * `phys' need not be the beginning of a page.  `flags' say how it is cached.
 * (Memory the direct map covers is not mapped a second time: use
 * mm_map_mmio_flags().) */
void *ioremap(uint64_t phys, size_t size, uint64_t flags);
void iounmap(const volatile void *addr);

/* A random number, for other places in the kernel's address space: good from
 * vmalloc_init() on.  Always 0 when the places are not to be random. */
uint64_t vmalloc_random(void);

/* Everything given back so far is forgotten by all processors, and free (unless
 * one of them does not answer: then it waits for the next time).  Interrupts must be on, and no spinlock held. */
void vmalloc_flush(void);

#endif /* _KERNEL_MM_VMALLOC_H */
