/*
 * Binding to an exported STT_GNU_IFUNC: the program's PLT (lazy and -z now
 * builds), its GOT (taking the address), the library's own calls, data
 * pointers, dlsym, and an IFUNC in the program itself (R_X86_64_IRELATIVE).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

int ifn(void);
int ifn_caller(void);
void *ifn_impl(void);
void *ifn_addr_here(void);
extern int (*ifn_ptr)(void);
extern int ifn_resolver_calls;

static int own_impl(void)
{
	return 7;
}

static int (*own_resolve(void))(void)
{
	return own_impl;
}

static int own_ifn(void) __attribute__((ifunc("own_resolve")));

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_ifunc\n");
	t_check("call through the program's PLT", ifn() == 41);
	t_check("the library's own call (PLT + IRELATIVE)",
		ifn_caller() == 41 + 43);
	t_check("address taken in the program is the implementation",
		(void *)ifn == ifn_impl());
	t_check("address taken in the library is the implementation",
		ifn_addr_here() == ifn_impl());
	t_check("data pointer to it", (void *)ifn_ptr == ifn_impl());
	void *h = t_dlopen("libifunc.so", RTLD_NOLOAD);
	t_check("dlsym gives the implementation",
		h && t_dlsym(h, "ifn") == ifn_impl());
	t_check("an IFUNC in the program itself", own_ifn() == 7);
	t_check("resolver ran", ifn_resolver_calls > 0);
	/* Lazily bound in a library opened later. */
	void *h2 = t_dlopen("libifuse.so", RTLD_LAZY);
	int (*use)(void) = h2 ? (int (*)(void))t_dlsym(h2, "ifuse") : NULL;
	t_check("lazy binding to it from a later library", use && use() == 42);
	return t_fails ? 1 : 0;
}
