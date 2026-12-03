/* LikeOS wireless compat layer -- memory allocation (slab.h, gfp.h,
 * vmalloc.h, mm.h subset, device-managed allocations).
 *
 * kmalloc and friends sit on kalloc.  Two rules of the LikeOS allocator
 * shape them:
 *   * kalloc/kfree must not run with interrupts disabled (an allocation
 *     or free may need a TLB shootdown that a CPU spinning with
 *     interrupts off could never acknowledge).  So an allocation made
 *     with interrupts off (GFP_ATOMIC under spin_lock_irqsave, in a hard
 *     interrupt handler) is served from a per-size reserve of objects that
 *     a worker keeps filled, up to 4 KB; a free with interrupts off is
 *     deferred to that worker.  With interrupts on -- process context,
 *     softirq context (ksoftirqd), timers, tasklets -- kalloc is called
 *     directly, whatever the gfp flags say;
 *   * kalloc memory is physically contiguous: vmalloc() is kmalloc(), and
 *     a very large vmalloc can fail on fragmentation where a virtually
 *     mapped one would not.
 * kmalloc(0) returns ZERO_SIZE_PTR, which kfree accepts.  Allocations are
 * aligned to 8 bytes (kalloc's guarantee); kmem caches honour the
 * alignment they are created with.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_SLAB_H
#define WL_SLAB_H

#include <wl/types.h>
#include <wl/string.h>

struct device;

/* ---- gfp flags ---- */
#define __GFP_DMA 0x01u
#define __GFP_HIGHMEM 0x02u
#define __GFP_DMA32 0x04u
#define __GFP_MOVABLE 0x08u
#define __GFP_RECLAIMABLE 0x10u
#define __GFP_HIGH 0x20u
#define __GFP_IO 0x40u
#define __GFP_FS 0x80u
#define __GFP_ZERO 0x100u
#define __GFP_DIRECT_RECLAIM 0x400u
#define __GFP_KSWAPD_RECLAIM 0x800u
#define __GFP_WRITE 0x1000u
#define __GFP_NOWARN 0x2000u
#define __GFP_RETRY_MAYFAIL 0x4000u
#define __GFP_NOFAIL 0x8000u
#define __GFP_NORETRY 0x10000u
#define __GFP_MEMALLOC 0x20000u
#define __GFP_COMP 0x40000u
#define __GFP_NOMEMALLOC 0x80000u
#define __GFP_HARDWALL 0x100000u
#define __GFP_THISNODE 0x200000u
#define __GFP_ACCOUNT 0x400000u
#define __GFP_RECLAIM (__GFP_DIRECT_RECLAIM | __GFP_KSWAPD_RECLAIM)
#define GFP_ATOMIC (__GFP_HIGH | __GFP_KSWAPD_RECLAIM)
#define GFP_NOWAIT (__GFP_KSWAPD_RECLAIM)
#define GFP_NOIO (__GFP_RECLAIM)
#define GFP_NOFS (__GFP_RECLAIM | __GFP_IO)
#define GFP_KERNEL (__GFP_RECLAIM | __GFP_IO | __GFP_FS)
#define GFP_KERNEL_ACCOUNT (GFP_KERNEL | __GFP_ACCOUNT)
#define GFP_USER (__GFP_RECLAIM | __GFP_IO | __GFP_FS | __GFP_HARDWALL)
#define GFP_DMA __GFP_DMA
#define GFP_DMA32 __GFP_DMA32
#define GFP_HIGHUSER (GFP_USER | __GFP_HIGHMEM)
#define GFP_TRANSHUGE_LIGHT 0u
static inline bool gfpflags_allow_blocking(gfp_t f)
{
	return (f & __GFP_DIRECT_RECLAIM) != 0;
}

#define ZERO_SIZE_PTR ((void *)16)
#define ZERO_OR_NULL_PTR(x) ((unsigned long)(x) <= (unsigned long)ZERO_SIZE_PTR)
#define ARCH_KMALLOC_MINALIGN 8
#define ARCH_DMA_MINALIGN 64
#define KMALLOC_MAX_SIZE (32UL << 20)
#define SLAB_HWCACHE_ALIGN 0x2000u
#define SLAB_PANIC 0x40000u
#define SLAB_ACCOUNT 0x4000000u
#define SLAB_TYPESAFE_BY_RCU 0x80000u

