/* LikeOS wireless compat layer -- memory allocation (see wl/slab.h).
 *
 * The atomic reserve: per size class a short stack of kalloc'd objects,
 * protected by an interrupt-safe spinlock.  An allocation made with
 * interrupts disabled pops one (the smallest class that fits); a worker
 * refills the classes in process context.  A free made with interrupts
 * disabled is pushed onto a lock-free list the same worker drains.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#ifndef WL_HOST
#include <kernel/mm/slab.h>
#endif
#include <kernel/mm/page_use.h>

#define WL_NR_CLASSES 8
static const u32 wl_class_size[WL_NR_CLASSES] = { 32,  64,   128,  256,
						  512, 1024, 2048, 4096 };
static const u16 wl_class_target[WL_NR_CLASSES] = { 64, 64, 64, 32,
						    32, 16, 16, 8 };

struct wl_reserve {
	spinlock_t lock;
	void *head; /* linked through the objects' first word */
	u32 count;
};
static struct wl_reserve wl_res[WL_NR_CLASSES];
static struct llist_head wl_deferred; /* frees made with irqs off */
static struct work_struct wl_alloc_work;
static volatile int wl_alloc_ready;
static struct wl_alloc_stats wl_ast;

static void wl_stat(u64 *f)
{
	__atomic_fetch_add(f, 1, __ATOMIC_RELAXED);
}

/* The allocator underneath (kalloc/kfree, or the host's). */
static void *wl_raw_alloc(size_t size)
{
	return kalloc(size);
}

static void wl_raw_free(void *p)
{
	(kfree)(p);
}

static void wl_reserve_fill(void)
{
	for (int c = 0; c < WL_NR_CLASSES; c++) {
		struct wl_reserve *r = &wl_res[c];

		while (__atomic_load_n(&r->count, __ATOMIC_RELAXED) <
		       wl_class_target[c]) {
			void *obj = wl_raw_alloc(wl_class_size[c]);
			unsigned long flags;

			if (!obj)
				break;
			wl_stat(&wl_ast.refills);
			spin_lock_irqsave(&r->lock, flags);
			*(void **)obj = r->head;
			r->head = obj;
			r->count++;
			spin_unlock_irqrestore(&r->lock, flags);
		}
	}
}

static void wl_deferred_drain(void)
{
	struct llist_node *n = llist_del_all(&wl_deferred);

	while (n) {
		struct llist_node *next = n->next;

		wl_raw_free(n);
		n = next;
	}
}

static void wl_alloc_work_fn(struct work_struct *w)
{
	(void)w;
	wl_deferred_drain();
	wl_reserve_fill();
}

static void wl_alloc_kick(void)
{
	if (__atomic_load_n(&wl_alloc_ready, __ATOMIC_ACQUIRE))
		queue_work(system_wq, &wl_alloc_work);
}

int wl_alloc_init(void)
{
	if (wl_alloc_ready)
		return 0;
	for (int c = 0; c < WL_NR_CLASSES; c++)
		spinlock_init(&wl_res[c].lock, "wl_reserve");
	init_llist_head(&wl_deferred);
	INIT_WORK(&wl_alloc_work, wl_alloc_work_fn);
	wl_reserve_fill();
	__atomic_store_n(&wl_alloc_ready, 1, __ATOMIC_RELEASE);
	return 0;
}

void wl_alloc_drain(void)
{
	wl_deferred_drain();
	wl_reserve_fill();
}

void wl_alloc_get_stats(struct wl_alloc_stats *out)
{
	out->atomic_served = __atomic_load_n(&wl_ast.atomic_served,
					     __ATOMIC_RELAXED);
	out->atomic_failed = __atomic_load_n(&wl_ast.atomic_failed,
					     __ATOMIC_RELAXED);
	out->deferred_frees = __atomic_load_n(&wl_ast.deferred_frees,
					      __ATOMIC_RELAXED);
	out->refills = __atomic_load_n(&wl_ast.refills, __ATOMIC_RELAXED);
}

static void *wl_reserve_take(size_t size)
{
	for (int c = 0; c < WL_NR_CLASSES; c++) {
		struct wl_reserve *r = &wl_res[c];
		unsigned long flags;
		void *obj;
		int low;

		if (size > wl_class_size[c])
			continue;
		spin_lock_irqsave(&r->lock, flags);
		obj = r->head;
		if (obj) {
			r->head = *(void **)obj;
			r->count--;
		}
		low = r->count < wl_class_target[c] / 2u;
		spin_unlock_irqrestore(&r->lock, flags);
		if (low)
			wl_alloc_kick();
		if (obj) {
			*(void **)obj = NULL;
			wl_stat(&wl_ast.atomic_served);
			return obj;
		}
		/* this class is empty: a larger one will do */
	}
	wl_stat(&wl_ast.atomic_failed);
	wl_alloc_kick();
	return NULL;
}

