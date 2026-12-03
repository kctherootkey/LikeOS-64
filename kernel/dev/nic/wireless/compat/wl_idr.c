/* LikeOS wireless compat layer -- xarray (radix tree of 64-way nodes)
 * and idr on top of it (see wl/idr.h).
 *
 * A node at `shift' s covers 64 << s indices; leaves (s = 0) hold the
 * entries.  `full' has bit i set when slot i is in use (leaf) or its
 * subtree is completely in use (interior): allocation descends only into
 * subtrees that are not full.  Writers hold xa_lock; readers walk with
 * RCU-published pointers only, and nodes that leave the tree are freed
 * after a grace period.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

struct wl_xa_node {
	u8 shift;
	u8 offset; /* slot in the parent */
	u16 count; /* non-NULL slots */
	struct wl_xa_node *parent;
	unsigned long full;
	void __rcu *slots[XA_CHUNK_SIZE];
	struct rcu_head rcu;
};

/* What an allocation without an entry stores: reserved, reads as NULL. */
static const char wl_xa_zero_mark;
#define WL_XA_ZERO ((void *)&wl_xa_zero_mark)

static void *wl_xa_visible(void *entry)
{
	return entry == WL_XA_ZERO ? NULL : entry;
}

static unsigned long wl_xa_node_max(const struct wl_xa_node *n)
{
	unsigned int bits = n->shift + XA_CHUNK_SHIFT;

	return bits >= BITS_PER_LONG ? ULONG_MAX : (1UL << bits) - 1;
}

static struct wl_xa_node *wl_xa_node_alloc(unsigned int shift, gfp_t gfp)
{
	struct wl_xa_node *n = wl_kmalloc(sizeof(*n), gfp | __GFP_ZERO);

	if (n)
		n->shift = (u8)shift;
	return n;
}

static void wl_xa_node_free(struct wl_xa_node *n)
{
	kfree_rcu(n, rcu);
}

static void wl_xa_lock(struct xarray *xa, unsigned long *flags)
{
	if (xa->xa_flags & XA_FLAGS_LOCK_IRQ)
		spin_lock_irqsave(&xa->xa_lock, *flags);
	else if (xa->xa_flags & XA_FLAGS_LOCK_BH)
		spin_lock_bh(&xa->xa_lock);
	else
		spin_lock(&xa->xa_lock);
}

static void wl_xa_unlock(struct xarray *xa, unsigned long flags)
{
	if (xa->xa_flags & XA_FLAGS_LOCK_IRQ)
		spin_unlock_irqrestore(&xa->xa_lock, flags);
	else if (xa->xa_flags & XA_FLAGS_LOCK_BH)
		spin_unlock_bh(&xa->xa_lock);
	else
		spin_unlock(&xa->xa_lock);
}

/* ---- lookups (RCU) ---- */

static void *wl_xa_load_rcu(struct xarray *xa, unsigned long index)
{
	struct wl_xa_node *n = rcu_dereference(xa->xa_head);

	if (!n || index > wl_xa_node_max(n))
		return NULL;
	while (n->shift) {
		n = rcu_dereference(
			n->slots[(index >> n->shift) & (XA_CHUNK_SIZE - 1)]);
		if (!n)
			return NULL;
	}
	return rcu_dereference(n->slots[index & (XA_CHUNK_SIZE - 1)]);
}

void *xa_load(struct xarray *xa, unsigned long index)
{
	void *e;

	rcu_read_lock();
	e = wl_xa_load_rcu(xa, index);
	rcu_read_unlock();
	return wl_xa_visible(e);
}

/* The first present entry at an index in [*index, max] below `n' (which
 * covers indices from `base'); *index set to it. */
static void *wl_xa_find_in(struct wl_xa_node *n, unsigned long base,
			   unsigned long *index, unsigned long max)
{
	unsigned long span = 1UL << n->shift;
	unsigned int off;

	if (*index > base + wl_xa_node_max(n))
		return NULL;
	off = *index > base ? (unsigned int)((*index - base) >> n->shift) : 0;
	for (; off < XA_CHUNK_SIZE; off++) {
		unsigned long sbase = base + off * span;
		void *s;

		if (sbase > max)
			return NULL;
		s = rcu_dereference(n->slots[off]);
		if (!s)
			continue;
		if (!n->shift) {
			if (s == WL_XA_ZERO || sbase < *index)
				continue;
			*index = sbase;
			return s;
		}
		{
			unsigned long from = *index > sbase ? *index : sbase;
			unsigned long save = from;
			void *e = wl_xa_find_in(s, sbase, &save, max);

			if (e) {
				*index = save;
				return e;
			}
		}
	}
	return NULL;
}