/* ---- allocation (wl_alloc.c) ---- */
void *wl_kmalloc(size_t size, gfp_t flags) __malloc;
void wl_kfree(const void *p);
void *wl_krealloc(const void *p, size_t new_size, gfp_t flags);
size_t wl_ksize(const void *p);
void kfree_sensitive(const void *p);
void *kmemdup(const void *src, size_t len, gfp_t gfp);
void *kmemdup_nul(const char *s, size_t len, gfp_t gfp);
char *kstrdup(const char *s, gfp_t gfp);
char *kstrndup(const char *s, size_t max, gfp_t gfp);
const char *kstrdup_const(const char *s, gfp_t gfp);
void kfree_const(const void *x);

/* The LikeOS kfree/kcalloc/krealloc have other signatures: in code that
 * includes this header the conventional ones apply. */
#define kfree(p) wl_kfree(p)
#define kcalloc(n, size, flags) wl_kmalloc_array((n), (size), (flags) | __GFP_ZERO)
#define krealloc(p, size, flags) wl_krealloc((p), (size), (flags))
#define ksize(p) wl_ksize(p)
#define kzfree(p) kfree_sensitive(p)

static inline void *kmalloc(size_t size, gfp_t flags)
{
	return wl_kmalloc(size, flags);
}
static inline void *kzalloc(size_t size, gfp_t flags)
{
	return wl_kmalloc(size, flags | __GFP_ZERO);
}
static inline void *wl_kmalloc_array(size_t n, size_t size, gfp_t flags)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return wl_kmalloc(bytes, flags);
}
#define kmalloc_array(n, size, flags) wl_kmalloc_array((n), (size), (flags))
#define kmalloc_node(size, flags, node) kmalloc((size), (flags))
#define kzalloc_node(size, flags, node) kzalloc((size), (flags))
#define kcalloc_node(n, size, flags, node) kcalloc((n), (size), (flags))
/* Typed allocations: kmalloc_obj(var_or_type[, gfp]) and friends (the
 * gfp flags default to GFP_KERNEL). */
#define __wl_dgfp(_x, a, ...) a
#define default_gfp(...) __wl_dgfp(_, ##__VA_ARGS__, GFP_KERNEL)
#define __wl_alloc_objs(KMALLOC, GFP, TYPE, COUNT)                       \
	((TYPE *)KMALLOC(size_mul(sizeof(TYPE), (COUNT)), (GFP)))
#define __set_flex_counter(fam, count) do { } while (0)
#define __wl_alloc_flex(KMALLOC, GFP, TYPE, FAM, COUNT)                  \
	((TYPE *)KMALLOC(struct_size_t(TYPE, FAM, (COUNT)), (GFP)))
#define kmalloc_obj(V, ...) __wl_alloc_objs(kmalloc, default_gfp(__VA_ARGS__), typeof(V), 1)
#define kmalloc_objs(V, N, ...) __wl_alloc_objs(kmalloc, default_gfp(__VA_ARGS__), typeof(V), N)
#define kmalloc_flex(V, F, N, ...) __wl_alloc_flex(kmalloc, default_gfp(__VA_ARGS__), typeof(V), F, N)
#define kzalloc_obj(V, ...) __wl_alloc_objs(kzalloc, default_gfp(__VA_ARGS__), typeof(V), 1)
#define kzalloc_objs(V, N, ...) __wl_alloc_objs(kzalloc, default_gfp(__VA_ARGS__), typeof(V), N)
#define kzalloc_flex(V, F, N, ...) __wl_alloc_flex(kzalloc, default_gfp(__VA_ARGS__), typeof(V), F, N)
#define kvmalloc_obj(V, ...) __wl_alloc_objs(kvmalloc, default_gfp(__VA_ARGS__), typeof(V), 1)
#define kvmalloc_objs(V, N, ...) __wl_alloc_objs(kvmalloc, default_gfp(__VA_ARGS__), typeof(V), N)
#define kvmalloc_flex(V, F, N, ...) __wl_alloc_flex(kvmalloc, default_gfp(__VA_ARGS__), typeof(V), F, N)
#define kvzalloc_obj(V, ...) __wl_alloc_objs(kvzalloc, default_gfp(__VA_ARGS__), typeof(V), 1)
#define kvzalloc_objs(V, N, ...) __wl_alloc_objs(kvzalloc, default_gfp(__VA_ARGS__), typeof(V), N)
#define kvzalloc_flex(V, F, N, ...) __wl_alloc_flex(kvzalloc, default_gfp(__VA_ARGS__), typeof(V), F, N)
#define kvmemdup(src, len, gfp) kmemdup((src), (len), (gfp))
static inline void *krealloc_array(void *p, size_t n, size_t size,
				   gfp_t flags)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return wl_krealloc(p, bytes, flags);
}
static inline size_t kmalloc_size_roundup(size_t size)
{
	return size < 16 ? 16 : (size + 15) & ~(size_t)15;
}
static inline void *kmemdup_array(const void *src, size_t count,
				  size_t element_size, gfp_t gfp)
{
	size_t bytes;

	if (__builtin_mul_overflow(count, element_size, &bytes))
		return NULL;
	return kmemdup(src, bytes, gfp);
}

