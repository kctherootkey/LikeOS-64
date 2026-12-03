/* LikeOS wireless compat layer -- atomics, barriers, use counters
 * (atomic.h, barrier/compiler.h, refcount.h, kref.h).
 *
 * Semantics follow the conventional memory model on x86: plain
 * atomic_read/set are single loads and stores; every read-modify-write
 * (atomic_inc, set_bit as much as atomic_inc_return, cmpxchg, xchg ...)
 * is a locked instruction and a full barrier, for the compiler as well:
 * the drivers were proven on that (a plain store before set_bit() is
 * seen first).  The compiler's __atomic builtins provide both; a
 * sequentially consistent read-modify-write compiles to the same locked
 * instruction as a relaxed one.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_ATOMIC_H
#define WL_ATOMIC_H

#include <wl/types.h>

/* ---- barriers (io.h has mb/rmb/wmb, smp_*, dma_*, READ_ONCE) ---- */
#ifndef barrier
#define barrier() __asm__ volatile("" ::: "memory")
#endif
#define smp_store_release(p, v)                                          \
	__atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define smp_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define smp_store_mb(var, value)                                         \
	do {                                                             \
		WRITE_ONCE(var, value);                                  \
		smp_mb();                                                \
	} while (0)
#define smp_acquire__after_ctrl_dep() barrier()
#define smp_read_barrier_depends() barrier()
#define virt_mb() smp_mb()
#define virt_wmb() smp_wmb()
#define virt_rmb() smp_rmb()
#define data_race(expr) (expr)
#define ASSERT_EXCLUSIVE_WRITER(var) ((void)0)
#define cpu_relax() __asm__ volatile("pause" ::: "memory")

#define xchg(ptr, v) __atomic_exchange_n((ptr), (v), __ATOMIC_SEQ_CST)
#define cmpxchg(ptr, old, new)                                           \
	({                                                               \
		__auto_type __cx_old = (old);                            \
		__atomic_compare_exchange_n((ptr), &__cx_old, (new), 0,  \
					    __ATOMIC_SEQ_CST,            \
					    __ATOMIC_SEQ_CST);           \
		__cx_old;                                                \
	})
