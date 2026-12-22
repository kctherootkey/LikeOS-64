/*
 * LD_PRELOAD: run once without it (the program's library defines pl_fn) and
 * once with a preloaded object defining it too, which must then come first,
 * for the program's own calls and for dlsym alike.  argv[1] is the value the
 * winning definition returns.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

int pl_fn(void);

int tmain(int argc, char **argv, char **envp)
{
	int want = argc > 1 ? argv[1][0] - '0' : 1;
	int (*viadl)(void) = (int (*)(void))t_dlsym(RTLD_DEFAULT, "pl_fn");

	(void)envp;
	t_puts("t_preload ");
	t_putu((unsigned long)want);
	t_puts("\n");
	t_check("the program's call binds to the right definition",
		pl_fn() == want);
	t_check("dlsym(RTLD_DEFAULT) finds the same one",
		viadl && viadl() == want);
	return t_fails ? 1 : 0;
}
