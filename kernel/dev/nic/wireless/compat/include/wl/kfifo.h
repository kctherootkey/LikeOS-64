/* LikeOS wireless compat layer -- typed first-in first-out rings
 * (kfifo.h), the subset drivers use: a ring of fixed-size elements in a
 * buffer the driver supplies (DECLARE_KFIFO_PTR + kfifo_init) or inside
 * the structure (DECLARE_KFIFO + INIT_KFIFO), one element at a time.
 *
 * One producer and one consumer may run at the same time without a lock
 * (the conventional guarantee): the producer only writes `in', the
 * consumer only writes `out', and the element is published by a write
 * barrier before `in' moves (read barrier on the consumer side).  More
 * producers or consumers need the caller's lock.
 *
 * The capacity is the buffer size in elements rounded DOWN to a power of
 * two; a buffer smaller than two elements gives an unusable fifo
 * (-EINVAL from kfifo_init, every put fails).  kfifo_alloc/kfifo_free
 * manage a kmalloc'd buffer (size rounded UP to a power of two).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_KFIFO_H
#define WL_KFIFO_H

#include <wl/compat.h>

struct __kfifo {
	unsigned int in;
	unsigned int out;
	unsigned int mask; /* elements - 1 */
	unsigned int esize;
	void *data;
};

#define __WL_KFIFO_TYPE(type)                                            \
	union {                                                          \
		struct __kfifo kfifo;                                    \
		type *type_ptr;                                          \
		const type *const_type_ptr;                              \
	}
#define DECLARE_KFIFO_PTR(fifo, type) __WL_KFIFO_TYPE(type) fifo
#define DECLARE_KFIFO(fifo, type, size)                                  \
	struct {                                                         \
		__WL_KFIFO_TYPE(type);                                   \
		type buf[((size) < 2 || ((size) & ((size) - 1))) ? -1 : (size)]; \
	} fifo
#define INIT_KFIFO(fifo)                                                 \
	__wl_kfifo_init(&(fifo).kfifo, (fifo).buf, sizeof((fifo).buf),   \
			sizeof((fifo).buf[0]))

static inline int __wl_kfifo_init(struct __kfifo *f, void *buffer,
				  unsigned int size, unsigned int esize)
{
	unsigned int n = esize ? size / esize : 0;

	f->in = 0;
	f->out = 0;
	f->esize = esize;
	f->data = buffer;
	if (n < 2) {
		f->mask = 0;
		f->data = NULL;
		return -EINVAL;
	}
	n = 1U << (31 - __builtin_clz(n)); /* round down to a power of 2 */
	f->mask = n - 1;
	return 0;
}

static inline unsigned int __wl_kfifo_len(const struct __kfifo *f)
{
	return READ_ONCE(f->in) - READ_ONCE(f->out);
}

static inline unsigned int __wl_kfifo_put(struct __kfifo *f, const void *e)
{
	unsigned int in = f->in;

	if (!f->data || in - READ_ONCE(f->out) > f->mask)
		return 0;
	memcpy((u8 *)f->data + (size_t)(in & f->mask) * f->esize, e,
	       f->esize);
	smp_wmb();
	WRITE_ONCE(f->in, in + 1);
	return 1;
}

static inline unsigned int __wl_kfifo_get(struct __kfifo *f, void *e)
{
	unsigned int out = f->out;

	if (!f->data || READ_ONCE(f->in) == out)
		return 0;
	smp_rmb();
	memcpy(e, (const u8 *)f->data + (size_t)(out & f->mask) * f->esize,
	       f->esize);
	smp_mb();
	WRITE_ONCE(f->out, out + 1);
	return 1;
}

static inline unsigned int __wl_kfifo_peek(const struct __kfifo *f, void *e)
{
	unsigned int out = f->out;

	if (!f->data || READ_ONCE(f->in) == out)
		return 0;
	smp_rmb();
	memcpy(e, (const u8 *)f->data + (size_t)(out & f->mask) * f->esize,
	       f->esize);
	return 1;
}

#define kfifo_init(fifo, buffer, size)                                   \
	__wl_kfifo_init(&(fifo)->kfifo, (buffer), (size),                \
			sizeof(*(fifo)->type_ptr))
/* A ring of `size' elements rounded UP to a power of two (at least 2),
 * allocated with kmalloc; 0, -EINVAL (size < 2) or -ENOMEM. */
static inline int __wl_kfifo_alloc(struct __kfifo *f, unsigned int size,
				   unsigned int esize, gfp_t gfp)
{
	unsigned int n;
	void *buf;

	f->in = 0;
	f->out = 0;
	f->esize = esize;
	f->mask = 0;
	f->data = NULL;
	if (size < 2 || size > (1U << 30) || !esize)
		return -EINVAL;
	n = 1U << (32 - __builtin_clz(size - 1)); /* round up */
	buf = wl_kmalloc_array(n, esize, gfp);
	if (!buf)
		return -ENOMEM;
	f->data = buf;
	f->mask = n - 1;
	return 0;
}

static inline void __wl_kfifo_free(struct __kfifo *f)
{
	kfree(f->data);
	f->data = NULL;
	f->in = 0;
	f->out = 0;
	f->mask = 0;
}

#define kfifo_alloc(fifo, size, gfp)                                     \
	__wl_kfifo_alloc(&(fifo)->kfifo, (size), sizeof(*(fifo)->type_ptr), \
			 (gfp))
#define kfifo_free(fifo) __wl_kfifo_free(&(fifo)->kfifo)
#define kfifo_reset(fifo)                                                \
	do {                                                             \
		(fifo)->kfifo.in = 0;                                    \
		(fifo)->kfifo.out = 0;                                   \
	} while (0)
#define kfifo_reset_out(fifo) WRITE_ONCE((fifo)->kfifo.out, (fifo)->kfifo.in)
#define kfifo_size(fifo) ((fifo)->kfifo.data ? (fifo)->kfifo.mask + 1 : 0)
#define kfifo_len(fifo) __wl_kfifo_len(&(fifo)->kfifo)
#define kfifo_avail(fifo) (kfifo_size(fifo) - kfifo_len(fifo))
#define kfifo_is_empty(fifo) (kfifo_len(fifo) == 0)
#define kfifo_is_full(fifo) (kfifo_len(fifo) > (fifo)->kfifo.mask)
/* 1 when the element was stored, 0 when the fifo is full. */
#define kfifo_put(fifo, val)                                             \
	({                                                               \
		typeof(*(fifo)->type_ptr) __wl_kv = (val);               \
		__wl_kfifo_put(&(fifo)->kfifo, &__wl_kv);                \
	})
/* 1 when an element was taken into *valp, 0 when the fifo is empty. */
#define kfifo_get(fifo, valp)                                            \
	({                                                               \
		typeof((fifo)->type_ptr) __wl_kp = (valp);               \
		__wl_kfifo_get(&(fifo)->kfifo, __wl_kp);                 \
	})
#define kfifo_peek(fifo, valp)                                           \
	({                                                               \
		typeof((fifo)->type_ptr) __wl_kp = (valp);               \
		__wl_kfifo_peek(&(fifo)->kfifo, __wl_kp);                \
	})

#endif /* WL_KFIFO_H */
