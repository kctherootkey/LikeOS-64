/*
 * LikeOS boot loader -- address randomisation of the kernel.
 *
 * The kernel is linked for fixed addresses.  A table in its file (made by
 * host/kreloc.py) names every place that holds an absolute address, so the
 * loader can move the image, and the regions of the kernel's address space,
 * to addresses drawn at each start.  The table also says what the kernel can
 * take; nothing else is changed.  Without a table, with a damaged one, or
 * with the word "nokaslr" on the command line the kernel starts at the
 * addresses it was linked for.
 *
 * kaslr_plan() decides and allocates, kaslr_relocate() changes the loaded
 * image, bootloader.c builds the page tables.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_BOOT_KASLR_H
#define LIKEOS_BOOT_KASLR_H

#include "bootcommon.h"

/* ---- the table in the kernel file ---------------------------------------- */

#define KASLR_PT_TABLE 0x6C6B0001u /* p_type of its program header */
#define KASLR_TABLE_MAGIC 0x31434F4C45524B4CULL /* "LKRELOC1" */
#define KASLR_TABLE_VERSION 1

/* The kinds of places; each list is sorted. */
enum {
	KASLR_IMAGE32, /* 32 bit, sign-extended, += distance of the image */
	KASLR_IMAGE64, /* 64 bit, the same */
	KASLR_IMAGE32_NEG, /* 32 bit, -= distance of the image */
	KASLR_PHYSMAP64, /* 64 bit, += distance of the direct map */
	KASLR_VMALLOC64, /* the same of the vmalloc area */
	KASLR_PAGEREF64, /* the same of the page array */
	KASLR_CLASSES
};

typedef struct {
	UINT64 magic;
	UINT32 header_size;
	UINT32 version;
	UINT32 flags; /* KASLR_F_*: what the kernel can take */
	UINT32 n_classes;
	UINT64 link_image_base;
	UINT64 link_physmap_base;
	UINT64 link_vmalloc_base;
	UINT64 link_pageref_base;
	UINT64 image_mem_bytes;
	UINT8 build_id[20];
	UINT8 pad[4];
	struct {
		UINT32 count;
		UINT32 offset; /* of UINT32[count], from the header */
	} list[KASLR_CLASSES];
} kaslr_table_t;

#define KASLR_F_IMAGE_VIRT 1u /* virtual base of the image */
#define KASLR_F_IMAGE_PHYS 2u /* physical base of the image */
#define KASLR_F_PHYSMAP 4u /* base of the direct map */
#define KASLR_F_VMALLOC 8u /* base of the vmalloc area */
#define KASLR_F_PAGEREF 16u /* base of the page array */
#define KASLR_F_IMAGE_2M 32u /* image mapped with 2 MB pages */
#define KASLR_F_PT_POOL 64u /* page-table pool taken from boot_info */
#define KASLR_F_PHYSMAP_NX 128u /* direct map no-execute */
/* only in boot_info */
#define KASLR_F_ENTROPY (1u << 30) /* from the firmware or the processor */
#define KASLR_F_OFF (1u << 31) /* switched off by "nokaslr" */

/* ---- the places ----------------------------------------------------------- */

#define KASLR_IMAGE_BASE 0xFFFFFFFF80000000ULL
#define KASLR_PHYSMAP_BASE 0xFFFF880000000000ULL
#define KASLR_VMALLOC_BASE 0xFFFFC90000000000ULL
#define KASLR_PAGEREF_BASE 0xFFFFEA0000000000ULL
#define KASLR_REGIONS_END 0xFFFFFC0000000000ULL

#define KASLR_2M 0x200000ULL
#define KASLR_1G 0x40000000ULL
#define KASLR_IMAGE_RANGE KASLR_1G /* the image's window lies in the first */
#define KASLR_IMAGE_BYTES (128ULL << 20) /* size of the window */
#define KASLR_IMAGE_SLOTS \
	((KASLR_IMAGE_RANGE - KASLR_IMAGE_BYTES) / KASLR_2M + 1)
#define KASLR_VMALLOC_BYTES (32ULL << 40)
#define KASLR_PT_POOL_BYTES (48ULL << 20)

