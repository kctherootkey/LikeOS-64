/*
 * Symbol versioning: a versioned reference binds to that version even when a
 * hidden older definition of the same name comes first in the hash chain;
 * unversioned references and dlsym get the default version; dlvsym gets
 * exactly the version asked for, hidden ones included; a library without
 * version information satisfies a versioned reference, and so does a
 * definition outside every named version of one that has versions.  Built
 * lazy and immediate, against the old, the new and the unversioned
 * library.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

typedef int (*fn_t)(void);
int vf(void);
#ifdef WANT_MID
int mid_vf(void);
#endif
void *_rtld_dlvsym_from(void *, const char *, const char *, const void *);
#define t_dlvsym(h, s, v) _rtld_dlvsym_from((h), (s), (v), (const void *)tmain)

static fn_t sym(void *p)
{
	return (fn_t)p;
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts(NAME "\n");

	t_check("call binds to the version the program was linked against",
		vf() == EXPECT);
	fn_t addr = vf;
	t_check("address binds to the same definition", addr() == EXPECT);
#ifdef WANT_MID
	t_check("library's lazy call binds to its linked version (V1)",
		mid_vf() == 1);
#endif
#if defined(RUN_BASE)
	t_check("dlsym finds a definition outside every named version",
		sym(t_dlsym(RTLD_DEFAULT, "vf")) &&
			sym(t_dlsym(RTLD_DEFAULT, "vf"))() == 4);
	t_check("dlvsym does not take it for version V1",
		t_dlvsym(RTLD_DEFAULT, "vf", "V1") == NULL);
#elif defined(RUN_UNV)
	t_check("dlvsym on an unversioned object ignores the version",
		sym(t_dlvsym(RTLD_DEFAULT, "vf", "V2")) &&
			sym(t_dlvsym(RTLD_DEFAULT, "vf", "V2"))() == 3);
#else
	fn_t d = sym(t_dlsym(RTLD_DEFAULT, "vf"));
	t_check("dlsym returns the default version", d && d() == 2);
	fn_t v1 = sym(t_dlvsym(RTLD_DEFAULT, "vf", "V1"));
	t_check("dlvsym V1 returns the hidden version", v1 && v1() == 1);
	fn_t v2 = sym(t_dlvsym(RTLD_DEFAULT, "vf", "V2"));
	t_check("dlvsym V2 returns the default version", v2 && v2() == 2);
	t_check("dlvsym of an unknown version fails",
		t_dlvsym(RTLD_DEFAULT, "vf", "V9") == NULL);
	void *h = t_dlopen("libver.so", RTLD_NOW | RTLD_NOLOAD);
	fn_t hv1 = sym(h ? t_dlvsym(h, "vf", "V1") : NULL);
	t_check("dlvsym on a handle", hv1 && hv1() == 1);
	t_check("dlvsym and the bound address agree",
		EXPECT != 1 || hv1 == addr);
#endif
	return t_fails ? 1 : 0;
}