void *wl_kmalloc(size_t size, gfp_t flags)
{
	void *p;

	if (!size)
		return ZERO_SIZE_PTR;
	if (size > (64UL << 20))
		return NULL;
	if (irqs_disabled())
		p = wl_reserve_take(size);
	else
		p = wl_raw_alloc(size);
	if (!p) {
		if (!(flags & __GFP_NOWARN))
			printk_ratelimited(KERN_WARNING
					   "wifi: allocation of %zu bytes failed%s\n",
					   size,
					   irqs_disabled() ? " (interrupts off)" : "");
		return NULL;
	}
	if (flags & __GFP_ZERO)
		kmemset(p, 0, size);
	return p;
}

void wl_kfree(const void *p)
{
	if (ZERO_OR_NULL_PTR(p))
		return;
	if (irqs_disabled()) {
		llist_add((struct llist_node *)p, &wl_deferred);
		wl_stat(&wl_ast.deferred_frees);
		wl_alloc_kick();
		return;
	}
	wl_raw_free((void *)p);
}

#ifdef WL_HOST
size_t wl_host_usable_size(const void *p);
size_t wl_ksize(const void *p)
{
	return ZERO_OR_NULL_PTR(p) ? 0 : wl_host_usable_size(p);
}
#else
size_t wl_ksize(const void *p)
{
	if (ZERO_OR_NULL_PTR(p))
		return 0;
	if (slab_is_large_ptr((void *)p)) {
		const large_alloc_header_t *h =
			(const large_alloc_header_t *)((const u8 *)p -
						       sizeof(*h));

		return h->size;
	}
	if (slab_is_slab_ptr((void *)p)) {
		const slab_page_t *pg =
			(const slab_page_t *)((uintptr_t)p & ~(uintptr_t)4095);

		return pg->object_size;
	}
	return 0;
}
#endif

void *wl_krealloc(const void *p, size_t new_size, gfp_t flags)
{
	size_t old;
	void *q;

	if (ZERO_OR_NULL_PTR(p))
		return wl_kmalloc(new_size, flags);
	if (!new_size) {
		wl_kfree(p);
		return ZERO_SIZE_PTR;
	}
	old = wl_ksize(p);
	if (old && new_size <= old) {
		if ((flags & __GFP_ZERO) && new_size < old)
			kmemset((u8 *)p + new_size, 0, old - new_size);
		return (void *)p;
	}
	q = wl_kmalloc(new_size, flags & ~__GFP_ZERO);
	if (!q)
		return NULL;
	if (!old) {
		/* Size unknown (cannot happen for kalloc memory). */
		WARN_ON_ONCE(1);
		wl_kfree(q);
		return NULL;
	}
	kmemcpy(q, p, old);
	if (flags & __GFP_ZERO)
		kmemset((u8 *)q + old, 0, new_size - old);
	wl_kfree(p);
	return q;
}

void kfree_sensitive(const void *p)
{
	size_t n;

	if (ZERO_OR_NULL_PTR(p))
		return;
	n = wl_ksize(p);
	if (n) {
		kmemset((void *)p, 0, n);
		__asm__ volatile("" : : "r"(p) : "memory");
	}
	wl_kfree(p);
}

void *kmemdup(const void *src, size_t len, gfp_t gfp)
{
	void *p = wl_kmalloc(len, gfp & ~__GFP_ZERO);

	if (p && len)
		kmemcpy(p, src, len);
	return p;
}

void *kmemdup_nul(const char *s, size_t len, gfp_t gfp)
{
	char *p;

	if (!s)
		return NULL;
	p = wl_kmalloc(len + 1, gfp & ~__GFP_ZERO);
	if (p) {
		kmemcpy(p, s, len);
		p[len] = 0;
	}
	return p;
}

char *kstrdup(const char *s, gfp_t gfp)
{
	return s ? kmemdup_nul(s, kstrlen(s), gfp) : NULL;
}

char *kstrndup(const char *s, size_t max, gfp_t gfp)
{
	return s ? kmemdup_nul(s, wl_strnlen(s, max), gfp) : NULL;
}

const char *kstrdup_const(const char *s, gfp_t gfp)
{
	return kstrdup(s, gfp);
}

void kfree_const(const void *x)
{
	wl_kfree(x);
}

/* ---- aligned allocations (the raw pointer sits just below) ---- */
static void *wl_kmalloc_aligned(size_t size, size_t align, gfp_t flags)
{
	u8 *raw, *p;

	if (align <= 8)
		return wl_kmalloc(size, flags);
	if (align & (align - 1))
		return NULL;
	raw = wl_kmalloc(size + align + sizeof(void *), flags);
	if (ZERO_OR_NULL_PTR(raw))
		return raw;
	p = (u8 *)ALIGN((uintptr_t)(raw + sizeof(void *)), align);
	((void **)p)[-1] = raw;
	return p;
}