/* "Virtually contiguous" memory: physically contiguous here.  A request
 * for nothing fails (NULL), as vmalloc does; it is not kmalloc's
 * ZERO_SIZE_PTR (callers test for NULL only and would write through it). */
static inline void *wl_vmalloc(size_t size, gfp_t gfp)
{
	return size ? wl_kmalloc(size, gfp) : NULL;
}
static inline void *vmalloc(unsigned long size)
{
	return wl_vmalloc(size, GFP_KERNEL);
}
static inline void *vzalloc(unsigned long size)
{
	return wl_vmalloc(size, GFP_KERNEL | __GFP_ZERO);
}
static inline void *vmalloc_array(size_t n, size_t size)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return wl_vmalloc(bytes, GFP_KERNEL);
}
static inline void *vcalloc(size_t n, size_t size)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return wl_vmalloc(bytes, GFP_KERNEL | __GFP_ZERO);
}
#define vfree(p) wl_kfree(p)
#define vmalloc_node(size, node) vmalloc(size)
#define vzalloc_node(size, node) vzalloc(size)
static inline void *kvmalloc(size_t size, gfp_t flags)
{
	return wl_kmalloc(size, flags);
}
static inline void *kvzalloc(size_t size, gfp_t flags)
{
	return wl_kmalloc(size, flags | __GFP_ZERO);
}
#define kvmalloc_array(n, size, flags) wl_kmalloc_array((n), (size), (flags))
#define kvcalloc(n, size, flags) wl_kmalloc_array((n), (size), (flags) | __GFP_ZERO)
#define kvmalloc_node(size, flags, node) kvmalloc((size), (flags))
#define kvzalloc_node(size, flags, node) kvzalloc((size), (flags))
#define kvfree(p) wl_kfree(p)
#define kvfree_sensitive(p, len) kfree_sensitive(p)
#define kvrealloc(p, size, flags) wl_krealloc((p), (size), (flags))
static inline bool is_vmalloc_addr(const void *p)
{
	(void)p;
	return 0;
}

/* ---- object caches ---- */
struct kmem_cache;
struct kmem_cache *kmem_cache_create(const char *name, unsigned int size,
				     unsigned int align, unsigned int flags,
				     void (*ctor)(void *));
void kmem_cache_destroy(struct kmem_cache *s);
void *kmem_cache_alloc(struct kmem_cache *s, gfp_t flags);
void kmem_cache_free(struct kmem_cache *s, void *obj);
static inline void *kmem_cache_zalloc(struct kmem_cache *s, gfp_t flags)
{
	return kmem_cache_alloc(s, flags | __GFP_ZERO);
}
#define KMEM_CACHE(__struct, __flags)                                    \
	kmem_cache_create(#__struct, sizeof(struct __struct),            \
			  __alignof__(struct __struct), (__flags), NULL)

/* ---- whole pages ---- */
/* A page is named by its direct-map address: struct page * is that
 * address.  alloc_pages(order) gives 2^order contiguous pages aligned to
 * their size, with a use count of one (get_page/put_page count uses on
 * the first page of the block; the last put frees the
 * whole block).  The counts are the kernel's page-use registry
 * (kernel/mm/page_use.h), shared with the network stack's skb page
 * fragments: a page in an skb comes back when the last skb holding it is
 * freed, in any context. */
struct page;
struct page *alloc_pages(gfp_t gfp, unsigned int order);
void __free_pages(struct page *page, unsigned int order);
void get_page(struct page *page);
void put_page(struct page *page);
int page_ref_count(const struct page *page);
/* Pages an owner allocated itself (page_pool, wl_page_pool.c): registered
 * with a use count of one, get_page/put_page count uses as for any page;
 * when the count reaches zero `release(page, arg)' runs (any context)
 * instead of a free, and the owner reuses the page (get_page) or ends it
 * with wl_page_unregister() and frees its memory.  wl_page_is_owned()
 * tells such pages (the address of their first page) from others;
 * wl_free_frag() frees a receive buffer of any kind (put_page for a
 * registered page, kfree for heap memory). */
int wl_page_register(struct page *page, unsigned int order,
		     void (*release)(struct page *page, void *arg), void *arg);
