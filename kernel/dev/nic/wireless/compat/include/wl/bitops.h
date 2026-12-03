/* LikeOS wireless compat layer -- bits, bit fields, bit operations and
 * bitmaps (bits.h, bitfield.h, bitops.h, bitmap.h, find.h, hweight).
 *
 * set_bit/clear_bit/change_bit and the test_and_ forms are atomic (locked
 * instructions); the __ forms are not.  Bit numbers index an array of
 * unsigned long, bit 0 is the least significant bit of word 0.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BITOPS_H
#define WL_BITOPS_H

#include <wl/types.h>

/* ---- single bits and masks ---- */
#define BIT(nr) (1UL << (nr))
#define BIT_ULL(nr) (1ULL << (nr))
#define BIT_U8(nr) ((u8)BIT(nr))
#define BIT_U16(nr) ((u16)BIT(nr))
#define BIT_U32(nr) ((u32)BIT(nr))
#define BIT_U64(nr) ((u64)BIT_ULL(nr))
#define BIT_MASK(nr) (1UL << ((nr) % BITS_PER_LONG))
#define BIT_WORD(nr) ((nr) / BITS_PER_LONG)
#define BIT_ULL_MASK(nr) (1ULL << ((nr) % BITS_PER_LONG_LONG))
#define BIT_ULL_WORD(nr) ((nr) / BITS_PER_LONG_LONG)
#define BITS_TO_LONGS(nr) DIV_ROUND_UP(nr, BITS_PER_LONG)
#define BITS_TO_U64(nr) DIV_ROUND_UP(nr, 64)
#define BITS_TO_U32(nr) DIV_ROUND_UP(nr, 32)
#define BITS_TO_BYTES(nr) DIV_ROUND_UP(nr, 8)
#define GENMASK(h, l)                                                    \
	(((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#define GENMASK_ULL(h, l)                                                \
	(((~0ULL) - (1ULL << (l)) + 1) &                                 \
	 (~0ULL >> (BITS_PER_LONG_LONG - 1 - (h))))
#define GENMASK_U8(h, l) ((u8)GENMASK(h, l))
#define GENMASK_U16(h, l) ((u16)GENMASK(h, l))
#define GENMASK_U32(h, l) ((u32)GENMASK(h, l))
#define GENMASK_U64(h, l) GENMASK_ULL(h, l)

/* ---- bit fields (FIELD_PREP and friends) ----
 * The mask must be a constant with contiguous bits; the field value is
 * shifted by the mask's lowest set bit. */
#define __bf_shf(x) (__builtin_ffsll(x) - 1)
#define FIELD_MAX(_mask) ((typeof(_mask))((_mask) >> __bf_shf(_mask)))
#define FIELD_FIT(_mask, _val)                                           \
	(!((((typeof(_mask))(_val)) << __bf_shf(_mask)) & ~(_mask)))
#define FIELD_PREP(_mask, _val)                                          \
	((typeof(_mask))(((typeof(_mask))(_val) << __bf_shf(_mask)) & (_mask)))
#define FIELD_PREP_CONST(_mask, _val) FIELD_PREP(_mask, _val)
#define FIELD_GET(_mask, _reg)                                           \
	((typeof(_mask))(((_reg) & (_mask)) >> __bf_shf(_mask)))
/* The field sign-extended (the mask must be a constant). */
#define FIELD_GET_SIGNED(_mask, _reg)                                    \
	((__signed_scalar_typeof(_mask))(((long long)(_reg)               \
		<< __builtin_clzll(_mask)) >>                             \
		(__builtin_clzll(_mask) + __builtin_ctzll(_mask))))
/* Lower-case forms: the mask need not be a constant (non-zero). */
#define field_get(_mask, _reg)                                           \
	((typeof(_mask))(((_reg) & (_mask)) >> __builtin_ctzll(_mask)))
#define field_prep(_mask, _val)                                          \
	((typeof(_mask))(((typeof(_mask))(_val) << __builtin_ctzll(_mask)) \
			 & (_mask)))
#define FIELD_MODIFY(_mask, _reg_p, _val)                                \
	({                                                               \
		typeof(_reg_p) __rp = (_reg_p);                          \
		*__rp = (*__rp & ~(_mask)) | FIELD_PREP(_mask, _val);    \
	})

static inline u64 __wl_field_mask_shift(u64 field)
{
	return (u64)__builtin_ctzll(field);
}

#define __WL_MAKE_GET_BITS(type, base)                                   \
	static inline type base##_get_bits(type v, type field)           \
	{                                                                \
		return (type)((v & field) >> __wl_field_mask_shift(field)); \
	}                                                                \
	static inline type base##_encode_bits(type v, type field)        \
	{                                                                \
		return (type)((v << __wl_field_mask_shift(field)) & field); \
	}                                                                \
	static inline type base##_replace_bits(type old, type val,       \
					       type field)               \
	{                                                                \
		return (type)((old & ~field) |                           \
			      base##_encode_bits(val, field));           \
	}                                                                \
	static inline void base##p_replace_bits(type *p, type val,       \
						type field)              \
	{                                                                \
		*p = base##_replace_bits(*p, val, field);                \
	}
__WL_MAKE_GET_BITS(u8, u8)
__WL_MAKE_GET_BITS(u16, u16)
__WL_MAKE_GET_BITS(u32, u32)
__WL_MAKE_GET_BITS(u64, u64)
#undef __WL_MAKE_GET_BITS

#define __WL_MAKE_LE_BITS(type, base, w)                                 \
	static inline u##w base##_get_bits(type v, u##w field)           \
	{                                                                \
		return u##w##_get_bits(le##w##_to_cpu(v), field);        \
	}                                                                \
	static inline type base##_encode_bits(u##w v, u##w field)        \
	{                                                                \
		return cpu_to_le##w(u##w##_encode_bits(v, field));       \
	}                                                                \
	static inline type base##_replace_bits(type old, u##w val,       \
					       u##w field)               \
	{                                                                \
		return cpu_to_le##w(u##w##_replace_bits(le##w##_to_cpu(old), \
							val, field));    \
	}                                                                \
	static inline void base##p_replace_bits(type *p, u##w val,       \
						u##w field)              \
	{                                                                \
		*p = base##_replace_bits(*p, val, field);                \
	}
