/*
 * The kernel moved by the boot loader's own code against the kernel linked
 * at the new place by the linker; and tables that are damaged.
 *
 *   reloc same KERNEL OTHER IMAGE PHYSMAP VMALLOC PAGEREF
 *   reloc damage KERNEL
 *   reloc time KERNEL
 *   reloc pure			the functions that need no kernel
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "pure.h"
#include "../../boot/kaslr.c"

static void cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d)
{
	(void)leaf;
	*a = *b = *c = *d = 0;
}
static int rdseed64(UINT64 *v) { *v = 0; return 0; }
static int rdrand64(UINT64 *v) { *v = 0; return 0; }
static UINT64 rdtsc64(void)
{
	UINT32 lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((UINT64)hi << 32) | lo;
}

EFI_BOOT_SERVICES *BS;
EFI_RUNTIME_SERVICES *RT;
void bl_log(const char *s) { (void)s; }
UINTN Print(IN CONST CHAR16 *fmt, ...) { (void)fmt; return 0; }

static int bad;
#define CHECK(c, ...)                                         \
	do {                                                  \
		if (!(c)) {                                   \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                  \
			printf("\n");                         \
			if (++bad > 20)                       \
				exit(1);                      \
		}                                             \
	} while (0)

/* The build ID is made from the whole file: it differs. */
static int in_build_id(const kaslr_file_t *f, UINT64 at)
{
	UINT64 id = f->build_id - f->file - f->load_offset;

	return at >= id && at < id + 20;
}

static UINT8 *load_image(const kaslr_file_t *f)
{
	UINT8 *image = malloc(f->load_filesz);

	memcpy(image, f->file + f->load_offset, f->load_filesz);
	return image;
}

static void same(char **arg)
{
	kaslr_file_t a, b;
	UINT64 asize, bsize, i, moved = 0;
	UINT8 *af = read_file(arg[0], &asize), *bf = read_file(arg[1], &bsize);
	const char *wrong;
	kaslr_t k;
	UINT8 *image;

	kaslr_file(&a, af, asize);
	kaslr_file(&b, bf, bsize);
	CHECK(a.table && a.build_id && b.build_id, "parts of the file missing");
	wrong = kaslr_table_check(&a);
	CHECK(!wrong, "table refused: %s", wrong);
	if (bad)
		return;
	memset(&k, 0, sizeof(k));
	k.table = (const kaslr_table_t *)a.table;
	k.image_virt = strtoull(arg[2], NULL, 16);
	k.physmap_base = strtoull(arg[3], NULL, 16);
	k.vmalloc_base = strtoull(arg[4], NULL, 16);
	k.pageref_base = strtoull(arg[5], NULL, 16);
	CHECK(b.load_vaddr == k.image_virt && b.load_filesz == a.load_filesz &&
	      b.load_memsz == a.load_memsz, "the other kernel has another shape");
	if (bad)
		return;
	image = load_image(&a);
	kaslr_relocate(image, &k);
	for (i = 0; i < a.load_filesz; i++) {
		UINT8 x = image[i], y = b.file[b.load_offset + i];

		if (x != a.file[a.load_offset + i])
			moved++;
		if (!in_build_id(&a, i))
			CHECK(x == y, "image+%#llx: %02x, the linker has %02x",
			      (unsigned long long)i, x, y);
	}
	printf("  image %s: %llu bytes the same as from the linker, %llu changed by the table\n",
	       arg[2], (unsigned long long)a.load_filesz,
	       (unsigned long long)moved);
	free(image);
	free(af);
	free(bf);
}

/* What a damaged table must be refused for; `file' is changed back. */
static void refuse(UINT8 *file, UINT64 size, UINT64 at, const void *with,
		   UINT32 n, const char *why)
{
	UINT8 old[64];
	const char *wrong;
	kaslr_file_t f;

	memcpy(old, file + at, n);
	memcpy(file + at, with, n);
	kaslr_file(&f, file, size);
	wrong = f.table ? kaslr_table_check(&f) : "no table";
	CHECK(wrong && strstr(wrong, why), "expected \"%s\", got \"%s\"", why,
	      wrong ? wrong : "(accepted)");
	memcpy(file + at, old, n);
}

