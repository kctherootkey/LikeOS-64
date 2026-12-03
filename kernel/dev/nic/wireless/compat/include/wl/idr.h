/* LikeOS wireless compat layer -- ID maps: xarray (subset), idr and the
 * ida names (xarray.h, idr.h).
 *
 * The xarray is a radix tree of 64-way nodes.  Lookups (xa_load, idr_find,
 * the iterators) are lock-free under RCU and may run in any context;
 * stores, erases and allocations take the array's spinlock (with
 * interrupts off for XA_FLAGS_LOCK_IRQ arrays, bottom halves off for
 * XA_FLAGS_LOCK_BH) and allocate nodes with the caller's gfp flags, so they
 * work in atomic context with GFP_ATOMIC.  Emptied nodes are freed after
 * an RCU grace period.  Marks are not supported; allocation (xa_alloc,
 * idr_alloc) finds the lowest free index through per-node "full" bitmaps.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_IDR_H
#define WL_IDR_H

#include <wl/types.h>
#include <wl/spinlock.h>
#include <wl/slab.h>

#define XA_CHUNK_SHIFT 6
#define XA_CHUNK_SIZE (1UL << XA_CHUNK_SHIFT)

#define XA_FLAGS_LOCK_IRQ 0x1u
#define XA_FLAGS_LOCK_BH 0x2u
#define XA_FLAGS_TRACK_FREE 0x4u
#define XA_FLAGS_ZERO_BUSY 0x8u /* allocations start at 1 */
#define XA_FLAGS_ALLOC (XA_FLAGS_TRACK_FREE)
#define XA_FLAGS_ALLOC1 (XA_FLAGS_TRACK_FREE | XA_FLAGS_ZERO_BUSY)

struct wl_xa_node;
struct xarray {
	spinlock_t xa_lock;
	gfp_t xa_flags;
	struct wl_xa_node __rcu *xa_head;
};
#define XARRAY_INIT(name, flags)                                         \
	{ .xa_lock = SPINLOCK_INIT(#name), .xa_flags = (flags), .xa_head = NULL }
#define DEFINE_XARRAY_FLAGS(name, flags) struct xarray name = XARRAY_INIT(name, flags)
#define DEFINE_XARRAY(name) DEFINE_XARRAY_FLAGS(name, 0)
#define DEFINE_XARRAY_ALLOC(name) DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC)
#define DEFINE_XARRAY_ALLOC1(name) DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC1)
static inline void xa_init_flags(struct xarray *xa, gfp_t flags)
{
	spinlock_init(&xa->xa_lock, "xarray");
	xa->xa_flags = flags;
	xa->xa_head = NULL;
}
static inline void xa_init(struct xarray *xa)
{
	xa_init_flags(xa, 0);
}
static inline bool xa_empty(const struct xarray *xa)
{
	return READ_ONCE(xa->xa_head) == NULL;
}

/* Value entries and error entries (never stored). */
static inline void *xa_mk_value(unsigned long v)
{
	return (void *)((v << 1) | 1);
}
static inline unsigned long xa_to_value(const void *entry)
{
	return (unsigned long)entry >> 1;
}
static inline bool xa_is_value(const void *entry)
{
	return (unsigned long)entry & 1;
}
static inline void *xa_mk_err(int err)
{
	return (void *)(((unsigned long)(long)err << 2) | 2);
}
static inline bool xa_is_err(const void *entry)
{
	return ((unsigned long)entry & 3) == 2 &&
	       (long)entry >= -((long)MAX_ERRNO << 2);
}
static inline int xa_err(void *entry)
{
	return xa_is_err(entry) ? (int)((long)entry >> 2) : 0;
}

struct xa_limit {
	u32 max;
	u32 min;
};
#define XA_LIMIT(_min, _max) (struct xa_limit){ .min = (_min), .max = (_max) }
#define xa_limit_32b XA_LIMIT(0, UINT_MAX)
#define xa_limit_31b XA_LIMIT(0, INT_MAX)
#define xa_limit_16b XA_LIMIT(0, USHRT_MAX)

void *xa_load(struct xarray *xa, unsigned long index);
void *xa_store(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp);
void *xa_erase(struct xarray *xa, unsigned long index);
int xa_insert(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp);
void *xa_cmpxchg(struct xarray *xa, unsigned long index, void *old,
		 void *entry, gfp_t gfp);
int xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
	     gfp_t gfp);
int xa_alloc_cyclic(struct xarray *xa, u32 *id, void *entry,
		    struct xa_limit limit, u32 *next, gfp_t gfp);
/* The first present entry at index >= *index and <= max: *index set to
 * it; NULL when none. */
void *xa_find(struct xarray *xa, unsigned long *index, unsigned long max,
	      unsigned int filter);
void *xa_find_after(struct xarray *xa, unsigned long *index,
		    unsigned long max, unsigned int filter);
void xa_destroy(struct xarray *xa);
/* Locked forms (caller holds xa_lock). */
void *__xa_store(struct xarray *xa, unsigned long index, void *entry,
		 gfp_t gfp);
void *__xa_erase(struct xarray *xa, unsigned long index);
int __xa_insert(struct xarray *xa, unsigned long index, void *entry,
		gfp_t gfp);
int __xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
	       gfp_t gfp);
