/* LikeOS wireless compat layer -- fixed-size RCU hash tables with the
 * rhashtable interface (see wl/rhashtable.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

#define WL_RHT_MIN 64u
#define WL_RHT_MAX 65536u

static u32 wl_rht_hash_key(const struct rhashtable *ht, const void *key)
{
	if (ht->p.hashfn)
		return ht->p.hashfn(key, ht->p.key_len, ht->seed);
	/* By the key length only: the key a lookup passes (on the stack)
	 * and the one inside the object may be aligned differently, and
	 * both must hash alike. */
	if (!(ht->p.key_len & 3))
		return jhash2(key, ht->p.key_len / 4, ht->seed);
	return jhash(key, ht->p.key_len, ht->seed);
}

static const void *wl_rht_obj_key(const struct rhashtable *ht,
				  const void *obj)
{
	return (const u8 *)obj + ht->p.key_offset;
}

static u32 wl_rht_hash_obj(const struct rhashtable *ht, const void *obj)
{
	if (ht->p.obj_hashfn)
		return ht->p.obj_hashfn(obj, ht->p.key_len, ht->seed);
	return wl_rht_hash_key(ht, wl_rht_obj_key(ht, obj));
}

static bool wl_rht_match(struct rhashtable *ht, const void *key,
			 const void *obj)
{
	if (ht->p.obj_cmpfn) {
		struct rhashtable_compare_arg arg = { .ht = ht, .key = key };

		return ht->p.obj_cmpfn(&arg, obj) == 0;
	}
	return kmemcmp(wl_rht_obj_key(ht, obj), key, ht->p.key_len) == 0;
}

static void *wl_rht_obj(const struct rhashtable *ht,
			const struct rhash_head *he)
{
	return (u8 *)he - ht->p.head_offset;
}

int rhashtable_init(struct rhashtable *ht,
		    const struct rhashtable_params *params)
{
	unsigned int n = WL_RHT_MIN, want;

	if (!params || (!params->key_len && !params->obj_hashfn))
		return -EINVAL;
	if (params->obj_hashfn && !params->obj_cmpfn)
		return -EINVAL;
	kmemset(ht, 0, sizeof(*ht));
	ht->p = *params;
	want = max_t(unsigned int, params->min_size,
		     params->nelem_hint ? params->nelem_hint * 4u / 3u : 0);
	while (n < want && n < WL_RHT_MAX)
		n <<= 1;
	if (params->max_size && n > params->max_size)
		n = max_t(unsigned int, WL_RHT_MIN,
			  (unsigned int)rounddown_pow_of_two(params->max_size));
	ht->buckets = wl_kmalloc(n * sizeof(*ht->buckets),
				 GFP_KERNEL | __GFP_ZERO);
	if (!ht->buckets)
		return -ENOMEM;
	ht->nbuckets = n;
	ht->seed = get_random_u32();
	atomic_set(&ht->nelems, 0);
	spinlock_init(&ht->lock, "rhashtable");
	return 0;
}

void *wl_rht_lookup(struct rhashtable *ht, const void *key)
{
	u32 b = wl_rht_hash_key(ht, key) & (ht->nbuckets - 1);
	struct rhash_head *he;

	for (he = rcu_dereference(ht->buckets[b]); he;
	     he = rcu_dereference(he->next)) {
		void *obj = wl_rht_obj(ht, he);

		if (wl_rht_match(ht, key, obj))
			return obj;
	}
	return NULL;
}

int wl_rht_insert(struct rhashtable *ht, struct rhash_head *obj, bool unique,
		  void **existing)
{
	void *o = wl_rht_obj(ht, obj);
	u32 b = wl_rht_hash_obj(ht, o) & (ht->nbuckets - 1);
	const void *key = wl_rht_obj_key(ht, o);

	spin_lock_bh(&ht->lock);
	if (unique) {
		for (struct rhash_head *he = ht->buckets[b]; he; he = he->next) {
			void *other = wl_rht_obj(ht, he);

			if (wl_rht_match(ht, key, other)) {
				spin_unlock_bh(&ht->lock);
				if (existing)
					*existing = other;
				return -EEXIST;
			}
		}
	}
	obj->next = ht->buckets[b];
	rcu_assign_pointer(ht->buckets[b], obj);
	atomic_inc(&ht->nelems);
	spin_unlock_bh(&ht->lock);
	return 0;
}

int wl_rht_remove(struct rhashtable *ht, struct rhash_head *obj)
{
	void *o = wl_rht_obj(ht, obj);
	u32 b = wl_rht_hash_obj(ht, o) & (ht->nbuckets - 1);
	struct rhash_head __rcu **pp;
	int rc = -ENOENT;

	spin_lock_bh(&ht->lock);
	for (pp = &ht->buckets[b]; *pp; pp = &(*pp)->next) {
		if (*pp == obj) {
			/* Readers on `obj' still see its next pointer. */
			rcu_assign_pointer(*pp, obj->next);
			atomic_dec(&ht->nelems);
			rc = 0;
			break;
		}
	}
	spin_unlock_bh(&ht->lock);
	return rc;
}

void rhashtable_free_and_destroy(struct rhashtable *ht,
				 void (*free_fn)(void *ptr, void *arg),
				 void *arg)
{
	if (!ht->buckets)
		return;
	might_sleep();
	if (free_fn) {
		for (unsigned int b = 0; b < ht->nbuckets; b++) {
			struct rhash_head *he = ht->buckets[b];

			while (he) {
				struct rhash_head *next = he->next;

				free_fn(wl_rht_obj(ht, he), arg);
				he = next;
			}
			ht->buckets[b] = NULL;
		}
	}
	/* Lookups may still be walking the bucket array. */
	synchronize_rcu();
	wl_kfree(ht->buckets);
	ht->buckets = NULL;
	ht->nbuckets = 0;
}

void rhashtable_destroy(struct rhashtable *ht)
{
	rhashtable_free_and_destroy(ht, NULL, NULL);
}

void *rhashtable_walk_next(struct rhashtable_iter *iter)
{
	struct rhashtable *ht = iter->ht;

	if (iter->end_of_table)
		return NULL;
	if (iter->p) {
		iter->p = rcu_dereference(iter->p->next);
		if (iter->p)
			return wl_rht_obj(ht, iter->p);
		iter->bucket++;
	}
	for (; iter->bucket < ht->nbuckets; iter->bucket++) {
		iter->p = rcu_dereference(ht->buckets[iter->bucket]);
		if (iter->p)
			return wl_rht_obj(ht, iter->p);
	}
	iter->end_of_table = 1;
	return NULL;
}