#define cmpxchg_relaxed(ptr, old, new) cmpxchg(ptr, old, new)
#define cmpxchg64(ptr, old, new) cmpxchg(ptr, old, new)
#define try_cmpxchg(ptr, oldp, new)                                      \
	__atomic_compare_exchange_n((ptr), (oldp), (new), 0,             \
				    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

/* ---- atomic_t (the types are in wl/types.h, as conventionally) ---- */

#define ATOMIC_INIT(i) { (i) }
#define ATOMIC64_INIT(i) { (i) }
#define ATOMIC_LONG_INIT(i) { (i) }

#define __WL_ATOMIC_OPS(pfx, T, V)                                       \
	static inline V pfx##_read(const T *v)                           \
	{                                                                \
		return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);   \
	}                                                                \
	static inline V pfx##_read_acquire(const T *v)                   \
	{                                                                \
		return __atomic_load_n(&v->counter, __ATOMIC_ACQUIRE);   \
	}                                                                \
	static inline void pfx##_set(T *v, V i)                          \
	{                                                                \
		__atomic_store_n(&v->counter, i, __ATOMIC_RELAXED);      \
	}                                                                \
	static inline void pfx##_set_release(T *v, V i)                  \
	{                                                                \
		__atomic_store_n(&v->counter, i, __ATOMIC_RELEASE);      \
	}                                                                \
	static inline void pfx##_add(V i, T *v)                          \
	{                                                                \
		__atomic_fetch_add(&v->counter, i, __ATOMIC_SEQ_CST);    \
	}                                                                \
	static inline void pfx##_sub(V i, T *v)                          \
	{                                                                \
		__atomic_fetch_sub(&v->counter, i, __ATOMIC_SEQ_CST);    \
	}                                                                \
	static inline void pfx##_inc(T *v)                               \
	{                                                                \
		pfx##_add(1, v);                                         \
	}                                                                \
	static inline void pfx##_dec(T *v)                               \
	{                                                                \
		pfx##_sub(1, v);                                         \
	}                                                                \
	static inline void pfx##_and(V i, T *v)                          \
	{                                                                \
		__atomic_fetch_and(&v->counter, i, __ATOMIC_SEQ_CST);    \
	}                                                                \
	static inline void pfx##_or(V i, T *v)                           \
	{                                                                \
		__atomic_fetch_or(&v->counter, i, __ATOMIC_SEQ_CST);     \
	}                                                                \
	static inline void pfx##_xor(V i, T *v)                          \
	{                                                                \
		__atomic_fetch_xor(&v->counter, i, __ATOMIC_SEQ_CST);    \
	}                                                                \
	static inline void pfx##_andnot(V i, T *v)                       \
	{                                                                \
		__atomic_fetch_and(&v->counter, ~i, __ATOMIC_SEQ_CST);   \
	}                                                                \
	static inline V pfx##_add_return(V i, T *v)                      \
	{                                                                \
		return __atomic_add_fetch(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_sub_return(V i, T *v)                      \
	{                                                                \
		return __atomic_sub_fetch(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_fetch_add(V i, T *v)                       \
	{                                                                \
		return __atomic_fetch_add(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_fetch_sub(V i, T *v)                       \
	{                                                                \
		return __atomic_fetch_sub(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_fetch_or(V i, T *v)                        \
	{                                                                \
		return __atomic_fetch_or(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_fetch_and(V i, T *v)                       \
	{                                                                \
		return __atomic_fetch_and(&v->counter, i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_fetch_andnot(V i, T *v)                    \
	{                                                                \
		return __atomic_fetch_and(&v->counter, ~i, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_inc_return(T *v)                           \
	{                                                                \
		return pfx##_add_return(1, v);                           \
	}                                                                \
	static inline V pfx##_dec_return(T *v)                           \
	{                                                                \
		return pfx##_sub_return(1, v);                           \
	}                                                                \
	static inline V pfx##_fetch_inc(T *v)                            \
	{                                                                \
		return pfx##_fetch_add(1, v);                            \
	}                                                                \
	static inline V pfx##_fetch_dec(T *v)                            \
	{                                                                \
		return pfx##_fetch_sub(1, v);                            \
	}                                                                \
	static inline bool pfx##_dec_and_test(T *v)                      \
	{                                                                \
		return pfx##_sub_return(1, v) == 0;                      \
	}                                                                \
	static inline bool pfx##_inc_and_test(T *v)                      \
	{                                                                \
		return pfx##_add_return(1, v) == 0;                      \
	}                                                                \
	static inline bool pfx##_sub_and_test(V i, T *v)                 \
	{                                                                \
		return pfx##_sub_return(i, v) == 0;                      \
	}                                                                \
	static inline bool pfx##_add_negative(V i, T *v)                 \
	{                                                                \
		return pfx##_add_return(i, v) < 0;                       \
	}                                                                \
	static inline V pfx##_xchg(T *v, V n)                            \
	{                                                                \
		return __atomic_exchange_n(&v->counter, n, __ATOMIC_SEQ_CST); \
	}                                                                \
	static inline V pfx##_cmpxchg(T *v, V old, V n)                  \
	{                                                                \
		__atomic_compare_exchange_n(&v->counter, &old, n, 0,     \
					    __ATOMIC_SEQ_CST,            \
					    __ATOMIC_SEQ_CST);           \
		return old;                                              \
	}                                                                \
	static inline bool pfx##_try_cmpxchg(T *v, V *old, V n)          \
	{                                                                \
		return __atomic_compare_exchange_n(&v->counter, old, n, 0, \
						   __ATOMIC_SEQ_CST,     \
						   __ATOMIC_SEQ_CST);    \
	}                                                                \
	/* Add `a' unless the value is `u'; true when added. */          \
	static inline bool pfx##_add_unless(T *v, V a, V u)              \
	{                                                                \
		V c = pfx##_read(v);                                     \
		do {                                                     \
			if (c == u)                                      \
				return 0;                                \
		} while (!pfx##_try_cmpxchg(v, &c, c + a));              \
		return 1;                                                \
	}                                                                \
	static inline V pfx##_fetch_add_unless(T *v, V a, V u)           \
	{                                                                \
		V c = pfx##_read(v);                                     \
		do {                                                     \
			if (c == u)                                      \
				break;                                   \
		} while (!pfx##_try_cmpxchg(v, &c, c + a));              \
		return c;                                                \
	}                                                                \
	static inline bool pfx##_inc_not_zero(T *v)                      \
	{                                                                \
		return pfx##_add_unless(v, 1, 0);                        \
	}                                                                \
	static inline V pfx##_dec_if_positive(T *v)                      \
	{                                                                \
		V c = pfx##_read(v), d;                                  \
		do {                                                     \
			d = c - 1;                                       \
			if (d < 0)                                       \
				break;                                   \
		} while (!pfx##_try_cmpxchg(v, &c, d));                  \
		return d;                                                \
	}

__WL_ATOMIC_OPS(atomic, atomic_t, int)
__WL_ATOMIC_OPS(atomic64, atomic64_t, s64)
__WL_ATOMIC_OPS(atomic_long, atomic_long_t, s64)
#undef __WL_ATOMIC_OPS

#define atomic_inc_return_relaxed atomic_inc_return
#define atomic_dec_return_relaxed atomic_dec_return
#define atomic_cond_read_acquire(v, c)                                   \
	({                                                               \
		int VAL;                                                 \
		for (;;) {                                               \
			VAL = atomic_read_acquire(v);                    \
			if (c)                                           \
				break;                                   \
			cpu_relax();                                     \
		}                                                        \
		VAL;                                                     \
	})

/* ---- refcount (refcount_t itself, set/read/inc/dec_and_test, is in
 * bug.h) ---- */
static inline void refcount_add(int i, refcount_t *r)
{
	int old = __atomic_fetch_add(&r->counter, i, __ATOMIC_RELAXED);

	WARN_ON_ONCE(old <= 0 || old + i < old);
}
static inline bool refcount_add_not_zero(int i, refcount_t *r)
{
	int c = __atomic_load_n(&r->counter, __ATOMIC_RELAXED);

	do {
		if (c <= 0)
			return 0;
	} while (!__atomic_compare_exchange_n(&r->counter, &c, c + i, 0,
					      __ATOMIC_ACQUIRE,
					      __ATOMIC_RELAXED));
	return 1;
}
static inline void refcount_dec(refcount_t *r)
{
	int n = __atomic_sub_fetch(&r->counter, 1, __ATOMIC_RELEASE);

	WARN_ON_ONCE(n <= 0);
}
static inline bool refcount_sub_and_test(int i, refcount_t *r)
{
	int n = __atomic_sub_fetch(&r->counter, i, __ATOMIC_ACQ_REL);

	WARN_ON_ONCE(n < 0);
	return n == 0;
}
static inline bool refcount_dec_not_one(refcount_t *r)
{
	int c = __atomic_load_n(&r->counter, __ATOMIC_RELAXED);

	do {
		if (c <= 1)
			return 0;
	} while (!__atomic_compare_exchange_n(&r->counter, &c, c - 1, 0,
					      __ATOMIC_RELEASE,
					      __ATOMIC_RELAXED));
	return 1;
}
static inline bool refcount_dec_if_one(refcount_t *r)
{
	int one = 1;

	return __atomic_compare_exchange_n(&r->counter, &one, 0, 0,
					   __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* ---- kref ---- */
struct kref {
	refcount_t refcount;
};
#define KREF_INIT(n) { .refcount = REFCOUNT_INIT(n) }
static inline void kref_init(struct kref *k)
{
	refcount_set(&k->refcount, 1);
}
static inline unsigned int kref_read(const struct kref *k)
{
	return (unsigned int)refcount_read(&k->refcount);
}
static inline void kref_get(struct kref *k)
{
	refcount_inc(&k->refcount);
}
static inline bool kref_get_unless_zero(struct kref *k)
{
	return refcount_inc_not_zero(&k->refcount);
}
static inline int kref_put(struct kref *k, void (*release)(struct kref *k))
{
	if (refcount_dec_and_test(&k->refcount)) {
		release(k);
		return 1;
	}
	return 0;
}

#endif /* WL_ATOMIC_H */
