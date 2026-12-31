/*
 * A library opened later must never be placed over an address range the
 * program reserved, even when that range is exactly where the next library
 * would have gone.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

#define SENTINEL (1UL << 30)

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_reserve\n");
	/* PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE, where the kernel
	 * places what comes next. */
	long r = t_sys(H_MMAP, 0, (long)SENTINEL, 0, 0x22 | 0x4000, -1, 0);
	t_check("sentinel reservation at the next address", r > 0);
	if (r <= 0)
		return 1;
	unsigned long top = (unsigned long)r;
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
	/* A second one, too (the range is still taken). */
	void *h2 = t_dlopen("libla.so", RTLD_NOW);
	void *g = h2 ? t_dlsym(h2, "shared_sym") : NULL;
	t_check("second library also outside it",
		g && ((unsigned long)g < top ||
		      (unsigned long)g >= top + SENTINEL) &&
			*(volatile unsigned long *)top == 0x5e471ae1UL);
	return t_fails ? 1 : 0;
}
