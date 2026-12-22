/*
 * DT_RELR in a library and in the program.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

int l_check(void);
int p_check(void);

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_relr\n");
	t_check("RELR relocations of a library", l_check() == 0);
	t_check("RELR relocations of the program", p_check() == 0);
	void *h = t_dlopen("librelr2.so", RTLD_NOW);
	int (*c)(void) = h ? (int (*)(void))t_dlsym(h, "d_check") : NULL;
	t_check("RELR relocations of a dlopen'd library", c && c() == 0);
	return t_fails ? 1 : 0;
}
