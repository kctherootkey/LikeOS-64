/*
 * libru1 for t_runpath: no search paths of its own.  ru1_try opens libru2,
 * which sits next to it in a directory only the program's DT_RUNPATH names:
 * a DT_RUNPATH applies to the object's own lookups only, so this must fail.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
void *_rtld_dlopen_from(const char *, int, const void *);

int ru1_val(void)
{
	return 1;
}

int ru1_try(void)
{
	return _rtld_dlopen_from("libru2.so", 2, (const void *)ru1_try) !=
	       (void *)0;
}