static void damage(const char *path)
{
	UINT64 size, t, i, l0, l1;
	UINT8 *file = read_file(path, &size);
	kaslr_table_t *h;
	kaslr_file_t f;
	UINT32 v, w[2], m, *list0, *list1;
	int accepted = 0;

	kaslr_file(&f, file, size);
	CHECK(f.table && !kaslr_table_check(&f), "not right to begin with");
	if (bad)
		return;
	t = f.table - file;
	h = (kaslr_table_t *)(file + t);
	l0 = t + h->list[0].offset;
	l1 = t + h->list[1].offset;
	list0 = (UINT32 *)(file + l0);
	list1 = (UINT32 *)(file + l1);
#define REFUSE(field, value, why)                                          \
	do {                                                               \
		__typeof__(h->field) _v = (value);                         \
		refuse(file, size, (UINT8 *)&h->field - file, &_v,         \
		       sizeof(_v), why);                                   \
	} while (0)
	REFUSE(magic, 0, "unknown table");
	REFUSE(version, 2, "unknown table");
	REFUSE(header_size, 132, "header");
	REFUSE(n_classes, 7, "header");
	REFUSE(link_image_base, h->link_image_base + 0x200000, "addresses");
	REFUSE(link_physmap_base, 0, "addresses");
	REFUSE(link_vmalloc_base, 1, "addresses");
	REFUSE(link_pageref_base, 2, "addresses");
	REFUSE(image_mem_bytes, h->image_mem_bytes + 1, "size");
	for (i = 0; i < 20; i++)
		REFUSE(build_id[i], h->build_id[i] ^ 1, "another kernel");
	REFUSE(list[0].count, 0xffffffff, "outside of the table");
	REFUSE(list[0].count, 0x40000001, "outside of the table");
	REFUSE(list[1].offset, 0xfffffffc, "outside of the table");
	REFUSE(list[1].offset, h->list[1].offset + 2, "outside of the table");
	REFUSE(list[1].offset, 8, "outside of the table");
	/* one more than there are: the next list, or the end of the table */
	REFUSE(list[1].count, (f.table_bytes - h->list[1].offset) / 4 + 1,
	       "outside of the table");

	m = h->list[0].count / 2;
	/* unsorted, twice, overlapping by a byte, across the lists */
	w[0] = list0[m + 1];
	w[1] = list0[m];
	refuse(file, size, l0 + 4 * m, w, 8, "order");
	v = list0[m];
	refuse(file, size, l0 + 4 * m + 4, &v, 4, "order");
	v = list0[m] + 3;
	refuse(file, size, l0 + 4 * m + 4, &v, 4, "order");
	v = list1[3] + 7;
	for (i = 0; i < h->list[0].count && list0[i] < list1[3]; i++)
		;
	if (i < h->list[0].count)
		refuse(file, size, l0 + 4 * i, &v, 4, "");
	/* past the file's part of the image */
	v = (UINT32)f.load_filesz - 3;
	refuse(file, size, l0 + 4 * (h->list[0].count - 1), &v, 4, "");
	v = (UINT32)f.load_filesz - 7;
	refuse(file, size, l1 + 4 * (h->list[1].count - 1), &v, 4, "");
	v = 0xffffffff;
	refuse(file, size, l1 + 4 * (h->list[1].count - 1), &v, 4, "outside of the image");
	/* a place that holds no address */
	v = 0x1234;
	refuse(file, size, f.load_offset + list0[m], &v, 4, "value");
	v = 0xfffffff0; /* would leave the top 2 GB */
	refuse(file, size, f.load_offset + list0[m], &v, 4, "value");
	refuse(file, size, f.load_offset + list1[3] + 4, &v, 4, "value");

	/* Anything at all: never outside of the file (the sanitizer looks). */
	for (i = 0; i < 300; i++) {
		UINT8 old[8], *at = file + (i & 1 ? t + rnd_below(136) :
					    i & 2 ? rnd_below(64 + 4 * 56) :
						    t + rnd_below(f.table_bytes - 8));
		kaslr_file_t g;

		memcpy(old, at, 8);
		at[rnd_below(4)] = (UINT8)rnd();
		kaslr_file(&g, file, i % 5 ? size : rnd_below(size));
		if (g.table && !kaslr_table_check(&g)) {
			UINT8 *image = load_image(&g);
			kaslr_t k;

			memset(&k, 0, sizeof(k));
			k.table = (const kaslr_table_t *)g.table;
			k.image_virt = KASLR_IMAGE_BASE + 5 * KASLR_2M;
			kaslr_relocate(image, &k);
			free(image);
			accepted++;
		}
		memcpy(at, old, 8);
	}
	printf("  damaged tables refused; 300 random changes, %d harmless ones accepted\n",
	       accepted);
	free(file);
}