static void wl_kfree_aligned(void *p, size_t align)
{
	if (ZERO_OR_NULL_PTR(p))
		return;
	if (align <= 8)
		wl_kfree(p);
	else
		wl_kfree(((void **)p)[-1]);
}

/* ---- object caches ---- */
struct kmem_cache {
	char name[32];
	unsigned int size;
	unsigned int align;
	unsigned int flags;
	void (*ctor)(void *obj);
	atomic_t live;
};

struct kmem_cache *kmem_cache_create(const char *name, unsigned int size,
				     unsigned int align, unsigned int flags,
				     void (*ctor)(void *))
{
	struct kmem_cache *s;

	if (!size)
		return NULL;
	if (flags & SLAB_HWCACHE_ALIGN && align < 64)
		align = 64;
	if (align && (align & (align - 1)))
		return NULL;
	s = wl_kmalloc(sizeof(*s), GFP_KERNEL | __GFP_ZERO);
	if (!s)
		return NULL;
	sized_strscpy(s->name, name ? name : "cache", sizeof(s->name));
	s->size = size;
	s->align = align;
	s->flags = flags;
	s->ctor = ctor;
	return s;
}

void kmem_cache_destroy(struct kmem_cache *s)
{
	if (!s)
		return;
	if (atomic_read(&s->live))
		pr_warn("wifi: cache %s destroyed with %d objects in use\n",
			s->name, atomic_read(&s->live));
	wl_kfree(s);
}

void *kmem_cache_alloc(struct kmem_cache *s, gfp_t flags)
{
	void *p = wl_kmalloc_aligned(s->size, s->align, flags);

	if (!p)
		return NULL;
	atomic_inc(&s->live);
	if (s->ctor)
		s->ctor(p);
	return p;
}

void kmem_cache_free(struct kmem_cache *s, void *obj)
{
	if (!obj)
		return;
	atomic_dec(&s->live);
	wl_kfree_aligned(obj, s->align);
}

/* ---- per-CPU allocations ---- */
void *wl_alloc_percpu(size_t size, size_t align)
{
	size_t stride = wl_percpu_stride(size, align);

	return wl_kmalloc_aligned(stride * MAX_CPUS, 64,
				  GFP_KERNEL | __GFP_ZERO);
}

void wl_free_percpu(void *p)
{
	wl_kfree_aligned(p, 64);
}

/* ---- pages ----
 * The use counts are the kernel's page-use registry (kernel/mm/page_use.h),
 * which the network stack's page fragments use too: a page a driver hands
 * over in an skb comes back here (or to its page pool) when the last skb
 * holding it is freed, in whatever context that happens. */
struct wl_page_rec {
	struct page_use u;
	/* owned pages (wl_page_register): the owner's release hook */
	void (*owner_release)(struct page *page, void *arg);
};

/* The last use of an alloc_pages() block is gone (any context; the
 * registry has unregistered it). */
static void wl_page_block_release(struct page *page, struct page_use *u)
{
	mm_free_contiguous_pages(virt_to_phys(page), 1UL << u->order);
	wl_kfree(container_of(u, struct wl_page_rec, u));
}

/* The last use of an owned page is gone: the owner recycles or
 * unregisters it (any context). */
static void wl_page_owned_release(struct page *page, struct page_use *u)
{
	struct wl_page_rec *rec = container_of(u, struct wl_page_rec, u);

	rec->owner_release(page, u->arg);
}

struct page *alloc_pages(gfp_t gfp, unsigned int order)
{
	struct wl_page_rec *rec;
	size_t n = 1UL << order;
	struct page *page;
	u64 phys;

	if (order > 10)
		return NULL;
	rec = wl_kmalloc(sizeof(*rec), GFP_ATOMIC | __GFP_NOWARN);
	if (!rec)
		return NULL;
	phys = mm_allocate_contiguous_pages_aligned(n, n);
	if (!phys || !is_phys_in_direct_map(phys + n * PAGE_SIZE - 1)) {
		if (phys)
			mm_free_contiguous_pages(phys, n);
		wl_kfree(rec);
		return NULL;
	}
	if (gfp & __GFP_ZERO)
		kmemset(phys_to_virt(phys), 0, n * PAGE_SIZE);
	page = (struct page *)phys_to_virt(phys);
	rec->owner_release = NULL;
	if (page_use_add(&rec->u, page, order, 0, wl_page_block_release,
			 NULL)) {
		mm_free_contiguous_pages(phys, n);
		wl_kfree(rec);
		return NULL;
	}
	return page;
}