void wl_page_unregister(struct page *page);
bool wl_page_is_owned(const void *addr);
void wl_free_frag(void *data);
static inline struct page *alloc_page(gfp_t gfp)
{
	return alloc_pages(gfp, 0);
}
#define dev_alloc_pages(order) alloc_pages(GFP_ATOMIC | __GFP_NOWARN, (order))
#define dev_alloc_page() dev_alloc_pages(0)
#define __free_page(p) __free_pages((p), 0)
#define alloc_pages_node(nid, gfp, order) alloc_pages((gfp), (order))
static inline void *page_address(const struct page *page)
{
	return (void *)page;
}
static inline struct page *virt_to_page(const void *addr)
{
	return (struct page *)((unsigned long)addr & PAGE_MASK);
}
#define virt_to_head_page(addr) virt_to_page(addr)
#define page_to_virt(p) page_address(p)
static inline phys_addr_t page_to_phys(const struct page *page)
{
	return virt_to_phys((void *)page);
}
static inline struct page *phys_to_page(phys_addr_t pa)
{
	return (struct page *)phys_to_virt(pa & PAGE_MASK);
}
#define pfn_to_page(pfn) phys_to_page((phys_addr_t)(pfn) << PAGE_SHIFT)
#define page_to_pfn(p) (page_to_phys(p) >> PAGE_SHIFT)
static inline unsigned long __get_free_pages(gfp_t gfp, unsigned int order)
{
	return (unsigned long)alloc_pages(gfp, order);
}
#define __get_free_page(gfp) __get_free_pages((gfp), 0)
#define get_zeroed_page(gfp) __get_free_pages((gfp) | __GFP_ZERO, 0)
static inline void free_pages(unsigned long addr, unsigned int order)
{
	if (addr)
		__free_pages((struct page *)addr, order);
}
#define free_page(addr) free_pages((addr), 0)
#define page_is_pfmemalloc(p) 0
#define compound_head(p) (p)
#define page_folio(p) (p)

/* ---- device-managed memory: released when the device's driver is
 * unbound (or its probe fails), last allocated first ---- */
void *devm_kmalloc(struct device *dev, size_t size, gfp_t gfp) __malloc;
void devm_kfree(struct device *dev, const void *p);
char *devm_kstrdup(struct device *dev, const char *s, gfp_t gfp);
const char *devm_kstrdup_const(struct device *dev, const char *s, gfp_t gfp);
void *devm_kmemdup(struct device *dev, const void *src, size_t len, gfp_t gfp);
char *devm_kasprintf(struct device *dev, gfp_t gfp, const char *fmt, ...)
	__printf(3, 4);
void *devm_krealloc(struct device *dev, void *ptr, size_t size, gfp_t gfp);
static inline void *devm_kzalloc(struct device *dev, size_t size, gfp_t gfp)
{
	return devm_kmalloc(dev, size, gfp | __GFP_ZERO);
}
static inline void *devm_kmalloc_array(struct device *dev, size_t n,
				       size_t size, gfp_t flags)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return devm_kmalloc(dev, bytes, flags);
}
static inline void *devm_kmemdup_array(struct device *dev, const void *src,
				       size_t n, size_t size, gfp_t gfp)
{
	size_t bytes;

	if (__builtin_mul_overflow(n, size, &bytes))
		return NULL;
	return devm_kmemdup(dev, src, bytes, gfp);
}
static inline void *devm_kcalloc(struct device *dev, size_t n, size_t size,
				 gfp_t flags)
{
	return devm_kmalloc_array(dev, n, size, flags | __GFP_ZERO);
}

/* error pointers are skipped as well: a lookup that failed hands one back
 * (iwl_acpi_get_phy_filters on a machine without the ACPI method) */
DEFINE_FREE(kfree, void *, if (!IS_ERR_OR_NULL(_T)) wl_kfree(_T))
DEFINE_FREE(kvfree, void *, if (!IS_ERR_OR_NULL(_T)) wl_kfree(_T))

/* Memory accounting hooks of the allocator (diagnostics, tests). */
struct wl_alloc_stats {
	u64 atomic_served; /* allocations served from the reserve */
	u64 atomic_failed; /* ... that found it empty or too small */
	u64 deferred_frees; /* frees deferred to the worker */
	u64 refills; /* reserve objects allocated by the worker */
};
void wl_alloc_get_stats(struct wl_alloc_stats *out);
/* Fill the atomic reserve and start the worker (wl_late_init).  May
 * sleep. */
int wl_alloc_init(void);
/* Free deferred objects and top the reserve up now (tests, teardown). */
void wl_alloc_drain(void);

#endif /* WL_SLAB_H */