#define __WL_MAKE_BE_BITS(type, base, w)                                 \
	static inline u##w base##_get_bits(type v, u##w field)           \
	{                                                                \
		return u##w##_get_bits(be##w##_to_cpu(v), field);        \
	}                                                                \
	static inline type base##_encode_bits(u##w v, u##w field)        \
	{                                                                \
		return cpu_to_be##w(u##w##_encode_bits(v, field));       \
	}                                                                \
	static inline type base##_replace_bits(type old, u##w val,       \
					       u##w field)               \
	{                                                                \
		return cpu_to_be##w(u##w##_replace_bits(be##w##_to_cpu(old), \
							val, field));    \
	}

/* ---- non-atomic single-bit operations ---- */
static inline void __set_bit(unsigned long nr, volatile unsigned long *addr)
{
	addr[BIT_WORD(nr)] |= BIT_MASK(nr);
}
static inline void __clear_bit(unsigned long nr, volatile unsigned long *addr)
{
	addr[BIT_WORD(nr)] &= ~BIT_MASK(nr);
}
static inline void __change_bit(unsigned long nr, volatile unsigned long *addr)
{
	addr[BIT_WORD(nr)] ^= BIT_MASK(nr);
}
static inline bool __test_and_set_bit(unsigned long nr,
				      volatile unsigned long *addr)
{
	unsigned long m = BIT_MASK(nr), old = addr[BIT_WORD(nr)];

	addr[BIT_WORD(nr)] = old | m;
	return (old & m) != 0;
}
static inline bool __test_and_clear_bit(unsigned long nr,
					volatile unsigned long *addr)
{
	unsigned long m = BIT_MASK(nr), old = addr[BIT_WORD(nr)];

	addr[BIT_WORD(nr)] = old & ~m;
	return (old & m) != 0;
}
static inline bool __test_and_change_bit(unsigned long nr,
					 volatile unsigned long *addr)
{
	unsigned long m = BIT_MASK(nr), old = addr[BIT_WORD(nr)];

	addr[BIT_WORD(nr)] = old ^ m;
	return (old & m) != 0;
}
static inline bool test_bit(unsigned long nr, const volatile unsigned long *addr)
{
	return (addr[BIT_WORD(nr)] >> (nr % BITS_PER_LONG)) & 1UL;
}
static inline bool test_bit_acquire(unsigned long nr,
				    const volatile unsigned long *addr)
{
	unsigned long w = __atomic_load_n(&addr[BIT_WORD(nr)], __ATOMIC_ACQUIRE);

	return (w >> (nr % BITS_PER_LONG)) & 1UL;
}