static void timing(const char *path)
{
	UINT64 size, best_c = ~0ULL, best_r = ~0ULL, i, t0, t1, t2;
	UINT8 *file = read_file(path, &size), *image;
	const kaslr_table_t *h;
	kaslr_file_t f;
	kaslr_t k;

	kaslr_file(&f, file, size);
	h = (const kaslr_table_t *)f.table;
	image = load_image(&f);
	memset(&k, 0, sizeof(k));
	k.table = h;
	k.image_virt = KASLR_IMAGE_BASE + 5 * KASLR_2M;
	k.physmap_base = KASLR_PHYSMAP_BASE + KASLR_1G;
	k.vmalloc_base = KASLR_VMALLOC_BASE + KASLR_1G;
	k.pageref_base = KASLR_PAGEREF_BASE + KASLR_1G;
	for (i = 0; i < 20; i++) {
		t0 = rdtsc64();
		CHECK(!kaslr_table_check(&f), "table refused");
		t1 = rdtsc64();
		kaslr_relocate(image, &k);
		t2 = rdtsc64();
		if (t1 - t0 < best_c)
			best_c = t1 - t0;
		if (t2 - t1 < best_r)
			best_r = t2 - t1;
	}
	printf("  places: image %u + %u + %u, direct map %u, vmalloc %u, page array %u\n",
	       h->list[0].count, h->list[1].count, h->list[2].count,
	       h->list[3].count, h->list[4].count, h->list[5].count);
	printf("  table %llu KB of %llu KB; check %llu, relocate %llu thousand cycles\n",
	       (unsigned long long)f.table_bytes / 1024,
	       (unsigned long long)size / 1024,
	       (unsigned long long)best_c / 1000,
	       (unsigned long long)best_r / 1000);
	free(image);
	free(file);
}

/* ---- without a kernel ------------------------------------------------------ */

/* A hash of hashes over many lengths, to be compared with another
 * implementation (test-kreloc.sh asks Python). */
static void hashes(void)
{
	UINT8 in[300], key[32], out[32], all[32] = { 0 }, two[64];
	UINTN len, i;

	for (i = 0; i < sizeof(in); i++)
		in[i] = (UINT8)(i * 7 + 1);
	for (i = 0; i < 32; i++)
		key[i] = (UINT8)(200 - i);
	for (len = 0; len <= 300; len++) {
		kaslr_blake2s(out, key, len % 33, in, len);
		memcpy(two, all, 32);
		memcpy(two + 32, out, 32);
		kaslr_blake2s(all, NULL, 0, two, 64);
	}
	printf("blake2s ");
	for (i = 0; i < 32; i++)
		printf("%02x", all[i]);
	printf("\n");
}