void *xa_find(struct xarray *xa, unsigned long *index, unsigned long max,
	      unsigned int filter)
{
	struct wl_xa_node *n;
	void *e = NULL;

	(void)filter;
	if (*index > max)
		return NULL;
	rcu_read_lock();
	n = rcu_dereference(xa->xa_head);
	if (n)
		e = wl_xa_find_in(n, 0, index, max);
	rcu_read_unlock();
	return e;
}

void *xa_find_after(struct xarray *xa, unsigned long *index,
		    unsigned long max, unsigned int filter)
{
	unsigned long next = *index + 1;
	void *e;

	if (*index == ULONG_MAX || next > max)
		return NULL;
	e = xa_find(xa, &next, max, filter);
	if (e)
		*index = next;
	return e;
}

/* ---- updates (xa_lock held) ---- */

/* Propagate the full bit of `n' (set or clear) to its ancestors. */
static void wl_xa_update_full(struct wl_xa_node *n)
{
	while (n->parent) {
		struct wl_xa_node *p = n->parent;
		unsigned long bit = 1UL << n->offset;
		bool full = n->full == ~0UL;

		if (!!(p->full & bit) == full)
			break;
		if (full)
			p->full |= bit;
		else
			p->full &= ~bit;
		n = p;
	}
}

/* Free the empty nodes from `n' upward, then shrink the root. */
static void wl_xa_prune(struct xarray *xa, struct wl_xa_node *n)
{
	struct wl_xa_node *head;

	while (n && n->count == 0) {
		struct wl_xa_node *p = n->parent;

		if (p) {
			RCU_INIT_POINTER(p->slots[n->offset], NULL);
			p->count--;
			p->full &= ~(1UL << n->offset);
		} else {
			RCU_INIT_POINTER(xa->xa_head, NULL);
		}
		wl_xa_node_free(n);
		n = p;
	}
	if (n)
		wl_xa_update_full(n);
	/* A root whose only child is slot 0 is not needed. */
	head = rcu_dereference_protected(xa->xa_head, 1);
	while (head && head->shift && head->count == 1 && head->slots[0]) {
		struct wl_xa_node *child = head->slots[0];

		child->parent = NULL;
		child->offset = 0;
		rcu_assign_pointer(xa->xa_head, child);
		wl_xa_node_free(head);
		head = child;
	}
}

/* The leaf holding `index', made (with its path) when `create'.  NULL
 * when absent / out of memory (-ENOMEM in *err). */
static struct wl_xa_node *wl_xa_leaf(struct xarray *xa, unsigned long index,
				     bool create, gfp_t gfp, int *err)
{
	struct wl_xa_node *n = rcu_dereference_protected(xa->xa_head, 1);

	*err = 0;
	if (!n) {
		if (!create)
			return NULL;
		n = wl_xa_node_alloc(0, gfp);
		if (!n)
			goto nomem;
		rcu_assign_pointer(xa->xa_head, n);
	}
	while (index > wl_xa_node_max(n)) {
		struct wl_xa_node *top;

		if (!create)
			return NULL;
		if (n->shift + XA_CHUNK_SHIFT >= BITS_PER_LONG)
			break;
		top = wl_xa_node_alloc(n->shift + XA_CHUNK_SHIFT, gfp);
		if (!top)
			goto nomem;
		RCU_INIT_POINTER(top->slots[0], n);
		top->count = 1;
		top->full = n->full == ~0UL ? 1UL : 0;
		n->parent = top;
		n->offset = 0;
		rcu_assign_pointer(xa->xa_head, top);
		n = top;
	}
	while (n->shift) {
		unsigned int off = (index >> n->shift) & (XA_CHUNK_SIZE - 1);
		struct wl_xa_node *c = n->slots[off];

		if (!c) {
			if (!create)
				return NULL;
			c = wl_xa_node_alloc(n->shift - XA_CHUNK_SHIFT, gfp);
			if (!c) {
				wl_xa_prune(xa, n);
				goto nomem;
			}
			c->parent = n;
			c->offset = (u8)off;
			rcu_assign_pointer(n->slots[off], c);
			n->count++;
		}
		n = c;
	}
	return n;
nomem:
	*err = -ENOMEM;
	return NULL;
}