/* ---- atomic single-bit operations (full barriers, as conventional for
 * the value-returning forms) ---- */
static inline void set_bit(unsigned long nr, volatile unsigned long *addr)
{
	__atomic_fetch_or(&addr[BIT_WORD(nr)], BIT_MASK(nr), __ATOMIC_SEQ_CST);
}
static inline void clear_bit(unsigned long nr, volatile unsigned long *addr)
{
	__atomic_fetch_and(&addr[BIT_WORD(nr)], ~BIT_MASK(nr),
			   __ATOMIC_SEQ_CST);
}
static inline void change_bit(unsigned long nr, volatile unsigned long *addr)
{
	__atomic_fetch_xor(&addr[BIT_WORD(nr)], BIT_MASK(nr), __ATOMIC_SEQ_CST);
}
static inline bool test_and_set_bit(unsigned long nr,
				    volatile unsigned long *addr)
{
	return (__atomic_fetch_or(&addr[BIT_WORD(nr)], BIT_MASK(nr),
				  __ATOMIC_SEQ_CST) &
		BIT_MASK(nr)) != 0;
}
static inline bool test_and_clear_bit(unsigned long nr,
				      volatile unsigned long *addr)
{
	return (__atomic_fetch_and(&addr[BIT_WORD(nr)], ~BIT_MASK(nr),
				   __ATOMIC_SEQ_CST) &
		BIT_MASK(nr)) != 0;
}
static inline bool test_and_change_bit(unsigned long nr,
				       volatile unsigned long *addr)
{
	return (__atomic_fetch_xor(&addr[BIT_WORD(nr)], BIT_MASK(nr),
				   __ATOMIC_SEQ_CST) &
		BIT_MASK(nr)) != 0;
}
static inline bool test_and_set_bit_lock(unsigned long nr,
					 volatile unsigned long *addr)
{
	return (__atomic_fetch_or(&addr[BIT_WORD(nr)], BIT_MASK(nr),
				  __ATOMIC_ACQUIRE) &
		BIT_MASK(nr)) != 0;
}
static inline void clear_bit_unlock(unsigned long nr,
				    volatile unsigned long *addr)
{
	__atomic_fetch_and(&addr[BIT_WORD(nr)], ~BIT_MASK(nr),
			   __ATOMIC_RELEASE);
}
static inline void __clear_bit_unlock(unsigned long nr,
				      volatile unsigned long *addr)
{
	clear_bit_unlock(nr, addr);
}
static inline void set_mask_bits_ul(volatile unsigned long *p,
				    unsigned long mask, unsigned long bits)
{
	unsigned long old = __atomic_load_n(p, __ATOMIC_RELAXED), new;

	do {
		new = (old & ~mask) | bits;
	} while (!__atomic_compare_exchange_n(p, &old, new, 0,
					      __ATOMIC_SEQ_CST,
					      __ATOMIC_RELAXED));
}
#define smp_mb__before_atomic() __asm__ volatile("" ::: "memory")
#define smp_mb__after_atomic() __asm__ volatile("" ::: "memory")
#define smp_mb__after_spinlock() __asm__ volatile("mfence" ::: "memory")

