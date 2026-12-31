/*
 * What the two halves of the test of the kernel's first memory code tell each
 * other: loader.c runs the boot loader, kernel.c the kernel behind it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef HOST_KERNMAP_START_H
#define HOST_KERNMAP_START_H

typedef unsigned long long u64;

struct start_piece { /* of the firmware's memory map at the end */
	u64 start, end;
	unsigned type;
	int runtime;
};

struct start_state {
	u64 cr3, cr4, efer;
	void *boot_info;
	u64 image_virt; /* real addresses, not those of this process */
	u64 physmap_base, vmalloc_base, pageref_base;
	unsigned flags; /* what the loader did */
	u64 stack; /* the firmware's, end of its pages; 0: none */
	u64 stack_bytes;
	u64 ram_end, fb, fb_size;
	u64 kernel_bytes; /* the image, with bss */
	const struct start_piece *pieces;
	unsigned n_pieces;
};

/* All physical memory, from address 0 on, is one file. */
#define PHYS_FILE_BYTES (4ULL << 40)
int phys_file(void);

/* Machine `id' started with a kernel that can do `can' (KASLR_F_*).  0: the
 * loader gave up. */
int loader_start(u64 id, unsigned can, struct start_state *s);
/* Use this kernel file from now on, not made-up ones. */
void loader_kernel(const char *path);

#endif