static void *wl_xa_store_locked(struct xarray *xa, unsigned long index,
				void *entry, gfp_t gfp)
{
	struct wl_xa_node *leaf;
	unsigned int off = index & (XA_CHUNK_SIZE - 1);
	void *old;
	int err;

	if (!entry) {
		leaf = wl_xa_leaf(xa, index, 0, gfp, &err);
		if (!leaf || !leaf->slots[off])
			return NULL;
		old = leaf->slots[off];
		RCU_INIT_POINTER(leaf->slots[off], NULL);
		leaf->count--;
		leaf->full &= ~(1UL << off);
		wl_xa_update_full(leaf);
		wl_xa_prune(xa, leaf);
		return old;
	}
	leaf = wl_xa_leaf(xa, index, 1, gfp, &err);
	if (!leaf)
		return xa_mk_err(err ? err : -ENOMEM);
	old = leaf->slots[off];
	rcu_assign_pointer(leaf->slots[off], entry);
	if (!old) {
		leaf->count++;
		leaf->full |= 1UL << off;
		wl_xa_update_full(leaf);
	}
	return old;
}

void *__xa_store(struct xarray *xa, unsigned long index, void *entry,
		 gfp_t gfp)
{
	void *old;

	if (WARN_ON_ONCE(xa_is_err(entry) ||
			 ((unsigned long)entry & 3) == 2))
		return xa_mk_err(-EINVAL);
	old = wl_xa_store_locked(xa, index, entry, gfp);
	return xa_is_err(old) ? old : wl_xa_visible(old);
}

void *xa_store(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp)
{
	unsigned long flags = 0;
	void *old;

	wl_xa_lock(xa, &flags);
	old = __xa_store(xa, index, entry, gfp);
	wl_xa_unlock(xa, flags);
	return old;
}

void *__xa_erase(struct xarray *xa, unsigned long index)
{
	return wl_xa_visible(wl_xa_store_locked(xa, index, NULL, 0));
}

void *xa_erase(struct xarray *xa, unsigned long index)
{
	unsigned long flags = 0;
	void *old;

	wl_xa_lock(xa, &flags);
	old = __xa_erase(xa, index);
	wl_xa_unlock(xa, flags);
	return old;
}

int __xa_insert(struct xarray *xa, unsigned long index, void *entry,
		gfp_t gfp)
{
	void *old;

	rcu_read_lock();
	old = wl_xa_load_rcu(xa, index);
	rcu_read_unlock();
	if (old)
		return -EBUSY;
	old = wl_xa_store_locked(xa, index, entry ? entry : WL_XA_ZERO, gfp);
	return xa_is_err(old) ? xa_err(old) : 0;
}

int xa_insert(struct xarray *xa, unsigned long index, void *entry, gfp_t gfp)
{
	unsigned long flags = 0;
	int rc;

	wl_xa_lock(xa, &flags);
	rc = __xa_insert(xa, index, entry, gfp);
	wl_xa_unlock(xa, flags);
	return rc;
}

void *xa_cmpxchg(struct xarray *xa, unsigned long index, void *old,
		 void *entry, gfp_t gfp)
{
	unsigned long flags = 0;
	void *cur;

	wl_xa_lock(xa, &flags);
	rcu_read_lock();
	cur = wl_xa_visible(wl_xa_load_rcu(xa, index));
	rcu_read_unlock();
	if (cur == old) {
		void *r = wl_xa_store_locked(xa, index, entry, gfp);

		if (xa_is_err(r))
			cur = r;
	}
	wl_xa_unlock(xa, flags);
	return cur;
}

/* Lowest free index in [min, max] (xa_lock held): 0 with *out, or
 * -EBUSY. */