/* chi-square over n boxes: about n, seldom more than n + 5 * sqrt(2n) */
static void even(const char *what, const UINT32 *box, UINT32 n, UINT64 draws)
{
	double want = (double)draws / n, x = 0, limit;
	UINT32 i;

	for (i = 0; i < n; i++)
		x += (box[i] - want) * (box[i] - want) / want;
	limit = n + 5;
	for (i = 1; i * i < 50 * n; i++)
		limit += 1; /* + 5 * sqrt(2n) */
	CHECK(x < limit, "%s: not even, chi-square %.0f for %u", what, x, n);
	printf("  %s: %u places, chi-square %.0f\n", what, n, x);
}

static void random_numbers(void)
{
	static UINT32 box[KASLR_IMAGE_SLOTS];
	kaslr_rng_t r;
	UINT64 i, n;

	memset(&r, 7, sizeof(r));
	for (i = 0; i < 200 * KASLR_IMAGE_SLOTS; i++)
		box[kaslr_rng_below(&r, KASLR_IMAGE_SLOTS)]++;
	even("virtual base of the image", box, KASLR_IMAGE_SLOTS,
	     200 * KASLR_IMAGE_SLOTS);
	CHECK(KASLR_IMAGE_SLOTS == 449, "%llu places",
	      (unsigned long long)KASLR_IMAGE_SLOTS);
	for (i = 0; i < 20000; i++) {
		n = rnd() >> rnd_below(64);
		n += !n;
		CHECK(kaslr_rng_below(&r, n) < n, "too high");
	}
}

/* The slot functions against a map in which every 4 KB page is asked. */
static void slots(void)
{
	enum { STEP = sizeof(EFI_MEMORY_DESCRIPTOR) + 8 };
	int round;

	for (round = 0; round < 400; round++) {
		UINT32 n = 1 + (UINT32)rnd_below(24), i;
		UINT8 *map = calloc(n, STEP);
		UINT64 bytes = (1 + rnd_below(20)) * KASLR_2M;
		UINT64 lo = rnd_below(64) * 0x100000, hi = 1ULL << 29;
		UINT64 at = rnd_below(3000) * 4096, total, want = 0, top = 0, k;

		for (i = 0; i < n; i++) {
			EFI_MEMORY_DESCRIPTOR *d =
				(EFI_MEMORY_DESCRIPTOR *)(map + i * STEP);
			UINT64 pages = rnd_below(4) ? rnd_below(30000) : 0, s, e;

			d->Type = rnd_below(4) ? EfiConventionalMemory :
						 (UINT32)rnd_below(15);
			d->Attribute = rnd_below(8) ? 15 : EFI_MEMORY_RUNTIME | 15;
			d->PhysicalStart = at;
			if (i == n - 1 && rnd_below(2))
				pages = ~0ULL >> rnd_below(13);
			d->NumberOfPages = pages;
			if (d->Type != EfiConventionalMemory ||
			    d->Attribute != 15) {
				at += (pages & 0xffff) * 4096;
				continue;
			}
			for (s = (at + KASLR_2M - 1) / KASLR_2M * KASLR_2M;
			     s + bytes <= hi; s += KASLR_2M) {
				e = s + bytes;
				if ((e - at + 4095) / 4096 > pages)
					break;
				if (s < lo)
					continue;
				CHECK(kaslr_slot(map, n * STEP, STEP, bytes, lo,
						 hi, want) == s,
				      "place %llu is wrong",
				      (unsigned long long)want);
				want++;
				if (s > top)
					top = s;
			}
			at += ((pages & 0xffff) + rnd_below(2) * rnd_below(900)) * 4096;
		}
		total = kaslr_slots(map, n * STEP, STEP, bytes, lo, hi);
		CHECK(total == want, "%llu places, expected %llu",
		      (unsigned long long)total, (unsigned long long)want);
		k = kaslr_slot_top(map, n * STEP, STEP, bytes, lo, hi);
		CHECK(k == top, "highest place %#llx, expected %#llx",
		      (unsigned long long)k, (unsigned long long)top);
		CHECK(!kaslr_slot(map, n * STEP, STEP, bytes, lo, hi, want),
		      "a place too many");
		free(map);
	}
}

