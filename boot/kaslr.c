/*
 * LikeOS boot loader -- address randomisation of the kernel (kaslr.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "kaslr.h"

#ifndef EFI_MEMORY_SP
#define EFI_MEMORY_SP 0x0000000000040000ULL /* set aside for a driver */
#endif
#ifndef EFI_MEMORY_RUNTIME
#define EFI_MEMORY_RUNTIME 0x8000000000000000ULL
#endif

static UINT16 get16(const UINT8 *p)
{
	return (UINT16)(p[0] | (p[1] << 8));
}

static UINT32 get32(const UINT8 *p)
{
	UINT32 v;

	__builtin_memcpy(&v, p, 4);
	return v;
}

static UINT64 get64(const UINT8 *p)
{
	UINT64 v;

	__builtin_memcpy(&v, p, 8);
	return v;
}

static void put32(UINT8 *p, UINT32 v)
{
	__builtin_memcpy(p, &v, 4);
}

static void put64(UINT8 *p, UINT64 v)
{
	__builtin_memcpy(p, &v, 8);
}

/* A 32-bit place holds the low half of an address in the top 2 GB. */
static UINT64 sext32(UINT32 v)
{
	return (UINT64)(INT64)(INT32)v;
}

/* Not optimised away, unlike a plain loop over memory nobody reads again. */
static void wipe(void *p, UINTN n)
{
	volatile UINT8 *b = p;

	while (n--)
		*b++ = 0;
}

/* ---- the kernel file ------------------------------------------------------- */

void kaslr_file(kaslr_file_t *f, const UINT8 *file, UINT64 size)
{
	UINT64 phoff;
	UINT32 phnum, i;

	f->file = file;
	f->load_offset = f->load_vaddr = 0;
	f->load_filesz = f->load_memsz = 0;
	f->load_count = 0;
	f->build_id = NULL;
	f->table = NULL;
	f->table_bytes = 0;
	if (size < 64 || get16(file + 54) != 56)
		return;
	phoff = get64(file + 32);
	phnum = get16(file + 56);
	if (phoff > size || phnum * 56ULL > size - phoff)
		return;
	for (i = 0; i < phnum; i++) {
		const UINT8 *ph = file + phoff + i * 56ULL;
		UINT32 type = get32(ph);
		UINT64 off = get64(ph + 8), len = get64(ph + 32);

		if (off > size || len > size - off)
			continue;
		if (type == 1) { /* PT_LOAD */
			f->load_offset = off;
			f->load_vaddr = get64(ph + 16);
			f->load_filesz = len;
			f->load_memsz = get64(ph + 40);
			f->load_count++;
		} else if (type == 4) { /* PT_NOTE: the build ID alone */
			const UINT8 *n = file + off;

			if (len >= 36 && get32(n) == 4 && get32(n + 4) == 20 &&
			    get32(n + 8) == 3 && get32(n + 12) == 0x554E47)
				f->build_id = n + 16;
		} else if (type == KASLR_PT_TABLE) {
			f->table = file + off;
			f->table_bytes = len;
		}
	}
}

static UINT32 place_bytes(UINT32 class)
{
	return class == KASLR_IMAGE32 || class == KASLR_IMAGE32_NEG ? 4 : 8;
}

/* The value at a place of the linked image.  An address of the image stays
 * in the top 2 GB wherever the image goes. */
static int place_ok(UINT32 class, const UINT8 *p)
{
	switch (class) {
	case KASLR_IMAGE32:
		return sext32(get32(p)) >= KASLR_IMAGE_BASE &&
		       sext32(get32(p)) < 0ULL - KASLR_IMAGE_RANGE;
	case KASLR_IMAGE64:
		return get64(p) >= KASLR_IMAGE_BASE &&
		       get64(p) < 0ULL - KASLR_IMAGE_RANGE;
	case KASLR_IMAGE32_NEG:
		/* a distance: must not wrap when the image moves up */
		return (INT64)(INT32)get32(p) - (INT64)KASLR_IMAGE_RANGE >=
		       -(INT64)0x80000000LL;
	default:
		return 1;
	}
}

