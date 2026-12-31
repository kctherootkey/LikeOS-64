/*
 * Where the parts of a program are placed in its address space.
 *
 * Pure arithmetic: exec draws one block of random numbers, and everything
 * here is computed from it.  No other kernel declarations are used, so the
 * build host can check the same code (host/test-layout.sh).
 *
 * From the top of the address space down:
 *
 *   stack        its top anywhere in the upper 16 GB, the stack below it
 *   guard        never handed out: what runs over the stack faults
 *   vDSO         the clock page and the code behind it, anywhere in 1 GB
 *   guard
 *   ceiling      mmap's area begins: top-down from here, at a random place
 *     ...        ld.so, libraries, anonymous memory, thread stacks
 *   heap         up to 1 GB above the program
 *   program      at two thirds of the address space plus a random distance
 *     ...        (also mmap's, once everything above is taken)
 *
 * The distance between any two neighbours holds for the largest random
 * number, so no area can meet another one whatever is drawn.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_MM_LAYOUT_H
#define _KERNEL_MM_LAYOUT_H

#include <kernel/uapi/types.h>

#define LAYOUT_PAGE_SHIFT 12
#define LAYOUT_PAGE (1ULL << LAYOUT_PAGE_SHIFT)
#define LAYOUT_GB (1ULL << 30)

/* The end of a program's addresses: the last page below 2^47 stays free, so
 * that no instruction can end at the first address that is none (a system
 * call returning there would fault in the kernel). */
#define TASK_SIZE 0x00007FFFFFFFF000ULL
/* The lowest address a program may map (no NULL pointer reaches it). */
#define USER_ADDR_MIN 0x10000ULL

/* Random pages in the place of the program and of mmap's area:
 * /proc/sys/vm/mmap_rnd_bits. */
#define LAYOUT_RND_BITS_MIN 28
#define LAYOUT_RND_BITS_MAX 32
#define LAYOUT_RND_BITS_DEFAULT 32

#define LAYOUT_STACK_RND_BITS 22 /* pages below the end */
#define LAYOUT_VDSO_RND_BITS 18 /* pages in its window */
#define LAYOUT_HEAP_RND_BITS 18 /* pages behind the program */
#define LAYOUT_SP_RND 8192ULL /* bytes below the strings on the stack */
#define LAYOUT_LOW_RND (32ULL << 20) /* below 2 GB, for MAP_32BIT */

/* The stack: 8 MB unless its limit says otherwise.  At least what is mapped
 * at exec and a page more. */
#define LAYOUT_STACK_DEFAULT (8ULL << 20)
#define LAYOUT_STACK_MIN ((2ULL << 20) + LAYOUT_PAGE)
#define LAYOUT_STACK_MAX (256ULL << 20)
#define LAYOUT_GUARD (1ULL << 20)
/* More than the vDSO and its clock page ever have. */
#define LAYOUT_VDSO_MAX (64ULL << 10)

/* From the end of the address space to the highest ceiling. */
#define LAYOUT_TOP_ROOM(stack_size)                                      \
	((1ULL << (LAYOUT_STACK_RND_BITS + LAYOUT_PAGE_SHIFT)) +         \
	 (stack_size) + 2 * LAYOUT_GUARD + LAYOUT_VDSO_MAX +             \
	 (1ULL << (LAYOUT_VDSO_RND_BITS + LAYOUT_PAGE_SHIFT)))

/* Where a position-independent program with a loader starts at the lowest. */
#define LAYOUT_PIE_BASE ((TASK_SIZE / 3 * 2) & ~(LAYOUT_PAGE - 1))

/* MAP_32BIT: below 2 GB, and not where small programs of old lie. */
#define LAYOUT_LOW_START 0x40000000ULL
#define LAYOUT_LOW_END 0x80000000ULL

/* The largest segment alignment that is followed. */
#define LAYOUT_ALIGN_MAX LAYOUT_GB

/* What one exec draws, in 64-bit words. */
#define LAYOUT_RND_WORDS 3

/* What is random: the bits of layout_compute()'s `what'. */
#define LAYOUT_RANDOM 1u /* everything but the heap */
#define LAYOUT_RANDOM_HEAP 2u /* the heap's distance from the program */

struct user_layout {
	uint64_t stack_top; /* first address above the stack */
	uint64_t stack_size;
	uint64_t sp_offset; /* unused bytes on the stack, 16-byte steps */
	uint64_t vdso; /* the clock page; the code begins a page above */
	uint64_t mmap_ceiling; /* first address above mmap's area */
	uint64_t pie_base; /* start of the program, before its alignment */
	uint64_t heap_offset; /* from the end of the program */
	uint64_t low_offset; /* unused bytes below 2 GB, for MAP_32BIT */
};

/* Where an exec put the parts of a program, as /proc shows it. */
struct user_image {
	uint64_t start_code, end_code;
	uint64_t start_data, end_data;
	uint64_t start_stack; /* the stack pointer it began with */
	uint64_t arg_start, arg_end; /* the argument strings */
	uint64_t env_start, env_end; /* and the environment's */
};

