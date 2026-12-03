/* LikeOS wireless compat layer -- bit searches and bitmap operations
 * (see wl/bitops.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

/* Search word by word; `invert' looks for zero bits, `and' (when not
 * NULL) is combined with the bitmap first. */
static unsigned long wl_find_next(const unsigned long *a,
				  const unsigned long *and, unsigned long size,
				  unsigned long start, unsigned long invert)
{
	unsigned long w;

	if (start >= size)
		return size;
	w = a[start / BITS_PER_LONG];
	if (and)
		w &= and[start / BITS_PER_LONG];
	w ^= invert;
	w &= BITMAP_FIRST_WORD_MASK(start);
	start &= ~(unsigned long)(BITS_PER_LONG - 1);
	while (!w) {
		start += BITS_PER_LONG;
		if (start >= size)
			return size;
		w = a[start / BITS_PER_LONG];
		if (and)
			w &= and[start / BITS_PER_LONG];
		w ^= invert;
	}
	start += __ffs(w);
	return start < size ? start : size;
}

unsigned long _find_next_bit(const unsigned long *addr, unsigned long size,
			     unsigned long offset)
{
	return wl_find_next(addr, NULL, size, offset, 0);
}

unsigned long _find_next_zero_bit(const unsigned long *addr,
				  unsigned long size, unsigned long offset)
{
	return wl_find_next(addr, NULL, size, offset, ~0UL);
}

unsigned long _find_next_and_bit(const unsigned long *a,
				 const unsigned long *b, unsigned long size,
				 unsigned long offset)
{
	return wl_find_next(a, b, size, offset, 0);
}

unsigned long _find_last_bit(const unsigned long *addr, unsigned long size)
{
	if (size) {
		unsigned long val = BITMAP_LAST_WORD_MASK(size);
		unsigned long idx = (size - 1) / BITS_PER_LONG;

		do {
			val &= addr[idx];
			if (val)
				return idx * BITS_PER_LONG + __fls(val);
			val = ~0UL;
		} while (idx--);
	}
	return size;
}

unsigned long find_nth_bit(const unsigned long *addr, unsigned long size,
			   unsigned long n)
{
	unsigned long bit;

	for_each_set_bit(bit, addr, size)
		if (n-- == 0)
			return bit;
	return size;
}

void bitmap_set(unsigned long *map, unsigned int start, unsigned int nbits)
{
	for (unsigned int i = 0; i < nbits; i++)
		__set_bit(start + i, map);
}

void bitmap_clear(unsigned long *map, unsigned int start, unsigned int nbits)
{
	for (unsigned int i = 0; i < nbits; i++)
		__clear_bit(start + i, map);
}

#define WL_BM_WORDS(n) BITS_TO_LONGS(n)
#define WL_BM_LAST(n) (((n) % BITS_PER_LONG) ? BITMAP_LAST_WORD_MASK(n) : ~0UL)

bool bitmap_equal(const unsigned long *a, const unsigned long *b,
		  unsigned int nbits)
{
	unsigned int k, lim = nbits / BITS_PER_LONG;

	for (k = 0; k < lim; k++)
		if (a[k] != b[k])
			return 0;
	if (nbits % BITS_PER_LONG)
		if ((a[k] ^ b[k]) & BITMAP_LAST_WORD_MASK(nbits))
			return 0;
	return 1;
}

bool bitmap_intersects(const unsigned long *a, const unsigned long *b,
		       unsigned int nbits)
{
	unsigned int n = WL_BM_WORDS(nbits);

	for (unsigned int k = 0; k < n; k++) {
		unsigned long m = k == n - 1 ? WL_BM_LAST(nbits) : ~0UL;

		if (a[k] & b[k] & m)
			return 1;
	}
	return 0;
}

bool bitmap_subset(const unsigned long *a, const unsigned long *b,
		   unsigned int nbits)
{
	unsigned int n = WL_BM_WORDS(nbits);

	for (unsigned int k = 0; k < n; k++) {
		unsigned long m = k == n - 1 ? WL_BM_LAST(nbits) : ~0UL;

		if (a[k] & ~b[k] & m)
			return 0;
	}
	return 1;
}

bool bitmap_and(unsigned long *dst, const unsigned long *a,
		const unsigned long *b, unsigned int nbits)
{
	unsigned int n = WL_BM_WORDS(nbits);
	unsigned long res = 0;

	for (unsigned int k = 0; k < n; k++) {
		unsigned long m = k == n - 1 ? WL_BM_LAST(nbits) : ~0UL;

		dst[k] = a[k] & b[k];
		res |= dst[k] & m;
	}
	return res != 0;
}

void bitmap_or(unsigned long *dst, const unsigned long *a,
	       const unsigned long *b, unsigned int nbits)
{
	for (unsigned int k = 0; k < WL_BM_WORDS(nbits); k++)
		dst[k] = a[k] | b[k];
}