void get_page(struct page *page)
{
	page_use_get(page);
}

void put_page(struct page *page)
{
	page_use_put(page);
}

int wl_page_register(struct page *page, unsigned int order,
		     void (*release)(struct page *page, void *arg), void *arg)
{
	struct wl_page_rec *rec;
	int rc;

	if (!page || !release || ((unsigned long)page & ~PAGE_MASK))
		return -EINVAL;
	rec = wl_kmalloc(sizeof(*rec), GFP_ATOMIC | __GFP_NOWARN);
	if (!rec)
		return -ENOMEM;
	rec->owner_release = release;
	rc = page_use_add(&rec->u, page, order, 1, wl_page_owned_release, arg);
	if (rc)
		wl_kfree(rec);
	return rc;
}

void wl_page_unregister(struct page *page)
{
	struct page_use *u = page_use_remove(page);

	if (u)
		wl_kfree(container_of(u, struct wl_page_rec, u));
}

bool wl_page_is_owned(const void *addr)
{
	const struct page_use *u =
		page_use_find((const struct page *)((unsigned long)addr &
						    PAGE_MASK));

	return u && u->keep;
}

void wl_free_frag(void *data)
{
	if (!data)
		return;
	/* A registered page (a page pool's, or an alloc_pages block a
	 * driver built its buffer in) is put; anything else is heap. */
	if (page_use_find(virt_to_page(data)))
		put_page(virt_to_page(data));
	else
		kfree(data);
}

void __free_pages(struct page *page, unsigned int order)
{
	(void)order;
	if (page)
		put_page(page);
}

int page_ref_count(const struct page *page)
{
	return page_use_count(page);
}

/* ---- device-managed memory ---- */
static void wl_devm_kmalloc_release(struct device *dev, void *res)
{
	(void)dev;
	(void)res;
}

void *devm_kmalloc(struct device *dev, size_t size, gfp_t gfp)
{
	void *res;

	if (!size)
		return ZERO_SIZE_PTR;
	res = devres_alloc(wl_devm_kmalloc_release, size, gfp);
	if (!res)
		return NULL;
	devres_add(dev, res);
	return res;
}

static int wl_devm_match_ptr(struct device *dev, void *res, void *data)
{
	(void)dev;
	return res == data;
}

void devm_kfree(struct device *dev, const void *p)
{
	if (ZERO_OR_NULL_PTR(p))
		return;
	WARN_ON(devres_release(dev, wl_devm_kmalloc_release,
			       wl_devm_match_ptr, (void *)p));
}

char *devm_kstrdup(struct device *dev, const char *s, gfp_t gfp)
{
	size_t n;
	char *p;

	if (!s)
		return NULL;
	n = kstrlen(s) + 1;
	p = devm_kmalloc(dev, n, gfp);
	if (p)
		kmemcpy(p, s, n);
	return p;
}

const char *devm_kstrdup_const(struct device *dev, const char *s, gfp_t gfp)
{
	return devm_kstrdup(dev, s, gfp);
}

void *devm_kmemdup(struct device *dev, const void *src, size_t len, gfp_t gfp)
{
	void *p = devm_kmalloc(dev, len, gfp);

	if (p && len)
		kmemcpy(p, src, len);
	return p;
}

char *devm_kasprintf(struct device *dev, gfp_t gfp, const char *fmt, ...)
{
	va_list ap, aq;
	char *p;
	int n;

	va_start(ap, fmt);
	va_copy(aq, ap);
	n = wl_vsnprintf(NULL, 0, fmt, aq);
	va_end(aq);
	p = n < 0 ? NULL : devm_kmalloc(dev, (size_t)n + 1, gfp);
	if (p)
		wl_vsnprintf(p, (size_t)n + 1, fmt, ap);
	va_end(ap);
	return p;
}

void *devm_krealloc(struct device *dev, void *ptr, size_t size, gfp_t gfp)
{
	void *q;
	size_t old;

	if (!size) {
		devm_kfree(dev, ptr);
		return ZERO_SIZE_PTR;
	}
	/* A former zero-size allocation has no resource behind it. */
	if (ZERO_OR_NULL_PTR(ptr))
		return devm_kmalloc(dev, size, gfp);
	old = wl_devres_size(ptr);
	if (size <= old)
		return ptr;
	q = devm_kmalloc(dev, size, gfp & ~__GFP_ZERO);
	if (!q)
		return NULL;
	kmemcpy(q, ptr, min(old, size));
	if ((gfp & __GFP_ZERO) && size > old)
		kmemset((u8 *)q + old, 0, size - old);
	devm_kfree(dev, ptr);
	return q;
}