/* Physical memory below stays free for the loader's own page tables. */
#define KASLR_PHYS_MIN (32ULL << 20)
/* A kernel that was not given a page-table pool takes the memory between
 * 32 and 80 MB for it without asking. */
#define KASLR_PHYS_MIN_NO_POOL (80ULL << 20)
#define KASLR_PHYS_MAX 0x100000000ULL /* the identity map of the start */
/* What must stay free for the rest of the start. */
#define KASLR_SPARE_BYTES (16ULL << 20)

typedef struct {
	UINT32 flags; /* KASLR_F_*: what is in force */
	UINT64 image_virt;
	UINT64 image_phys; /* window allocated here; 0: allocate as always */
	UINT64 image_bytes;
	UINT64 physmap_base;
	UINT64 physmap_bytes;
	UINT64 vmalloc_base;
	UINT64 vmalloc_bytes;
	UINT64 pageref_base;
	UINT64 pageref_bytes;
	UINT64 pt_pool_phys; /* 0: none */
	UINT64 pt_pool_bytes;
	UINT8 seed[64]; /* random bytes for the kernel */
	UINT8 build_id[20]; /* of the kernel, zero without one */
	const kaslr_table_t *table; /* checked, NULL: do not relocate */
} kaslr_t;

/* ---- the kernel file ------------------------------------------------------- */

typedef struct {
	const UINT8 *file;
	UINT64 load_offset; /* the one PT_LOAD */
	UINT64 load_vaddr;
	UINT64 load_filesz;
	UINT64 load_memsz;
	UINT32 load_count;
	const UINT8 *build_id; /* 20 bytes or NULL */
	const UINT8 *table; /* NULL: none */
	UINT64 table_bytes;
} kaslr_file_t;

/* Find the parts of the kernel file; nothing outside of it is touched. */
void kaslr_file(kaslr_file_t *f, const UINT8 *file, UINT64 size);
/* Check the table against the image in the file.  NULL when all of it is
 * right, else what is wrong with it. */
const char *kaslr_table_check(const kaslr_file_t *f);
/* Move the loaded image (at `image') to the places in `k'. */
void kaslr_relocate(UINT8 *image, const kaslr_t *k);

/* ---- random numbers --------------------------------------------------------- */

/* BLAKE2s with a 32-byte result; key of 0 to 32 bytes. */
void kaslr_blake2s(UINT8 out[32], const void *key, UINTN keylen,
		   const void *data, UINTN len);

typedef struct {
	UINT8 key[32];
	UINT64 counter;
} kaslr_rng_t;

UINT64 kaslr_rng_u64(kaslr_rng_t *r);
/* 0 ... n - 1, each as likely as the others; n > 0. */
UINT64 kaslr_rng_below(kaslr_rng_t *r, UINT64 n);

/* ---- the choice --------------------------------------------------------------- */

/* The places `bytes' of free memory can begin at: steps of 2 MB, inside one
 * free region of the firmware's map and inside [lo, hi). */
UINT64 kaslr_slots(const VOID *map, UINTN map_size, UINTN desc_size,
		   UINT64 bytes, UINT64 lo, UINT64 hi);
/* The n-th of them, and the highest; 0: there is none. */
UINT64 kaslr_slot(const VOID *map, UINTN map_size, UINTN desc_size,
		  UINT64 bytes, UINT64 lo, UINT64 hi, UINT64 n);
UINT64 kaslr_slot_top(const VOID *map, UINTN map_size, UINTN desc_size,
		      UINT64 bytes, UINT64 lo, UINT64 hi);
/* The bases of direct map, vmalloc area and page array for a direct map of
 * k->physmap_bytes; those named in `flags' are drawn, the others stay. */
void kaslr_regions(kaslr_t *k, UINT32 flags, kaslr_rng_t *r);

/* Everything above for this start: read the kernel file, collect
 * randomness, choose, allocate.  Never fails: what is not possible stays as
 * it is without randomisation. */
void kaslr_plan(kaslr_t *k, const UINT8 *file, UINT64 size,
		UINT64 physmap_bytes, BOOLEAN off);

#endif /* LIKEOS_BOOT_KASLR_H */