static int wl_xa_find_free(struct xarray *xa, unsigned long min,
			   unsigned long max, unsigned long *out)
{
	struct wl_xa_node *n = rcu_dereference_protected(xa->xa_head, 1);
	unsigned long base = 0;

	if (min > max)
		return -EBUSY;
	if (!n || min > wl_xa_node_max(n)) {
		*out = min;
		return 0;
	}
	for (;;) {
		unsigned long span = 1UL << n->shift;
		unsigned int off = min > base ?
					   (unsigned int)((min - base) >> n->shift) :
					   0;
		bool found = 0;

		for (; off < XA_CHUNK_SIZE; off++) {
			unsigned long sbase = base + off * span;
			struct wl_xa_node *c;

			if (sbase > max)
				return -EBUSY;
			c = n->slots[off];
			if (!c) {
				*out = sbase > min ? sbase : min;
				return *out <= max ? 0 : -EBUSY;
			}
			if (!n->shift)
				continue; /* leaf slot in use */
			if (n->full & (1UL << off))
				continue;
			/* Descend; the minimum applies inside. */
			if (min < sbase)
				min = sbase;
			base = sbase;
			n = c;
			found = 1;
			break;
		}
		if (found)
			continue;
		/* Nothing below `n' at or after `min': the next index past
		 * this subtree, if it is still in range. */
		{
			unsigned long end = base + wl_xa_node_max(n);
			struct wl_xa_node *p = n->parent;

			if (end == ULONG_MAX || end + 1 > max)
				return -EBUSY;
			if (!p) {
				*out = end + 1 > min ? end + 1 : min;
				return 0;
			}
			/* Retry from the root with the raised minimum. */
			min = end + 1;
			n = rcu_dereference_protected(xa->xa_head, 1);
			base = 0;
			if (min > wl_xa_node_max(n)) {
				*out = min;
				return 0;
			}
		}
	}
}

int __xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
	       gfp_t gfp)
{
	unsigned long idx, min = limit.min;
	void *old;
	int rc;

	if (WARN_ON_ONCE(!(xa->xa_flags & XA_FLAGS_TRACK_FREE)))
		return -EINVAL;
	if ((xa->xa_flags & XA_FLAGS_ZERO_BUSY) && min == 0)
		min = 1;
	rc = wl_xa_find_free(xa, min, limit.max, &idx);
	if (rc)
		return rc;
	old = wl_xa_store_locked(xa, idx, entry ? entry : WL_XA_ZERO, gfp);
	if (xa_is_err(old))
		return xa_err(old);
	WARN_ON_ONCE(old);
	*id = (u32)idx;
	return 0;
}

int xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
	     gfp_t gfp)
{
	unsigned long flags = 0;
	int rc;

	wl_xa_lock(xa, &flags);
	rc = __xa_alloc(xa, id, entry, limit, gfp);
	wl_xa_unlock(xa, flags);
	return rc;
}

int xa_alloc_cyclic(struct xarray *xa, u32 *id, void *entry,
		    struct xa_limit limit, u32 *next, gfp_t gfp)
{
	u32 min = limit.min;
	unsigned long flags = 0;
	int rc;

	wl_xa_lock(xa, &flags);
	if (*next > min)
		limit.min = *next;
	rc = __xa_alloc(xa, id, entry, limit, gfp);
	if (rc == -EBUSY && limit.min > min) {
		limit.min = min;
		rc = __xa_alloc(xa, id, entry, limit, gfp);
		if (!rc)
			rc = 1; /* wrapped */
	}
	if (rc >= 0)
		*next = *id + 1;
	wl_xa_unlock(xa, flags);
	return rc;
}

static void wl_xa_destroy_node(struct wl_xa_node *n)
{
	if (n->shift)
		for (unsigned int i = 0; i < XA_CHUNK_SIZE; i++)
			if (n->slots[i])
				wl_xa_destroy_node(n->slots[i]);
	wl_xa_node_free(n);
}

void xa_destroy(struct xarray *xa)
{
	unsigned long flags = 0;
	struct wl_xa_node *n;

	wl_xa_lock(xa, &flags);
	n = rcu_dereference_protected(xa->xa_head, 1);
	RCU_INIT_POINTER(xa->xa_head, NULL);
	wl_xa_unlock(xa, flags);
	if (n)
		wl_xa_destroy_node(n);
}

/* ==========================================================================
 * idr
 * ========================================================================== */

