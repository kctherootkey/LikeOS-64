/* The simulated machine: appended to the page allocator cut out of
 * kernel/mm/memory.c, whose state it sets up.  Memory from 72 MB to 1 GB (or
 * to the end of a small machine) and, on a bigger one, the rest above 4 GB,
 * as firmware lays it out.  The frames are one sparse host mapping, so only
 * what the kernel really stores in them costs host memory.
 *
 * Copyright (C) 2026 The LikeOS Project */

extern void *mmap(void *, unsigned long, int, int, int, long);
extern void *memset(void *, int, unsigned long);
extern void *memcpy(void *, const void *, unsigned long);
extern int memcmp(const void *, const void *, unsigned long);
extern void *calloc(unsigned long, unsigned long);

uint64_t test_map_base;
uint64_t test_pageref_base;
uint64_t g_direct_map_bytes;

/* The allocator clears every frame it hands out.  A frame nobody stored
 * anything in is clear already and is not made resident for that. */
void mm_memset(void *dest, int val, size_t len)
{
	static const uint8_t zero[PAGE_SIZE];

	if (!val && len == PAGE_SIZE && !memcmp(dest, zero, PAGE_SIZE))
		return;
	memset(dest, val, len);
}

void mm_memcpy(void *dest, const void *src, size_t len)
{
	memcpy(dest, src, len);
}

/* `busy' pages are in use by programs from the start, in pieces of 2 MB
 * spread over the memory above 4 GB with some of it left between them. */
void machine_init(uint64_t ram_pages, uint64_t busy)
{
	uint64_t low_end = 0x3f800000ULL, start = 0x4800000ULL;
	uint64_t low = (low_end - start) / PAGE_SIZE;
	uint64_t high = ram_pages > low ? ram_pages - low : 0;
	uint64_t end = high ? 0x100000000ULL + high * PAGE_SIZE :
			      start + ram_pages * PAGE_SIZE;

	/* 3: read|write; 0x4022: private, anonymous, no reserve */
	test_map_base = (uint64_t)mmap(0, end, 3, 0x4022, -1, 0);
	g_direct_map_bytes = end;
	mm_state.memory_start = start;
	mm_state.memory_end = end;
	mm_state.total_pages = (end - start) / PAGE_SIZE;
	mm_state.usable_pages = ram_pages;
	mm_state.bitmap_size = PAGE_ALIGN((mm_state.total_pages + 7) / 8);
	mm_state.physical_bitmap = calloc(1, mm_state.bitmap_size +
						     free_index_init(0));
	free_index_init((uint64_t *)((uint8_t *)mm_state.physical_bitmap +
				     mm_state.bitmap_size));
	memset(mm_state.physical_bitmap, 0xff, mm_state.bitmap_size);
	test_pageref_base =
		(uint64_t)calloc(mm_state.total_pages, sizeof(uint16_t));
	g_low_pages = (dma_boundary_page() + 31) / 32 * 32;
	g_low_free = 0;
	for (uint64_t p = 0; p < mm_state.total_pages; p++) {
		uint64_t phys = start + p * PAGE_SIZE;

		if (phys >= low_end && phys < 0x100000000ULL)
			continue;
		clear_page_bit(p);
		mm_state.free_pages++;
	}
	mm_state.free_pages -= busy;
	for (uint64_t p = g_low_pages, n = 0, left = high - busy; busy;
	     p += 512, n++) {
		/* a free piece whenever that keeps the two in proportion */
		if (left >= 512 && (n * (high - busy)) / high * 512 >=
					   (high - busy) - left) {
			left -= 512;
			continue;
		}
		for (uint64_t i = p; i < p + 512 && busy; i++, busy--)
			set_page_bit(i);
	}
	if (g_low_pages) {
		g_low_reserve = (mm_state.free_pages - g_low_free) / 256;
		if (g_low_reserve > g_low_free / 4)
			g_low_reserve = g_low_free / 4;
	}
}

uint64_t machine_low_free(void)
{
	return g_low_free;
}

uint64_t machine_low_reserve(void)
{
	return g_low_pages ? g_low_reserve : 0;
}

/* The counters against the bitmap they summarise. */
int machine_check(void)
{
	uint64_t free = 0, low = 0;

	for (uint64_t w = 0; w < (mm_state.total_pages + 31) / 32; w++)
		if ((free_index_next(w) == w) !=
		    (mm_state.physical_bitmap[w] != 0xFFFFFFFFU))
			return 0;

	for (uint64_t p = 0; p < mm_state.total_pages; p++) {
		if (is_page_allocated(p))
			continue;
		free++;
		if (p < g_low_pages)
			low++;
	}
	/* walked through its levels, the index finds every such word */
	for (uint64_t w = 0; (w = free_index_next(w)) != (uint64_t)-1; w++)
		low += (uint64_t)__builtin_popcount(~mm_state.physical_bitmap[w])
		       << 32;
	if (low >> 32 != free)
		return 0;
	low = (uint32_t)low;
	return free == mm_state.free_pages && low == g_low_free;
}

void mm_get_memory_stats(memory_stats_t *stats)
{
	memset(stats, 0, sizeof(*stats));
	stats->total_pages = mm_state.usable_pages;
	stats->total_memory = mm_state.usable_pages * PAGE_SIZE;
}