static inline uint64_t layout_page_down(uint64_t v)
{
	return v & ~(LAYOUT_PAGE - 1);
}

/* Not for values in the last page of all. */
static inline uint64_t layout_page_up(uint64_t v)
{
	return (v + LAYOUT_PAGE - 1) & ~(LAYOUT_PAGE - 1);
}

/* Lies [start, start + len) in a program's part of the address space?  Cannot
 * overflow. */
static inline int user_range_valid(uint64_t start, uint64_t len)
{
	return start >= USER_ADDR_MIN && start < TASK_SIZE &&
	       len <= TASK_SIZE - start;
}

/* The size of the stack for the soft limit `limit' (`none': there is no
 * limit). */
static inline uint64_t layout_stack_size(uint64_t limit, int none)
{
	if (none)
		return LAYOUT_STACK_DEFAULT;
	if (limit < LAYOUT_STACK_MIN)
		return LAYOUT_STACK_MIN;
	if (limit > LAYOUT_STACK_MAX)
		return LAYOUT_STACK_MAX;
	return layout_page_up(limit);
}

static inline uint64_t layout_bits(uint64_t v, unsigned shift, unsigned bits)
{
	return (v >> shift) & ((1ULL << bits) - 1);
}

static inline void layout_compute(struct user_layout *l,
				  const uint64_t rnd[LAYOUT_RND_WORDS],
				  unsigned what, unsigned rnd_bits,
				  uint64_t stack_size)
{
	uint64_t pie = 0, map = 0, stack = 0, vdso = 0, sp = 0, low = 0;
	uint64_t heap = 0;

	if (rnd_bits < LAYOUT_RND_BITS_MIN)
		rnd_bits = LAYOUT_RND_BITS_MIN;
	if (rnd_bits > LAYOUT_RND_BITS_MAX)
		rnd_bits = LAYOUT_RND_BITS_MAX;
	if (what & LAYOUT_RANDOM) {
		pie = layout_bits(rnd[0], 0, rnd_bits);
		map = layout_bits(rnd[0], 32, rnd_bits);
		stack = layout_bits(rnd[1], 0, LAYOUT_STACK_RND_BITS);
		vdso = layout_bits(rnd[1], 22, LAYOUT_VDSO_RND_BITS);
		sp = layout_bits(rnd[2], 0, 13) & (LAYOUT_SP_RND - 1) & ~15ULL;
		low = layout_page_down(layout_bits(rnd[2], 16, 25) &
				       (LAYOUT_LOW_RND - 1));
	}
	if (what & LAYOUT_RANDOM_HEAP)
		heap = layout_bits(rnd[1], 40, LAYOUT_HEAP_RND_BITS);

	l->stack_size = layout_stack_size(stack_size, 0);
	l->stack_top = TASK_SIZE - (stack << LAYOUT_PAGE_SHIFT);
	l->sp_offset = sp;
	l->mmap_ceiling = TASK_SIZE - LAYOUT_TOP_ROOM(l->stack_size) -
			  (map << LAYOUT_PAGE_SHIFT);
	l->vdso = l->mmap_ceiling + LAYOUT_GUARD +
		  (vdso << LAYOUT_PAGE_SHIFT);
	l->pie_base = LAYOUT_PIE_BASE + (pie << LAYOUT_PAGE_SHIFT);
	l->heap_offset = heap << LAYOUT_PAGE_SHIFT;
	l->low_offset = low;
}

/* The alignment to load an image with whose segments ask for `align'. */
static inline uint64_t layout_align(uint64_t align)
{
	if (align <= LAYOUT_PAGE || align > LAYOUT_ALIGN_MAX ||
	    (align & (align - 1)))
		return LAYOUT_PAGE;
	return align;
}

/* What to add to the addresses of an image so that its lowest one, `lo',
 * comes to lie at `base' or below it by less than the alignment (which
 * layout_align() gave). */
static inline uint64_t layout_bias_at(uint64_t base, uint64_t lo,
				      uint64_t align)
{
	return (base - layout_page_down(lo)) & ~(align - 1);
}

/* The same for an image that is the first thing in mmap's area: its end,
 * `hi', as close below the ceiling as the alignment allows.  0 when there is
 * no room. */
static inline uint64_t layout_bias_below(uint64_t ceiling, uint64_t lo,
					 uint64_t hi, uint64_t align)
{
	uint64_t bias;

	if (hi > ceiling || layout_page_up(hi) >= ceiling)
		return 0;
	bias = (ceiling - layout_page_up(hi)) & ~(align - 1);
	return bias + lo >= USER_ADDR_MIN ? bias : 0;
}

/* Do two address ranges have a byte in common?  An empty one has none. */
static inline int layout_ranges_meet(uint64_t a_start, uint64_t a_end,
				     uint64_t b_start, uint64_t b_end)
{
	return a_start < a_end && b_start < b_end && a_start < b_end &&
	       b_start < a_end;
}

#endif /* _KERNEL_MM_LAYOUT_H */
