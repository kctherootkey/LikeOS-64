/* LikeOS wireless compat layer -- hash functions (jhash.h) and resizable
 * hash tables (rhashtable.h, subset).
 *
 * jhash is Bob Jenkins' lookup3 hash (public domain algorithm).
 *
 * The rhashtable here does not resize: the bucket count is fixed at init
 * from nelem_hint / min_size (64 .. 65536 buckets, a power of two), which
 * keeps chains short for the table sizes drivers use (peers, flows).
 * Lookups walk RCU-protected chains and may run in any context under
 * rcu_read_lock (the _fast forms take it themselves); inserts and removes
 * take the table's spinlock with bottom halves off.  Objects removed must
 * be freed after a grace period (kfree_rcu), as conventional.
 *
 * Portions Copyright (C) 2006 Bob Jenkins (lookup3, public domain)
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_RHASHTABLE_H
#define WL_RHASHTABLE_H

#include <wl/types.h>
#include <wl/bitops.h>
#include <wl/byteorder.h>
#include <wl/rcupdate.h>
#include <wl/slab.h>

/* ---- jhash ---- */
#define JHASH_INITVAL 0xdeadbeef
#define __jhash_mix(a, b, c)                                             \
	{                                                                \
		a -= c; a ^= rol32(c, 4); c += b;                        \
		b -= a; b ^= rol32(a, 6); a += c;                        \
		c -= b; c ^= rol32(b, 8); b += a;                        \
		a -= c; a ^= rol32(c, 16); c += b;                       \
		b -= a; b ^= rol32(a, 19); a += c;                       \
		c -= b; c ^= rol32(b, 4); b += a;                        \
	}
#define __jhash_final(a, b, c)                                           \
	{                                                                \
		c ^= b; c -= rol32(b, 14);                               \
		a ^= c; a -= rol32(c, 11);                               \
		b ^= a; b -= rol32(a, 25);                               \
		c ^= b; c -= rol32(b, 16);                               \
		a ^= c; a -= rol32(c, 4);                                \
		b ^= a; b -= rol32(a, 14);                               \
		c ^= b; c -= rol32(b, 24);                               \
	}
static inline u32 jhash(const void *key, u32 length, u32 initval)
{
	u32 a, b, c;
	const u8 *k = key;

	a = b = c = JHASH_INITVAL + length + initval;
	while (length > 12) {
		a += get_unaligned_le32(k);
		b += get_unaligned_le32(k + 4);
		c += get_unaligned_le32(k + 8);
		__jhash_mix(a, b, c);
		length -= 12;
		k += 12;
	}
	switch (length) {
	case 12: c += (u32)k[11] << 24; fallthrough;
	case 11: c += (u32)k[10] << 16; fallthrough;
	case 10: c += (u32)k[9] << 8; fallthrough;
	case 9: c += k[8]; fallthrough;
	case 8: b += (u32)k[7] << 24; fallthrough;
	case 7: b += (u32)k[6] << 16; fallthrough;
	case 6: b += (u32)k[5] << 8; fallthrough;
	case 5: b += k[4]; fallthrough;
	case 4: a += (u32)k[3] << 24; fallthrough;
	case 3: a += (u32)k[2] << 16; fallthrough;
	case 2: a += (u32)k[1] << 8; fallthrough;
	case 1:
		a += k[0];
		__jhash_final(a, b, c);
		break;
	case 0:
		break;
	}
	return c;
}
static inline u32 jhash2(const u32 *k, u32 length, u32 initval)
{
	u32 a, b, c;

	a = b = c = JHASH_INITVAL + (length << 2) + initval;
	while (length > 3) {
		a += k[0];
		b += k[1];
		c += k[2];
		__jhash_mix(a, b, c);
		length -= 3;
		k += 3;
	}
	switch (length) {
	case 3: c += k[2]; fallthrough;
	case 2: b += k[1]; fallthrough;
	case 1:
		a += k[0];
		__jhash_final(a, b, c);
		break;
	case 0:
		break;
	}
	return c;
}
static inline u32 __jhash_nwords(u32 a, u32 b, u32 c, u32 initval)
{
	a += initval;
	b += initval;
	c += initval;
	__jhash_final(a, b, c);
	return c;
}
static inline u32 jhash_3words(u32 a, u32 b, u32 c, u32 initval)
{
	return __jhash_nwords(a, b, c, initval + JHASH_INITVAL + (3 << 2));
}
static inline u32 jhash_2words(u32 a, u32 b, u32 initval)
{
	return __jhash_nwords(a, b, 0, initval + JHASH_INITVAL + (2 << 2));
}
static inline u32 jhash_1word(u32 a, u32 initval)
{
	return __jhash_nwords(a, 0, 0, initval + JHASH_INITVAL + (1 << 2));
}

/* ---- rhashtable ---- */
struct rhash_head {
	struct rhash_head __rcu *next;
};
struct rhlist_head {
	struct rhash_head rhead;
	struct rhlist_head __rcu *next;
};
struct rhashtable_compare_arg {
	struct rhashtable *ht;
	const void *key;
};
typedef u32 (*rht_hashfn_t)(const void *data, u32 len, u32 seed);
typedef u32 (*rht_obj_hashfn_t)(const void *data, u32 len, u32 seed);
typedef int (*rht_obj_cmpfn_t)(struct rhashtable_compare_arg *arg,
			       const void *obj);