#define XA_PRESENT 0x8000000U
#define xa_store_bh(xa, i, e, g) xa_store(xa, i, e, g)
#define xa_store_irq(xa, i, e, g) xa_store(xa, i, e, g)
#define xa_erase_bh(xa, i) xa_erase(xa, i)
#define xa_erase_irq(xa, i) xa_erase(xa, i)
#define xa_alloc_bh(xa, id, e, l, g) xa_alloc(xa, id, e, l, g)
#define xa_alloc_irq(xa, id, e, l, g) xa_alloc(xa, id, e, l, g)
#define xa_lock(xa) spin_lock(&(xa)->xa_lock)
#define xa_unlock(xa) spin_unlock(&(xa)->xa_lock)
#define xa_lock_bh(xa) spin_lock_bh(&(xa)->xa_lock)
#define xa_unlock_bh(xa) spin_unlock_bh(&(xa)->xa_lock)
#define xa_lock_irq(xa) spin_lock_irq(&(xa)->xa_lock)
#define xa_unlock_irq(xa) spin_unlock_irq(&(xa)->xa_lock)
#define xa_lock_irqsave(xa, flags) spin_lock_irqsave(&(xa)->xa_lock, flags)
#define xa_unlock_irqrestore(xa, flags) spin_unlock_irqrestore(&(xa)->xa_lock, flags)
#define xa_for_each_range(xa, index, entry, start, last)                 \
	for (index = (start), entry = xa_find((xa), &(index), (last), XA_PRESENT); \
	     entry;                                                      \
	     entry = xa_find_after((xa), &(index), (last), XA_PRESENT))
#define xa_for_each_start(xa, index, entry, start)                       \
	xa_for_each_range(xa, index, entry, start, ULONG_MAX)
#define xa_for_each(xa, index, entry) xa_for_each_start(xa, index, entry, 0)

/* ---- idr: an xarray with integer allocation ---- */
struct idr {
	struct xarray idr_rt;
	unsigned int idr_base;
	unsigned int idr_next;
};
#define IDR_INIT_BASE(name, base)                                        \
	{ .idr_rt = XARRAY_INIT(name, XA_FLAGS_ALLOC), .idr_base = (base), \
	  .idr_next = 0 }
#define IDR_INIT(name) IDR_INIT_BASE(name, 0)
#define DEFINE_IDR(name) struct idr name = IDR_INIT(name)
static inline void idr_init_base(struct idr *idr, int base)
{
	xa_init_flags(&idr->idr_rt, XA_FLAGS_ALLOC);
	idr->idr_base = (unsigned int)base;
	idr->idr_next = 0;
}
static inline void idr_init(struct idr *idr)
{
	idr_init_base(idr, 0);
}
/* A free id in [start, end) (end <= 0: up to INT_MAX) for `ptr': the id,
 * -ENOSPC or -ENOMEM. */
int idr_alloc(struct idr *idr, void *ptr, int start, int end, gfp_t gfp);
int idr_alloc_cyclic(struct idr *idr, void *ptr, int start, int end,
		     gfp_t gfp);
int idr_alloc_u32(struct idr *idr, void *ptr, u32 *nextid, unsigned long max,
		  gfp_t gfp);
void *idr_find(const struct idr *idr, unsigned long id);
void *idr_remove(struct idr *idr, unsigned long id);
void *idr_replace(struct idr *idr, void *ptr, unsigned long id);
void idr_destroy(struct idr *idr);
void *idr_get_next(struct idr *idr, int *nextid);
void *idr_get_next_ul(struct idr *idr, unsigned long *nextid);
int idr_for_each(const struct idr *idr,
		 int (*fn)(int id, void *p, void *data), void *data);
static inline bool idr_is_empty(const struct idr *idr)
{
	return xa_empty(&idr->idr_rt);
}
#define idr_preload(gfp) do { (void)(gfp); } while (0)
#define idr_preload_end() do { } while (0)
#define idr_for_each_entry(idr, entry, id)                               \
	for (id = 0; ((entry) = idr_get_next(idr, &(id))) != NULL; id += 1U)
#define idr_for_each_entry_ul(idr, entry, tmp, id)                       \
	for (tmp = 0, id = 0;                                            \
	     ((entry) = tmp <= id ? idr_get_next_ul(idr, &(id)) : NULL) != NULL; \
	     tmp = id, ++id)
#define idr_for_each_entry_continue(idr, entry, id)                      \
	for ((entry) = idr_get_next((idr), &(id)); entry;                \
	     ++id, (entry) = idr_get_next((idr), &(id)))

/* ---- ida: the LikeOS allocator (kernel/ke/ida.h) ---- */
#undef ida_init
#define ida_init(ida) (ida_init)((ida), #ida)
static inline int ida_simple_get(struct ida *ida, unsigned int start,
				 unsigned int end, gfp_t gfp)
{
	(void)gfp;
	return ida_alloc_range(ida, start, end ? end - 1 : IDA_MAX);
}
#define ida_simple_remove(ida, id) ida_free((ida), (id))
#define ida_is_empty(ida) ((ida)->nr_allocated == 0)
/* the conventional form passes allocation flags */
#define ida_alloc(ida, ...) (ida_alloc)(ida)

#endif /* WL_IDR_H */