static void regions(void)
{
	static UINT32 low[64], high[64];
	static const UINT64 fixed[3] = { KASLR_PHYSMAP_BASE, KASLR_VMALLOC_BASE,
					 KASLR_PAGEREF_BASE };
	UINT64 i, crossing = 0;
	kaslr_rng_t r;

	memset(&r, 9, sizeof(r));
	for (i = 0; i < 60000; i++) {
		UINT32 flags = i < 30000 ? 28 : (UINT32)rnd_below(8) << 2;
		UINT64 gb = i < 30000 ? 16 : rnd_below(4) ? 1 + rnd_below(512) :
							    1 + rnd_below(65536);
		UINT64 b[4], e[3];
		kaslr_t k;
		int j;

		memset(&k, 0, sizeof(k));
		k.physmap_bytes = gb * KASLR_1G;
		kaslr_regions(&k, flags, &r);
		b[0] = k.physmap_base, e[0] = b[0] + k.physmap_bytes;
		b[1] = k.vmalloc_base, e[1] = b[1] + k.vmalloc_bytes;
		b[2] = k.pageref_base, e[2] = b[2] + k.pageref_bytes;
		b[3] = KASLR_REGIONS_END;
		CHECK(b[0] >= KASLR_PHYSMAP_BASE, "too low");
		CHECK(k.vmalloc_bytes == 32ULL << 40, "vmalloc size");
		CHECK(k.pageref_bytes >= k.physmap_bytes / 64 &&
		      k.pageref_bytes >= KASLR_1G &&
		      k.pageref_bytes < k.physmap_bytes / 64 + 2 * KASLR_1G &&
		      !(k.pageref_bytes % KASLR_1G), "page array size");
		CHECK(k.flags == flags, "flags %x, not %x", k.flags, flags);
		for (j = 0; j < 3; j++) {
			CHECK(!(b[j] % KASLR_1G), "not on 1 GB");
			CHECK(e[j] > b[j] && e[j] + KASLR_1G <= b[j + 1],
			      "region %d overlaps the next, %llu GB", j,
			      (unsigned long long)gb);
			if (!(flags & (4 << j)))
				CHECK(b[j] == fixed[j], "moved without being asked");
		}
		if (i < 30000) {
			/* the lowest and the highest of three even numbers
			 * have a triangle of their own; halves are enough */
			low[(b[0] - KASLR_PHYSMAP_BASE) >> 41 & 63]++;
			high[(b[2] - KASLR_PHYSMAP_BASE) >> 41 & 63]++;
			if ((b[0] >> 39) != ((e[0] - 1) >> 39))
				crossing++;
		}
	}
	for (i = 0; i < 64; i++) {
		/* 84 TB of room in steps of 2 TB: all but the last few */
		if (i < 34)
			CHECK(low[i], "direct map never in part %llu",
			      (unsigned long long)i);
		if (i >= 24 && i < 57)
			CHECK(high[i], "page array never in part %llu",
			      (unsigned long long)i);
	}
	CHECK(low[0] > low[15] && low[15] > low[30], "not spread as intended");
	CHECK(crossing > 300, "%llu crossings",
	      (unsigned long long)crossing);
	printf("  regions: 60000 draws in order, apart, inside; %llu direct maps over two slots\n",
	       (unsigned long long)crossing);
}

int main(int argc, char **argv)
{
	if (argc == 8 && !strcmp(argv[1], "same"))
		same(argv + 2);
	else if (argc == 3 && !strcmp(argv[1], "damage"))
		damage(argv[2]);
	else if (argc == 3 && !strcmp(argv[1], "time"))
		timing(argv[2]);
	else if (argc == 2 && !strcmp(argv[1], "pure")) {
		hashes();
		random_numbers();
		slots();
		regions();
	} else
		return 2;
	return bad != 0;
}