void bitmap_xor(unsigned long *dst, const unsigned long *a,
		const unsigned long *b, unsigned int nbits)
{
	for (unsigned int k = 0; k < WL_BM_WORDS(nbits); k++)
		dst[k] = a[k] ^ b[k];
}

bool bitmap_andnot(unsigned long *dst, const unsigned long *a,
		   const unsigned long *b, unsigned int nbits)
{
	unsigned int n = WL_BM_WORDS(nbits);
	unsigned long res = 0;

	for (unsigned int k = 0; k < n; k++) {
		unsigned long m = k == n - 1 ? WL_BM_LAST(nbits) : ~0UL;

		dst[k] = a[k] & ~b[k];
		res |= dst[k] & m;
	}
	return res != 0;
}

void bitmap_complement(unsigned long *dst, const unsigned long *src,
		       unsigned int nbits)
{
	for (unsigned int k = 0; k < WL_BM_WORDS(nbits); k++)
		dst[k] = ~src[k];
}

unsigned int bitmap_weight(const unsigned long *map, unsigned int nbits)
{
	unsigned int n = WL_BM_WORDS(nbits), w = 0;

	for (unsigned int k = 0; k < n; k++) {
		unsigned long m = k == n - 1 ? WL_BM_LAST(nbits) : ~0UL;

		w += (unsigned int)hweight_long(map[k] & m);
	}
	return w;
}

void bitmap_shift_right(unsigned long *dst, const unsigned long *src,
			unsigned int shift, unsigned int nbits)
{
	for (unsigned int i = 0; i < nbits; i++) {
		unsigned int from = i + shift;

		if (from < nbits && test_bit(from, src))
			__set_bit(i, dst);
		else
			__clear_bit(i, dst);
	}
}

void bitmap_shift_left(unsigned long *dst, const unsigned long *src,
		       unsigned int shift, unsigned int nbits)
{
	for (unsigned int i = nbits; i-- > 0;) {
		if (i >= shift && test_bit(i - shift, src))
			__set_bit(i, dst);
		else
			__clear_bit(i, dst);
	}
}

unsigned long bitmap_find_next_zero_area(unsigned long *map,
					 unsigned long size,
					 unsigned long start, unsigned int nr,
					 unsigned long align_mask)
{
	unsigned long index, end, i;

again:
	index = find_next_zero_bit(map, size, start);
	index = (index + align_mask) & ~align_mask;
	end = index + nr;
	if (end > size)
		return end;
	i = find_next_bit(map, end, index);
	if (i < end) {
		start = i + 1;
		goto again;
	}
	return index;
}

int bitmap_find_free_region(unsigned long *bitmap, unsigned int bits,
			    int order)
{
	unsigned int pos, n = 1u << order;

	for (pos = 0; pos + n <= bits; pos += n) {
		if (find_next_bit(bitmap, pos + n, pos) >= pos + n) {
			bitmap_set(bitmap, pos, n);
			return (int)pos;
		}
	}
	return -ENOMEM;
}

void bitmap_release_region(unsigned long *bitmap, unsigned int pos, int order)
{
	bitmap_clear(bitmap, pos, 1u << order);
}

void bitmap_from_arr32(unsigned long *bitmap, const u32 *buf,
		       unsigned int nbits)
{
	unsigned int halfwords = DIV_ROUND_UP(nbits, 32);

	for (unsigned int i = 0; i < halfwords; i++) {
		bitmap[i / 2] = (i & 1) ? bitmap[i / 2] | ((unsigned long)buf[i] << 32) :
					  buf[i];
	}
	if (nbits % BITS_PER_LONG)
		bitmap[(halfwords - 1) / 2] &= BITMAP_LAST_WORD_MASK(nbits);
}

void bitmap_to_arr32(u32 *buf, const unsigned long *bitmap,
		     unsigned int nbits)
{
	unsigned int halfwords = DIV_ROUND_UP(nbits, 32);

	for (unsigned int i = 0; i < halfwords; i++)
		buf[i] = (u32)(bitmap[i / 2] >> ((i & 1) * 32));
	if (nbits % 32)
		buf[halfwords - 1] &= (u32)((1UL << (nbits % 32)) - 1);
}

unsigned long *bitmap_alloc(unsigned int nbits, gfp_t flags)
{
	return wl_kmalloc_array(BITS_TO_LONGS(nbits), sizeof(unsigned long),
				flags);
}

unsigned long *bitmap_zalloc(unsigned int nbits, gfp_t flags)
{
	return bitmap_alloc(nbits, flags | __GFP_ZERO);
}

void bitmap_free(const unsigned long *bitmap)
{
	wl_kfree(bitmap);
}