/* ---- scanning words ---- */
static inline unsigned long __ffs(unsigned long w)
{
	return (unsigned long)__builtin_ctzl(w); /* w != 0 */
}
static inline unsigned long __fls(unsigned long w)
{
	return 63UL - (unsigned long)__builtin_clzl(w); /* w != 0 */
}
static inline unsigned long ffz(unsigned long w)
{
	return __ffs(~w);
}
static inline int ffs(int x)
{
	return __builtin_ffs(x);
}
static inline int fls(unsigned int x)
{
	return x ? 32 - __builtin_clz(x) : 0;
}
static inline int fls64(u64 x)
{
	return x ? 64 - __builtin_clzll(x) : 0;
}
static inline unsigned long __ffs64(u64 w)
{
	return (unsigned long)__builtin_ctzll(w);
}
static inline int fls_long(unsigned long l)
{
	return fls64(l);
}
/* Population counts without the compiler's library helper (the kernel
 * links no libgcc). */
/* Constant forms (integer constant expressions, for static checks). */
#define HWEIGHT8(w)                                                      \
	((!!((w) & (1ULL << 0))) + (!!((w) & (1ULL << 1))) +             \
	 (!!((w) & (1ULL << 2))) + (!!((w) & (1ULL << 3))) +             \
	 (!!((w) & (1ULL << 4))) + (!!((w) & (1ULL << 5))) +             \
	 (!!((w) & (1ULL << 6))) + (!!((w) & (1ULL << 7))))
#define HWEIGHT16(w) (HWEIGHT8(w) + HWEIGHT8((w) >> 8))
#define HWEIGHT32(w) (HWEIGHT16(w) + HWEIGHT16((w) >> 16))
#define HWEIGHT64(w) (HWEIGHT32(w) + HWEIGHT32((w) >> 32))
static inline unsigned long hweight64(u64 w)
{
	w = w - ((w >> 1) & 0x5555555555555555ULL);
	w = (w & 0x3333333333333333ULL) + ((w >> 2) & 0x3333333333333333ULL);
	w = (w + (w >> 4)) & 0x0f0f0f0f0f0f0f0fULL;
	return (unsigned long)((w * 0x0101010101010101ULL) >> 56);
}
static inline unsigned int hweight32(unsigned int w)
{
	return (unsigned int)hweight64(w);
}
static inline unsigned int hweight16(unsigned int w)
{
	return (unsigned int)hweight64(w & 0xffff);
}
static inline unsigned int hweight8(unsigned int w)
{
	return (unsigned int)hweight64(w & 0xff);
}
static inline unsigned long hweight_long(unsigned long w)
{
	return hweight64(w);
}
static inline u8 bitrev8(u8 b)
{
	b = (u8)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
	b = (u8)((b & 0xcc) >> 2 | (b & 0x33) << 2);
	return (u8)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}
static inline u16 bitrev16(u16 x)
{
	return (u16)((bitrev8(x & 0xff) << 8) | bitrev8(x >> 8));
}
static inline u32 bitrev32(u32 x)
{
	return ((u32)bitrev16(x & 0xffff) << 16) | bitrev16(x >> 16);
}
static inline u32 rol32(u32 w, unsigned int s)
{
	return (w << (s & 31)) | (w >> ((-s) & 31));
}
static inline u32 ror32(u32 w, unsigned int s)
{
	return (w >> (s & 31)) | (w << ((-s) & 31));
}
static inline u16 rol16(u16 w, unsigned int s)
{
	return (u16)((w << (s & 15)) | (w >> ((-s) & 15)));
}
static inline u16 ror16(u16 w, unsigned int s)
{
	return (u16)((w >> (s & 15)) | (w << ((-s) & 15)));
}
static inline u64 rol64(u64 w, unsigned int s)
{
	return (w << (s & 63)) | (w >> ((-s) & 63));
}
static inline u64 ror64(u64 w, unsigned int s)
{
	return (w >> (s & 63)) | (w << ((-s) & 63));
}
static inline u8 ror8(u8 w, unsigned int s)
{
	return (u8)((w >> (s & 7)) | (w << ((-s) & 7)));
}
static inline u8 rol8(u8 w, unsigned int s)
{
	return (u8)((w << (s & 7)) | (w >> ((-s) & 7)));
}