int idr_alloc(struct idr *idr, void *ptr, int start, int end, gfp_t gfp)
{
	unsigned long max = end > 0 ? (unsigned long)end - 1 : INT_MAX;
	u32 id;
	int rc;

	if (start < 0)
		return -EINVAL;
	if ((unsigned int)start < idr->idr_base)
		start = (int)idr->idr_base;
	if ((unsigned long)start > max)
		return -ENOSPC;
	rc = xa_alloc(&idr->idr_rt, &id, ptr,
		      XA_LIMIT((u32)start - idr->idr_base,
			       (u32)(max - idr->idr_base)),
		      gfp);
	if (rc == -EBUSY)
		return -ENOSPC;
	if (rc)
		return rc;
	return (int)(id + idr->idr_base);
}

int idr_alloc_cyclic(struct idr *idr, void *ptr, int start, int end,
		     gfp_t gfp)
{
	int id, from = (int)idr->idr_next;

	if (from < start)
		from = start;
	id = idr_alloc(idr, ptr, from, end, gfp);
	if (id == -ENOSPC && from > start)
		id = idr_alloc(idr, ptr, start, end, gfp);
	if (id >= 0)
		idr->idr_next = (unsigned int)id + 1;
	return id;
}

int idr_alloc_u32(struct idr *idr, void *ptr, u32 *nextid, unsigned long max,
		  gfp_t gfp)
{
	u32 id;
	int rc;

	if (*nextid < idr->idr_base)
		*nextid = idr->idr_base;
	if (max > UINT_MAX)
		max = UINT_MAX;
	rc = xa_alloc(&idr->idr_rt, &id, ptr,
		      XA_LIMIT(*nextid - idr->idr_base,
			       (u32)max - idr->idr_base),
		      gfp);
	if (rc == -EBUSY)
		return -ENOSPC;
	if (!rc)
		*nextid = id + idr->idr_base;
	return rc;
}

void *idr_find(const struct idr *idr, unsigned long id)
{
	if (id < idr->idr_base)
		return NULL;
	return xa_load((struct xarray *)&idr->idr_rt, id - idr->idr_base);
}

void *idr_remove(struct idr *idr, unsigned long id)
{
	if (id < idr->idr_base)
		return NULL;
	return xa_erase(&idr->idr_rt, id - idr->idr_base);
}

void *idr_replace(struct idr *idr, void *ptr, unsigned long id)
{
	unsigned long flags = 0;
	void *old;

	if (id < idr->idr_base)
		return ERR_PTR(-ENOENT);
	wl_xa_lock(&idr->idr_rt, &flags);
	rcu_read_lock();
	old = wl_xa_load_rcu(&idr->idr_rt, id - idr->idr_base);
	rcu_read_unlock();
	if (!old) {
		wl_xa_unlock(&idr->idr_rt, flags);
		return ERR_PTR(-ENOENT);
	}
	wl_xa_store_locked(&idr->idr_rt, id - idr->idr_base,
			   ptr ? ptr : WL_XA_ZERO, GFP_ATOMIC);
	wl_xa_unlock(&idr->idr_rt, flags);
	return wl_xa_visible(old);
}

void idr_destroy(struct idr *idr)
{
	xa_destroy(&idr->idr_rt);
}

void *idr_get_next_ul(struct idr *idr, unsigned long *nextid)
{
	unsigned long index = *nextid > idr->idr_base ?
				      *nextid - idr->idr_base :
				      0;
	void *e = xa_find(&idr->idr_rt, &index, ULONG_MAX, XA_PRESENT);

	if (e)
		*nextid = index + idr->idr_base;
	return e;
}

void *idr_get_next(struct idr *idr, int *nextid)
{
	unsigned long id = *nextid < 0 ? 0 : (unsigned long)*nextid;
	void *e = idr_get_next_ul(idr, &id);

	if (!e || id > INT_MAX)
		return NULL;
	*nextid = (int)id;
	return e;
}

int idr_for_each(const struct idr *idr,
		 int (*fn)(int id, void *p, void *data), void *data)
{
	unsigned long index = 0;
	void *e;

	xa_for_each((struct xarray *)&idr->idr_rt, index, e) {
		int rc;

		if (index + idr->idr_base > INT_MAX)
			break;
		rc = fn((int)(index + idr->idr_base), e, data);
		if (rc)
			return rc;
	}
	return 0;
}
