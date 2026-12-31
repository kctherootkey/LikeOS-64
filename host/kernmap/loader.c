/*
 * The boot loader on the made-up firmware of host/kaslr/boot.c, up to the
 * jump into the kernel.  Physical memory is a file here, so that the kernel's
 * page tables can be followed afterwards.  See test-kernel-boot-mm.sh.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <signal.h>
#include <setjmp.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <ucontext.h>
#include "start.h"

int ftruncate(int, long);

static int phys_fd = -1;

int phys_file(void)
{
	return phys_fd;
}

/* The firmware's memory, at its place in the file. */
static void *phys_mmap(void *at, unsigned long bytes, int prot)
{
	if (phys_fd < 0)
		phys_fd = memfd_create("phys", 0);
	/* the first piece: power on */
	if ((u64)at == 0x10000 &&
	    (ftruncate(phys_fd, 0) || ftruncate(phys_fd, PHYS_FILE_BYTES)))
		return MAP_FAILED;
	return mmap(at, bytes, prot, MAP_SHARED | MAP_FIXED | MAP_NORESERVE,
		    phys_fd, (long)at);
}

#define mmap(at, bytes, prot, flags, fd, offset) \
	((void)(flags), (void)(fd), phys_mmap(at, bytes, prot))
#define main boot_main
#include "../kaslr/boot.c"
#undef main
#undef mmap

static int real_kernel;

#ifndef OLD_LOADER
void loader_kernel(const char *path)
{
	kaslr_file_t f;
	const UINT32 *h;
	UINT32 c;

	kfile = read_file(path, &kfile_size);
	kaslr_file(&f, kfile, kfile_size);
	if (!f.table) {
		printf("%s has no relocation table\n", path);
		exit(1);
	}
	h = (const UINT32 *)f.table;
	k_offset = f.load_offset;
	k_filesz = f.load_filesz;
	k_memsz = f.load_memsz;
	k_entry = *(UINT64 *)(kfile + 24) - 0xFFFFFFFF80000000;
	for (c = 0; c < 6; c++) {
		k_count[c] = h[22 + 2 * c];
		k_list[c] = (UINT32 *)(f.table + h[23 + 2 * c]);
	}
	real_kernel = 1;
}

static void set_can(unsigned can)
{
	kaslr_file_t f;

	kaslr_file(&f, kfile, kfile_size);
	((UINT32 *)f.table)[4] = can;
}
#else
/* (that loader knows nothing of a relocation table) */
void loader_kernel(const char *path)
{
	const UINT8 *ph;

	kfile = read_file(path, &kfile_size);
	ph = kfile + *(UINT64 *)(kfile + 32);
	while (*(const UINT32 *)ph != 1) /* PT_LOAD */
		ph += *(UINT16 *)(kfile + 54);
	k_offset = *(const UINT64 *)(ph + 8);
	k_filesz = *(const UINT64 *)(ph + 32);
	k_memsz = *(const UINT64 *)(ph + 40);
	k_entry = *(UINT64 *)(kfile + 24) - 0xFFFFFFFF80000000;
	real_kernel = 1;
}
#endif

/* The image fits into one place only, and that is the lowest free memory. */
static void one_place(void)
{
	tighten(0);
	n_mem--; /* the program itself, and the free memory before it */
	mem[n_mem - 1].pages = WINDOW / PG;
	region_add(EfiConventionalMemory, 300 * MB,
		   (330 + rnd_below(60)) * MB, RAM);
	region_add(EfiLoaderCode, SELF, SELF + SELF_BYTES, RAM);
	run.ram_end = SELF + SELF_BYTES;
}

int loader_start(u64 id, unsigned can, struct start_state *s)
{
	static struct start_piece pieces[16384];
	static UINT8 other_stack[65536];
	stack_t ss = { .ss_sp = other_stack, .ss_size = sizeof(other_stack) };
	struct sigaction sa;
	EFI_PHYSICAL_ADDRESS stack = 0;
	int table = id % 16 != 5;
	UINT32 i;

	sigaltstack(&ss, NULL);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	power_on(id, 1, can);
	run.nokaslr = id % 16 == 3;
	if (!real_kernel) {
		make_kernel(table, can);
		/* room for code, constants and data on pages of their own */
		k_memsz = (k_filesz + 2 * MB - 1) / (2 * MB) * 2 * MB +
			  4 * MB + 40 + rnd_below(60 * MB);
		*(UINT64 *)(kfile + 64 + 40) = k_memsz;
#ifndef OLD_LOADER
		if (table) {
			kaslr_file_t f;

			kaslr_file(&f, kfile, kfile_size);
			((UINT64 *)f.table)[7] = k_memsz;
		}
#endif
	}
#ifndef OLD_LOADER
	if (real_kernel)
		set_can(can);
#endif
	if (id % 16 == 7)
		one_place();
	memset(s, 0, sizeof(*s));
	s->stack_bytes = 24 * PG;
	if (!EFI_ERROR(pages_any(4 * GB, 24, EfiBootServicesData, &stack)))
		s->stack = stack + s->stack_bytes;
	if (!start())
		return 0;

	s->cr3 = cpu.cr3;
	s->cr4 = cpu.cr4;
	s->efer = cpu.efer;
	s->boot_info = (void *)cpu.rdi;
	s->image_virt = 0xFFFFFFFF80000000;
	s->physmap_base = 0xFFFF880000000000;
	s->vmalloc_base = 0xFFFFC90000000000;
	s->pageref_base = 0xFFFFEA0000000000;
#ifndef OLD_LOADER
	s->image_virt = g_boot_info.image_virt;
	s->physmap_base = g_boot_info.physmap_base;
	s->vmalloc_base = g_boot_info.vmalloc_base;
	s->pageref_base = g_boot_info.pageref_base;
	s->flags = g_boot_info.kaslr_flags;
#endif
	s->ram_end = run.ram_end;
	s->fb = run.fb;
	s->fb_size = run.fb ? run.fb_size : 0;
	s->kernel_bytes = k_memsz;
	for (i = 0; i < n_mem; i++) {
		pieces[i].start = mem[i].start;
		pieces[i].end = mem[i].start + mem[i].pages * PG;
		pieces[i].type = mem[i].type;
		pieces[i].runtime = !!(mem[i].attr & EFI_MEMORY_RUNTIME);
	}
	s->pieces = pieces;
	s->n_pieces = n_mem;
	return !bad;
}