/* ---- finding bits in bitmaps (wl_bitmap.c) ----
 * Every search returns `size' when nothing is found. */
unsigned long _find_next_bit(const unsigned long *addr, unsigned long size,
			     unsigned long offset);
unsigned long _find_next_zero_bit(const unsigned long *addr,
				  unsigned long size, unsigned long offset);
unsigned long _find_next_and_bit(const unsigned long *a,
				 const unsigned long *b, unsigned long size,
				 unsigned long offset);
unsigned long _find_last_bit(const unsigned long *addr, unsigned long size);
unsigned long find_nth_bit(const unsigned long *addr, unsigned long size,
			   unsigned long n);

static inline unsigned long find_next_bit(const unsigned long *addr,
					  unsigned long size,
					  unsigned long offset)
{
	return _find_next_bit(addr, size, offset);
}
static inline unsigned long find_next_zero_bit(const unsigned long *addr,
					       unsigned long size,
					       unsigned long offset)
{
	return _find_next_zero_bit(addr, size, offset);
}
static inline unsigned long find_next_and_bit(const unsigned long *a,
					      const unsigned long *b,
					      unsigned long size,
					      unsigned long offset)
{
	return _find_next_and_bit(a, b, size, offset);
}
static inline unsigned long find_first_bit(const unsigned long *addr,
					   unsigned long size)
{
	return _find_next_bit(addr, size, 0);
}
static inline unsigned long find_first_zero_bit(const unsigned long *addr,
						unsigned long size)
{
	return _find_next_zero_bit(addr, size, 0);
}
static inline unsigned long find_first_and_bit(const unsigned long *a,
					       const unsigned long *b,
					       unsigned long size)
{
	return _find_next_and_bit(a, b, size, 0);
}
static inline unsigned long find_last_bit(const unsigned long *addr,
					  unsigned long size)
{
	return _find_last_bit(addr, size);
}

#define for_each_set_bit(bit, addr, size)                                \
	for ((bit) = find_first_bit((addr), (size)); (bit) < (size);     \
	     (bit) = find_next_bit((addr), (size), (bit) + 1))
#define for_each_set_bit_from(bit, addr, size)                           \
	for ((bit) = find_next_bit((addr), (size), (bit)); (bit) < (size); \
	     (bit) = find_next_bit((addr), (size), (bit) + 1))
#define for_each_clear_bit(bit, addr, size)                              \
	for ((bit) = find_first_zero_bit((addr), (size)); (bit) < (size); \
	     (bit) = find_next_zero_bit((addr), (size), (bit) + 1))
#define for_each_clear_bit_from(bit, addr, size)                         \
	for ((bit) = find_next_zero_bit((addr), (size), (bit));          \
	     (bit) < (size);                                             \
	     (bit) = find_next_zero_bit((addr), (size), (bit) + 1))
#define for_each_and_bit(bit, a, b, size)                                \
	for ((bit) = find_first_and_bit((a), (b), (size)); (bit) < (size); \
	     (bit) = find_next_and_bit((a), (b), (size), (bit) + 1))

/* ---- bitmaps ---- */
#define DECLARE_BITMAP(name, bits) unsigned long name[BITS_TO_LONGS(bits)]
#define BITMAP_FIRST_WORD_MASK(start) (~0UL << ((start) & (BITS_PER_LONG - 1)))
#define BITMAP_LAST_WORD_MASK(nbits) (~0UL >> (-(nbits) & (BITS_PER_LONG - 1)))