const char *kaslr_table_check(const kaslr_file_t *f)
{
	const kaslr_table_t *t = (const kaslr_table_t *)f->table;
	const UINT32 *list[KASLR_CLASSES];
	UINT32 left[KASLR_CLASSES], id[KASLR_CLASSES];
	const UINT8 *image = f->file + f->load_offset;
	UINT64 end = 0;
	UINT32 i, n = 0;

	if (((UINTN)f->table & 7) || f->table_bytes < sizeof(*t))
		return "table too short or not aligned";
	if (t->magic != KASLR_TABLE_MAGIC || t->version != KASLR_TABLE_VERSION)
		return "unknown table";
	if (t->header_size != sizeof(*t) || t->n_classes != KASLR_CLASSES)
		return "unknown table header";
	if (f->load_count != 1)
		return "the kernel is not one segment";
	if (t->link_image_base != KASLR_IMAGE_BASE ||
	    f->load_vaddr != KASLR_IMAGE_BASE ||
	    t->link_physmap_base != KASLR_PHYSMAP_BASE ||
	    t->link_vmalloc_base != KASLR_VMALLOC_BASE ||
	    t->link_pageref_base != KASLR_PAGEREF_BASE)
		return "linked for other addresses";
	if (t->image_mem_bytes != f->load_memsz ||
	    f->load_filesz > f->load_memsz ||
	    f->load_memsz > KASLR_IMAGE_BYTES)
		return "wrong image size";
	if (!f->build_id)
		return "the kernel has no build ID";
	for (i = 0; i < 20; i++)
		if (t->build_id[i] != f->build_id[i])
			return "made for another kernel";
	for (i = 0; i < KASLR_CLASSES; i++) {
		UINT32 off = t->list[i].offset, count = t->list[i].count;

		if (!count)
			continue;
		if ((off & 3) || off < sizeof(*t) || off > f->table_bytes ||
		    count > (f->table_bytes - off) / 4)
			return "list outside of the table";
		list[n] = (const UINT32 *)(f->table + off);
		left[n] = count;
		id[n++] = i;
	}
	/* All lists together in ascending order: this finds unsorted ones,
	 * and places that overlap. */
	while (n) {
		UINT32 min = 0, at, bytes;

		for (i = 1; i < n; i++)
			if (*list[i] < *list[min])
				min = i;
		at = *list[min];
		bytes = place_bytes(id[min]);
		if (at < end)
			return "places not in order or overlapping";
		end = (UINT64)at + bytes;
		if (end > f->load_filesz)
			return "place outside of the image";
		if (!place_ok(id[min], image + at))
			return "unexpected value in the image";
		list[min]++;
		if (!--left[min]) {
			n--;
			list[min] = list[n];
			left[min] = left[n];
			id[min] = id[n];
		}
	}
	return NULL;
}

static void add32(UINT8 *image, const kaslr_table_t *t, UINT32 class,
		  UINT32 delta)
{
	const UINT32 *p =
		(const UINT32 *)((const UINT8 *)t + t->list[class].offset);
	const UINT32 *end = p + t->list[class].count;

	for (; delta && p < end; p++)
		put32(image + *p, get32(image + *p) + delta);
}

static void add64(UINT8 *image, const kaslr_table_t *t, UINT32 class,
		  UINT64 delta)
{
	const UINT32 *p =
		(const UINT32 *)((const UINT8 *)t + t->list[class].offset);
	const UINT32 *end = p + t->list[class].count;

	for (; delta && p < end; p++)
		put64(image + *p, get64(image + *p) + delta);
}

void kaslr_relocate(UINT8 *image, const kaslr_t *k)
{
	const kaslr_table_t *t = k->table;
	UINT64 delta;

	if (!t)
		return;
	delta = k->image_virt - t->link_image_base;
	add32(image, t, KASLR_IMAGE32, (UINT32)delta);
	add64(image, t, KASLR_IMAGE64, delta);
	add32(image, t, KASLR_IMAGE32_NEG, 0 - (UINT32)delta);
	add64(image, t, KASLR_PHYSMAP64, k->physmap_base - t->link_physmap_base);
	add64(image, t, KASLR_VMALLOC64, k->vmalloc_base - t->link_vmalloc_base);
	add64(image, t, KASLR_PAGEREF64, k->pageref_base - t->link_pageref_base);
}

/* ---- random numbers --------------------------------------------------------- */

