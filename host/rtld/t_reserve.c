/*
 * A library opened later must never be placed over an address range the
 * program reserved, even when that range starts exactly where the loader
 * would put the next library.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

struct phdr {
	unsigned int p_type, p_flags;
	unsigned long p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};
struct phdr_info {
	unsigned long dlpi_addr;
	const char *dlpi_name;
	const struct phdr *dlpi_phdr;
	unsigned short dlpi_phnum;
	unsigned long long dlpi_adds, dlpi_subs;
	size_t dlpi_tls_modid;
	void *dlpi_tls_data;
};
int _rtld_iterate_phdr(int (*cb)(struct phdr_info *, size_t, void *), void *);

#define LIB_BASE 0x200000000000UL /* the host build's library area */
#define SENTINEL (1UL << 30)

static int top_cb(struct phdr_info *i, size_t sz, void *data)
{
	unsigned long *top = data;
	(void)sz;
	for (int k = 0; k < i->dlpi_phnum; k++) {
		const struct phdr *p = &i->dlpi_phdr[k];
		if (p->p_type != 1)
			continue;
		unsigned long e = (i->dlpi_addr + p->p_vaddr + p->p_memsz +
				   4095) & ~4095UL;
		if (i->dlpi_addr >= LIB_BASE && e > *top)
			*top = e;
	}
	return 0;
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_reserve\n");
	unsigned long top = LIB_BASE;
	_rtld_iterate_phdr(top_cb, &top);
	/* PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE|
	 * MAP_FIXED_NOREPLACE at the next library address. */
	long r = t_sys(H_MMAP, (long)top, (long)SENTINEL, 0,
		       0x22 | 0x4000 | 0x100000, -1, 0);
	t_check("sentinel reservation at the next library address",
		r == (long)top);
	if (r != (long)top)
		return 1;
	t_sys(H_MPROTECT, (long)top, 4096, 3, 0, 0, 0);
	*(volatile unsigned long *)top = 0x5e471ae1UL;

	void *h = t_dlopen("libres.so", RTLD_NOW);
	int (*f)(void) = h ? (int (*)(void))t_dlsym(h, "res_val") : NULL;
	t_check("library opened", f && f() == 99);
	t_check("reservation intact",
		*(volatile unsigned long *)top == 0x5e471ae1UL);
	unsigned long a = (unsigned long)f;
	t_check("library placed outside it",
		f && (a < top || a >= top + SENTINEL));
	/* A second one, too (the preferred address is still taken). */
	void *h2 = t_dlopen("libla.so", RTLD_NOW);
	void *g = h2 ? t_dlsym(h2, "shared_sym") : NULL;
	t_check("second library also outside it",
		g && ((unsigned long)g < top ||
		      (unsigned long)g >= top + SENTINEL) &&
			*(volatile unsigned long *)top == 0x5e471ae1UL);
	return t_fails ? 1 : 0;
}