struct rhashtable_params {
	u16 nelem_hint;
	u16 key_len;
	u16 key_offset;
	u16 head_offset;
	unsigned int max_size;
	u16 min_size;
	bool automatic_shrinking;
	rht_hashfn_t hashfn;
	rht_obj_hashfn_t obj_hashfn;
	rht_obj_cmpfn_t obj_cmpfn;
};
struct rhashtable {
	struct rhash_head __rcu **buckets;
	unsigned int nbuckets; /* a power of two */
	u32 seed;
	struct rhashtable_params p;
	atomic_t nelems;
	spinlock_t lock;
};
struct rhltable {
	struct rhashtable ht;
};
struct rhashtable_iter {
	struct rhashtable *ht;
	unsigned int bucket;
	struct rhash_head *p;
	unsigned int skip;
	bool end_of_table;
};

int rhashtable_init(struct rhashtable *ht,
		    const struct rhashtable_params *params);
void rhashtable_destroy(struct rhashtable *ht);
void rhashtable_free_and_destroy(struct rhashtable *ht,
				 void (*free_fn)(void *ptr, void *arg),
				 void *arg);
/* With rcu_read_lock held: the object with `key', or NULL. */
void *wl_rht_lookup(struct rhashtable *ht, const void *key);
/* Insert `obj' (its rhash_head): 0, or -EEXIST when `unique' and its key
 * is present (then *existing is that object). */
int wl_rht_insert(struct rhashtable *ht, struct rhash_head *obj, bool unique,
		  void **existing);
int wl_rht_remove(struct rhashtable *ht, struct rhash_head *obj);
static inline void *rhashtable_lookup(struct rhashtable *ht, const void *key,
				      const struct rhashtable_params params)
{
	(void)params;
	return wl_rht_lookup(ht, key);
}
static inline void *rhashtable_lookup_fast(struct rhashtable *ht,
					   const void *key,
					   const struct rhashtable_params params)
{
	void *obj;

	(void)params;
	rcu_read_lock();
	obj = wl_rht_lookup(ht, key);
	rcu_read_unlock();
	return obj;
}
static inline int rhashtable_insert_fast(struct rhashtable *ht,
					 struct rhash_head *obj,
					 const struct rhashtable_params params)
{
	(void)params;
	return wl_rht_insert(ht, obj, 0, NULL);
}
static inline int rhashtable_lookup_insert_fast(struct rhashtable *ht,
						struct rhash_head *obj,
						const struct rhashtable_params params)
{
	(void)params;
	return wl_rht_insert(ht, obj, 1, NULL);
}
/* NULL when inserted, the existing object when the key is present. */
static inline void *rhashtable_lookup_get_insert_fast(struct rhashtable *ht,
						      struct rhash_head *obj,
						      const struct rhashtable_params params)
{
	void *old = NULL;
	int rc;

	(void)params;
	rc = wl_rht_insert(ht, obj, 1, &old);
	if (rc == -EEXIST)
		return old;
	return rc ? ERR_PTR(rc) : NULL;
}
#define rhashtable_lookup_insert_key(ht, key, obj, params)               \
	rhashtable_lookup_insert_fast((ht), (obj), (params))
#define rhashtable_lookup_get_insert_key(ht, key, obj, params)           \
	rhashtable_lookup_get_insert_fast((ht), (obj), (params))
static inline int rhashtable_remove_fast(struct rhashtable *ht,
					 struct rhash_head *obj,
					 const struct rhashtable_params params)
{
	(void)params;
	return wl_rht_remove(ht, obj);
}
static inline int rhashtable_replace_fast(struct rhashtable *ht,
					  struct rhash_head *old,
					  struct rhash_head *new,
					  const struct rhashtable_params params)
{
	int rc;

	(void)params;
	rc = wl_rht_remove(ht, old);
	if (rc)
		return rc;
	return wl_rht_insert(ht, new, 0, NULL);
}
#define rht_obj(ht, he) ((void *)(he) - (ht)->p.head_offset)
#define rhashtable_walk_enter(table_, iter_)                             \
	do {                                                             \
		(iter_)->ht = (table_);                                  \
		(iter_)->bucket = 0;                                     \
		(iter_)->p = NULL;                                       \
		(iter_)->skip = 0;                                       \
		(iter_)->end_of_table = 0;                               \
	} while (0)
#define rhashtable_walk_exit(iter) do { (void)(iter); } while (0)
/* (Re)entering a walk restarts the current bucket: an object held from
 * before walk_stop may be gone. */
#define rhashtable_walk_start(iter)                                      \
	do {                                                             \
		rcu_read_lock();                                         \
		(iter)->p = NULL;                                        \
	} while (0)
#define rhashtable_walk_start_check(iter) ({ rhashtable_walk_start(iter); 0; })
#define rhashtable_walk_stop(iter) rcu_read_unlock()
/* The next object (call between walk_start and walk_stop), NULL at the
 * end.  Objects inserted or removed during a walk may be missed or seen
 * twice, as conventional. */
void *rhashtable_walk_next(struct rhashtable_iter *iter);
#define rhashtable_walk_peek(iter) rhashtable_walk_next(iter)
static inline int rhltable_init(struct rhltable *hlt,
				const struct rhashtable_params *params)
{
	return rhashtable_init(&hlt->ht, params);
}
#define rhltable_destroy(hlt) rhashtable_destroy(&(hlt)->ht)

#endif /* WL_RHASHTABLE_H */