static const UINT32 blake2s_iv[8] = {
	0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
	0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
};

static const UINT8 blake2s_sigma[10][16] = {
	{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
	{ 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
	{ 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
	{ 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
	{ 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
	{ 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
	{ 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
	{ 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
	{ 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
	{ 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

static UINT32 ror32(UINT32 v, int n)
{
	return (v >> n) | (v << (32 - n));
}

static void blake2s_block(UINT32 h[8], const UINT8 *block, UINT64 total,
			  int last)
{
	static const UINT8 column[8][4] = {
		{ 0, 4, 8, 12 },  { 1, 5, 9, 13 },  { 2, 6, 10, 14 },
		{ 3, 7, 11, 15 }, { 0, 5, 10, 15 }, { 1, 6, 11, 12 },
		{ 2, 7, 8, 13 },  { 3, 4, 9, 14 },
	};
	UINT32 v[16];
	int i, r;

	for (i = 0; i < 8; i++) {
		v[i] = h[i];
		v[i + 8] = blake2s_iv[i];
	}
	v[12] ^= (UINT32)total;
	v[13] ^= (UINT32)(total >> 32);
	if (last)
		v[14] = ~v[14];
	for (r = 0; r < 10; r++) {
		for (i = 0; i < 8; i++) {
			UINT32 *a = &v[column[i][0]], *b = &v[column[i][1]];
			UINT32 *c = &v[column[i][2]], *d = &v[column[i][3]];

			*a += *b + get32(block + 4 * blake2s_sigma[r][2 * i]);
			*d = ror32(*d ^ *a, 16);
			*c += *d;
			*b = ror32(*b ^ *c, 12);
			*a += *b + get32(block + 4 * blake2s_sigma[r][2 * i + 1]);
			*d = ror32(*d ^ *a, 8);
			*c += *d;
			*b = ror32(*b ^ *c, 7);
		}
	}
	for (i = 0; i < 8; i++)
		h[i] ^= v[i] ^ v[i + 8];
	wipe(v, sizeof(v));
}

void kaslr_blake2s(UINT8 out[32], const void *key, UINTN keylen,
		   const void *data, UINTN len)
{
	const UINT8 *p = data;
	UINT8 block[64];
	UINT64 total = 0;
	UINT32 h[8];
	UINTN i, n;

	for (i = 0; i < 8; i++)
		h[i] = blake2s_iv[i];
	h[0] ^= 0x01010000 ^ ((UINT32)keylen << 8) ^ 32;
	if (keylen) {
		for (i = 0; i < 64; i++)
			block[i] = i < keylen ? ((const UINT8 *)key)[i] : 0;
		total = 64;
		blake2s_block(h, block, total, !len);
	}
	while (len || !total) {
		n = len < 64 ? len : 64;
		for (i = 0; i < 64; i++)
			block[i] = i < n ? p[i] : 0;
		p += n;
		len -= n;
		total += n;
		blake2s_block(h, block, total, !len);
		if (!len)
			break;
	}
	for (i = 0; i < 8; i++)
		put32(out + 4 * i, h[i]);
	wipe(block, sizeof(block));
	wipe(h, sizeof(h));
}

UINT64 kaslr_rng_u64(kaslr_rng_t *r)
{
	UINT8 out[32];
	UINT64 v;

	r->counter++;
	kaslr_blake2s(out, r->key, 32, &r->counter, 8);
	v = get64(out);
	wipe(out, sizeof(out));
	return v;
}

UINT64 kaslr_rng_below(kaslr_rng_t *r, UINT64 n)
{
	/* The first 2^64 mod n numbers would come up once too often. */
	UINT64 skip = (0 - n) % n, v;
	int tries = 64;

	do {
		v = kaslr_rng_u64(r);
	} while (v < skip && --tries);
	return v % n;
}

/* ---- the choice --------------------------------------------------------------- */

/* The places in one region of the map: the first and how many. */
static UINT64 region_slots(const EFI_MEMORY_DESCRIPTOR *d, UINT64 bytes,
			   UINT64 lo, UINT64 hi, UINT64 *first)
{
	UINT64 start = d->PhysicalStart, end;

	if (d->Type != EfiConventionalMemory ||
	    (d->Attribute & (EFI_MEMORY_RUNTIME | EFI_MEMORY_SP)) ||
	    start >= hi)
		return 0;
	end = d->NumberOfPages < (hi - start) / 4096 ?
		      start + d->NumberOfPages * 4096 :
		      hi;
	if (start < lo)
		start = lo;
	start = (start + KASLR_2M - 1) & ~(KASLR_2M - 1);
	if (start >= end || end - start < bytes)
		return 0;
	*first = start;
	return (end - start - bytes) / KASLR_2M + 1;
}

#define for_each_region(d, map, size, step)                              \
	for (const UINT8 *_p = (map), *_end = _p + (size);               \
	     (step) >= sizeof(EFI_MEMORY_DESCRIPTOR) &&                  \
	     (UINTN)(_end - _p) >= (step) &&                             \
	     ((d) = (const EFI_MEMORY_DESCRIPTOR *)_p, 1); _p += (step))

UINT64 kaslr_slots(const VOID *map, UINTN map_size, UINTN desc_size,
		   UINT64 bytes, UINT64 lo, UINT64 hi)
{
	const EFI_MEMORY_DESCRIPTOR *d;
	UINT64 total = 0, first;

	for_each_region(d, map, map_size, desc_size)
		total += region_slots(d, bytes, lo, hi, &first);
	return total;
}

UINT64 kaslr_slot(const VOID *map, UINTN map_size, UINTN desc_size,
		  UINT64 bytes, UINT64 lo, UINT64 hi, UINT64 n)
{
	const EFI_MEMORY_DESCRIPTOR *d;
	UINT64 count, first = 0;

	for_each_region(d, map, map_size, desc_size) {
		count = region_slots(d, bytes, lo, hi, &first);
		if (n < count)
			return first + n * KASLR_2M;
		n -= count;
	}
	return 0;
}

UINT64 kaslr_slot_top(const VOID *map, UINTN map_size, UINTN desc_size,
		      UINT64 bytes, UINT64 lo, UINT64 hi)
{
	const EFI_MEMORY_DESCRIPTOR *d;
	UINT64 count, first = 0, top = 0;

	for_each_region(d, map, map_size, desc_size) {
		count = region_slots(d, bytes, lo, hi, &first);
		if (count && first + (count - 1) * KASLR_2M > top)
			top = first + (count - 1) * KASLR_2M;
	}
	return top;
}

/* Free memory below 4 GB. */
static UINT64 free_bytes(const VOID *map, UINTN map_size, UINTN desc_size)
{
	const EFI_MEMORY_DESCRIPTOR *d;
	UINT64 total = 0, pages;

	for_each_region(d, map, map_size, desc_size) {
		if (d->Type != EfiConventionalMemory ||
		    d->PhysicalStart >= KASLR_PHYS_MAX)
			continue;
		pages = (KASLR_PHYS_MAX - d->PhysicalStart) / 4096;
		if (pages > d->NumberOfPages)
			pages = d->NumberOfPages;
		total += pages * 4096;
	}
	return total;
}

void kaslr_regions(kaslr_t *k, UINT32 flags, kaslr_rng_t *r)
{
	static const UINT32 flag[3] = { KASLR_F_PHYSMAP, KASLR_F_VMALLOC,
					KASLR_F_PAGEREF };
	UINT64 base[4] = { KASLR_PHYSMAP_BASE, KASLR_VMALLOC_BASE,
			   KASLR_PAGEREF_BASE, KASLR_REGIONS_END };
	UINT64 size[3], pages, lo = KASLR_PHYSMAP_BASE;
	int i, j, n;

	/* 64 bytes for each page of the direct map */
	pages = (k->physmap_bytes / 4096 * 64 + KASLR_1G - 1) & ~(KASLR_1G - 1);
	k->pageref_bytes = pages > KASLR_1G ? pages : KASLR_1G;
	k->vmalloc_bytes = KASLR_VMALLOC_BYTES;
	/* At least 1 GB behind each region stays unmapped. */
	size[0] = k->physmap_bytes + KASLR_1G;
	size[1] = k->vmalloc_bytes + KASLR_1G;
	size[2] = k->pageref_bytes + KASLR_1G;

	for (i = 0; i < 3; i += n) {
		UINT64 used = 0, gap[3], room;

		/* neighbours that move share the room up to the next that
		 * does not */
		for (n = 0; i + n < 3 && (flags & flag[i + n]); n++)
			used += size[i + n];
		if (!n) {
			lo = base[i] + size[i];
			n = 1;
			continue;
		}
		if (lo > base[i + n] || base[i + n] - lo < used)
			continue; /* no room: they stay, up to the next fixed */
		room = (base[i + n] - lo - used) / KASLR_1G;
		/* n numbers in ascending order: what lies before each */
		for (j = 0; j < n; j++) {
			UINT64 v = kaslr_rng_below(r, room + 1);
			int at = j;

			for (; at && gap[at - 1] > v; at--)
				gap[at] = gap[at - 1];
			gap[at] = v;
		}
		for (j = 0; j < n; j++) {
			base[i + j] = lo + gap[j] * KASLR_1G;
			lo += size[i + j];
			k->flags |= flag[i + j];
		}
	}
	k->physmap_base = base[0];
	k->vmalloc_base = base[1];
	k->pageref_base = base[2];
}

/* ---- this machine --------------------------------------------------------------- */

#ifndef KASLR_FAKE_CPU
static void cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d)
{
	__asm__ volatile("cpuid"
			 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
			 : "a"(leaf), "c"(0));
}

static int rdseed64(UINT64 *v)
{
	UINT8 ok;

	__asm__ volatile("rdseed %0; setc %1" : "=r"(*v), "=qm"(ok) : : "cc");
	return ok;
}

static int rdrand64(UINT64 *v)
{
	UINT8 ok;

	__asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok) : : "cc");
	return ok;
}

static UINT64 rdtsc64(void)
{
	UINT32 lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((UINT64)hi << 32) | lo;
}
#endif

static int cpu_has_nx(void)
{
	UINT32 a, b, c, d;

	cpuid(0x80000000, &a, &b, &c, &d);
	if (a < 0x80000001)
		return 0;
	cpuid(0x80000001, &a, &b, &c, &d);
	return (d >> 20) & 1;
}

/* n numbers from one of the processor's generators.  Broken ones answer
 * with success and always the same number, mostly 0 or all ones. */
static int cpu_random(int (*get)(UINT64 *), UINT64 *out, int n)
{
	int i, tries, differ = 0;

	for (i = 0; i < n; i++) {
		for (tries = 0; tries < 10; tries++)
			if (get(&out[i]) && out[i] && ~out[i])
				break;
		if (tries == 10)
			return 0;
		if (i && out[i] != out[i - 1])
			differ = 1;
	}
	return differ;
}

/* The firmware's generator, where there is one. */
static int firmware_random(UINT8 *out, UINTN n)
{
	EFI_GUID guid = EFI_RNG_PROTOCOL_GUID;
	EFI_RNG_PROTOCOL *rng = NULL;
	UINTN i;

	if (EFI_ERROR(uefi_call_wrapper(BS->LocateProtocol, 3, &guid, NULL,
					(VOID **)&rng)) ||
	    !rng)
		return 0;
	if (EFI_ERROR(uefi_call_wrapper(rng->GetRNG, 4, rng, NULL, n, out)))
		return 0;
	for (i = 1; i < n; i++)
		if (out[i] != out[0])
			return 1;
	return 0;
}

typedef struct {
	UINT8 firmware[64];
	UINT64 seed[4];
	UINT64 rand[8];
	UINT64 tsc[32];
	EFI_TIME time;
	UINT8 build_id[20];
} entropy_t;

/* Everything that differs from start to start goes into the key; a bad
 * source among them does no harm.  Returns whether a good one was there. */
static int collect(kaslr_rng_t *r, const kaslr_t *k, BOOLEAN firmware)
{
	UINT32 a = 0, b = 0, c = 0, d = 0, max;
	entropy_t e;
	int good = 0, i;

	wipe(&e, sizeof(e));
	e.tsc[0] = rdtsc64();
	if (firmware)
		good |= firmware_random(e.firmware, sizeof(e.firmware));
	e.tsc[1] = rdtsc64();
	uefi_call_wrapper(RT->GetTime, 2, &e.time, NULL);
	cpuid(0, &max, &b, &c, &d);
	if (max >= 7) {
		cpuid(7, &a, &b, &c, &d);
		if (b & (1u << 18))
			good |= cpu_random(rdseed64, e.seed, 4);
	}
	cpuid(1, &a, &b, &c, &d);
	if (c & (1u << 30))
		good |= cpu_random(rdrand64, e.rand, 8);
	for (i = 0; i < 20; i++)
		e.build_id[i] = k->build_id[i];
	for (i = 2; i < 32; i++)
		e.tsc[i] = rdtsc64();
	kaslr_blake2s(r->key, NULL, 0, &e, sizeof(e));
	r->counter = 0;
	wipe(&e, sizeof(e));
	return good;
}

/* The firmware's memory map as it is now; to be freed.  NULL: none. */
static VOID *read_map(UINTN *map_size, UINTN *desc_size)
{
	EFI_STATUS status = EFI_BUFFER_TOO_SMALL;
	UINTN key, size;
	UINT32 version;
	VOID *map = NULL;
	int tries;

	for (tries = 0; tries < 4 && status == EFI_BUFFER_TOO_SMALL; tries++) {
		size = 0;
		status = uefi_call_wrapper(BS->GetMemoryMap, 5, &size, NULL,
					   &key, desc_size, &version);
		if (status != EFI_BUFFER_TOO_SMALL)
			return NULL;
		size += 8 * *desc_size;
		if (EFI_ERROR(uefi_call_wrapper(BS->AllocatePool, 3,
						EfiLoaderData, size, &map)))
			return NULL;
		status = uefi_call_wrapper(BS->GetMemoryMap, 5, &size, map,
					   &key, desc_size, &version);
		if (!EFI_ERROR(status)) {
			*map_size = size;
			return map;
		}
		uefi_call_wrapper(BS->FreePool, 1, map);
	}
	return NULL;
}

/* Allocate `bytes' at a place drawn from the free ones (top: at the highest,
 * if the firmware agrees).  0: not possible. */
static UINT64 allocate_slot(UINT64 bytes, UINT64 lo, EFI_MEMORY_TYPE type,
			    kaslr_rng_t *r, BOOLEAN top)
{
	UINT64 tried[16], total, slot = 0;
	UINTN map_size = 0, desc_size = 0;
	VOID *map = read_map(&map_size, &desc_size);
	int n = 0, draws, i;

	if (!map)
		return 0;
	total = kaslr_slots(map, map_size, desc_size, bytes, lo,
			    KASLR_PHYS_MAX);
	for (draws = 0; total && draws < 64 && n < 16; draws++) {
		EFI_PHYSICAL_ADDRESS addr;

		slot = top && !draws ?
			       kaslr_slot_top(map, map_size, desc_size, bytes,
					      lo, KASLR_PHYS_MAX) :
			       kaslr_slot(map, map_size, desc_size, bytes, lo,
					  KASLR_PHYS_MAX,
					  kaslr_rng_below(r, total));
		for (i = 0; i < n && tried[i] != slot; i++)
			;
		if (i < n)
			continue;
		addr = slot;
		if (!EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4,
						 AllocateAddress, type,
						 bytes / 4096, &addr))) {
			uefi_call_wrapper(BS->FreePool, 1, map);
			return slot;
		}
		tried[n++] = slot;
	}
	uefi_call_wrapper(BS->FreePool, 1, map);
	return 0;
}

/* The page-table pool and the window of the image. */
static void allocate_memory(kaslr_t *k, UINT32 want, kaslr_rng_t *r)
{
	UINTN map_size = 0, desc_size = 0;
	VOID *map = read_map(&map_size, &desc_size);
	UINT64 room, need = KASLR_SPARE_BYTES;

	if (!map)
		return;
	room = free_bytes(map, map_size, desc_size);
	uefi_call_wrapper(BS->FreePool, 1, map);
	if (want & (KASLR_F_IMAGE_PHYS | KASLR_F_IMAGE_2M))
		need += KASLR_IMAGE_BYTES;
	if ((want & KASLR_F_PT_POOL) && room >= need + KASLR_PT_POOL_BYTES) {
		k->pt_pool_phys = allocate_slot(KASLR_PT_POOL_BYTES,
						KASLR_PHYS_MIN, EfiLoaderData,
						r, TRUE);
		if (k->pt_pool_phys) {
			k->pt_pool_bytes = KASLR_PT_POOL_BYTES;
			k->flags |= KASLR_F_PT_POOL;
			need += KASLR_PT_POOL_BYTES;
		}
	}
	if (!(want & (KASLR_F_IMAGE_PHYS | KASLR_F_IMAGE_2M)) || room < need)
		return;
	k->image_phys = allocate_slot(KASLR_IMAGE_BYTES,
				      k->pt_pool_phys ? KASLR_PHYS_MIN :
							KASLR_PHYS_MIN_NO_POOL,
				      EfiLoaderCode, r,
				      !(want & KASLR_F_IMAGE_PHYS));
	if (k->image_phys)
		k->flags |= want & (KASLR_F_IMAGE_PHYS | KASLR_F_IMAGE_2M);
}

/* Without a window the image is allocated later, in one piece wherever the
 * firmware likes.  Give the pool back if it took the last piece for that. */
static void check_pool(kaslr_t *k)
{
	UINTN map_size = 0, desc_size = 0;
	UINT64 slots = 0;
	VOID *map;

	if (k->image_phys || !k->pt_pool_phys)
		return;
	map = read_map(&map_size, &desc_size);
	if (map) {
		slots = kaslr_slots(map, map_size, desc_size,
				    k->table->image_mem_bytes, KASLR_PHYS_MIN,
				    KASLR_PHYS_MAX);
		uefi_call_wrapper(BS->FreePool, 1, map);
	}
	if (slots)
		return;
	uefi_call_wrapper(BS->FreePages, 2, k->pt_pool_phys,
			  KASLR_PT_POOL_BYTES / 4096);
	k->pt_pool_phys = k->pt_pool_bytes = 0;
	k->flags &= ~KASLR_F_PT_POOL;
}

static void say(const char *what)
{
	bl_log("kaslr: ");
	bl_log(what);
	bl_log("\n");
	Print(L"Address randomisation: %a\r\n", what);
}

void kaslr_plan(kaslr_t *k, const UINT8 *file, UINT64 size,
		UINT64 physmap_bytes, BOOLEAN off)
{
	const char *wrong;
	kaslr_file_t f;
	kaslr_rng_t r;
	UINT32 want;
	int i;

	wipe(k, sizeof(*k));
	k->image_virt = KASLR_IMAGE_BASE;
	k->image_bytes = KASLR_IMAGE_BYTES;
	k->physmap_bytes = physmap_bytes;
	kaslr_regions(k, 0, NULL);
	kaslr_file(&f, file, size);
	for (i = 0; f.build_id && i < 20; i++)
		k->build_id[i] = f.build_id[i];

	/* The kernel's random numbers begin with these bytes, whatever
	 * becomes of the addresses. */
	if (collect(&r, k, f.table && !off))
		k->flags |= KASLR_F_ENTROPY;
	kaslr_blake2s(k->seed, r.key, 32, "seed 0", 6);
	kaslr_blake2s(k->seed + 32, r.key, 32, "seed 1", 6);

	if (off) {
		k->flags |= KASLR_F_OFF;
		say("off (nokaslr)");
	} else if (!f.table) {
		say("off, not known to this kernel");
	} else if ((wrong = kaslr_table_check(&f))) {
		say("off, the kernel's table is not right:");
		say(wrong);
	} else {
		k->table = (const kaslr_table_t *)f.table;
		want = k->table->flags;
		if ((want & KASLR_F_PHYSMAP_NX) && cpu_has_nx())
			k->flags |= KASLR_F_PHYSMAP_NX;
		allocate_memory(k, want, &r);
		check_pool(k);
		if (want & KASLR_F_IMAGE_VIRT) {
			k->image_virt +=
				kaslr_rng_below(&r, KASLR_IMAGE_SLOTS) *
				KASLR_2M;
			k->flags |= KASLR_F_IMAGE_VIRT;
		}
		kaslr_regions(k, want, &r);
		if (!want)
			say("off, not asked for by this kernel");
		else
			say(k->flags & KASLR_F_ENTROPY ?
				    "on" :
				    "on, without a hardware random generator");
	}
	wipe(&r, sizeof(r));
}