void bitmap_set(unsigned long *map, unsigned int start, unsigned int nbits);
void bitmap_clear(unsigned long *map, unsigned int start, unsigned int nbits);
bool bitmap_equal(const unsigned long *a, const unsigned long *b,
		  unsigned int nbits);
bool bitmap_intersects(const unsigned long *a, const unsigned long *b,
		       unsigned int nbits);
bool bitmap_subset(const unsigned long *a, const unsigned long *b,
		   unsigned int nbits);
bool bitmap_and(unsigned long *dst, const unsigned long *a,
		const unsigned long *b, unsigned int nbits);
void bitmap_or(unsigned long *dst, const unsigned long *a,
	       const unsigned long *b, unsigned int nbits);
void bitmap_xor(unsigned long *dst, const unsigned long *a,
		const unsigned long *b, unsigned int nbits);
bool bitmap_andnot(unsigned long *dst, const unsigned long *a,
		   const unsigned long *b, unsigned int nbits);
void bitmap_complement(unsigned long *dst, const unsigned long *src,
		       unsigned int nbits);
unsigned int bitmap_weight(const unsigned long *map, unsigned int nbits);
void bitmap_shift_right(unsigned long *dst, const unsigned long *src,
			unsigned int shift, unsigned int nbits);
void bitmap_shift_left(unsigned long *dst, const unsigned long *src,
		       unsigned int shift, unsigned int nbits);
unsigned long bitmap_find_next_zero_area(unsigned long *map,
					 unsigned long size,
					 unsigned long start, unsigned int nr,
					 unsigned long align_mask);
int bitmap_find_free_region(unsigned long *bitmap, unsigned int bits,
			    int order);
void bitmap_release_region(unsigned long *bitmap, unsigned int pos, int order);
void bitmap_from_arr32(unsigned long *bitmap, const u32 *buf,
		       unsigned int nbits);
void bitmap_to_arr32(u32 *buf, const unsigned long *bitmap,
		     unsigned int nbits);
unsigned long *bitmap_zalloc(unsigned int nbits, gfp_t flags);
unsigned long *bitmap_alloc(unsigned int nbits, gfp_t flags);
void bitmap_free(const unsigned long *bitmap);

static inline void bitmap_zero(unsigned long *dst, unsigned int nbits)
{
	kmemset(dst, 0, BITS_TO_LONGS(nbits) * sizeof(unsigned long));
}
static inline void bitmap_fill(unsigned long *dst, unsigned int nbits)
{
	unsigned int n = BITS_TO_LONGS(nbits);

	kmemset(dst, 0xff, n * sizeof(unsigned long));
	if (nbits % BITS_PER_LONG)
		dst[n - 1] &= BITMAP_LAST_WORD_MASK(nbits);
}
static inline void bitmap_copy(unsigned long *dst, const unsigned long *src,
			       unsigned int nbits)
{
	kmemcpy(dst, src, BITS_TO_LONGS(nbits) * sizeof(unsigned long));
}
static inline bool bitmap_empty(const unsigned long *src, unsigned int nbits)
{
	return find_first_bit(src, nbits) >= nbits;
}
static inline bool bitmap_full(const unsigned long *src, unsigned int nbits)
{
	return find_first_zero_bit(src, nbits) >= nbits;
}
static inline void bitmap_from_u64(unsigned long *dst, u64 mask)
{
	dst[0] = mask;
}
static inline unsigned long bitmap_read(const unsigned long *map,
					unsigned long start,
					unsigned long nbits)
{
	unsigned long v = 0;

	for (unsigned long i = 0; i < nbits && i < BITS_PER_LONG; i++)
		if (test_bit(start + i, map))
			v |= 1UL << i;
	return v;
}
static inline void bitmap_write(unsigned long *map, unsigned long value,
				unsigned long start, unsigned long nbits)
{
	for (unsigned long i = 0; i < nbits && i < BITS_PER_LONG; i++) {
		if (value & (1UL << i))
			__set_bit(start + i, map);
		else
			__clear_bit(start + i, map);
	}
}

#endif /* WL_BITOPS_H */
