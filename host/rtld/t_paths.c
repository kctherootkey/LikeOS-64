/*
 * DT_RPATH / DT_RUNPATH / LD_LIBRARY_PATH / $ORIGIN.
 *
 * Built twice: t_rpath (DT_RPATH $ORIGIN/../rp:$ORIGIN/../pa:$ORIGIN/../${LIB}/x)
 * and t_runpath (DT_RUNPATH $ORIGIN/../ru:$ORIGIN/../pa).  The runner passes
 * LD_LIBRARY_PATH=<tmp>/pb.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

#ifdef RPATH_BUILD
int rp1_val(void);
int tok_val(void);
#else
int ru1_val(void);
int ru1_try(void);
#endif

typedef int (*fn_t)(void);

static __attribute__((unused)) int call(void *h, const char *sym)
{
	fn_t f = h ? (fn_t)t_dlsym(h, sym) : NULL;
	return f ? f() : -1;
}

static __attribute__((unused)) int ends_with(const char *s, const char *suf)
{
	size_t a = t_strlen(s), b = t_strlen(suf);
	return a >= b && !t_strcmp(s + a - b, suf);
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
#ifdef RPATH_BUILD
	t_puts("t_rpath\n");
	/* librp1 is in rp (the program's RPATH); it needs librp2, also in rp,
	 * and has no paths of its own: found through the RPATH chain. */
	t_check("DT_NEEDED found through the program's RPATH", rp1_val() == 1);
	t_check("its own dependency found through the inherited RPATH",
		t_dlopen("librp2.so", RTLD_NOLOAD) != NULL);
	t_check("DT_NEEDED with $ORIGIN in its name", tok_val() == 7);
	/* RPATH beats LD_LIBRARY_PATH: pa/libprec returns 1, pb/libprec 2. */
	t_check("DT_RPATH searched before LD_LIBRARY_PATH",
		call(t_dlopen("libprec.so", RTLD_NOW), "prec_which") == 1);
	t_check("${LIB} expanded in DT_RPATH",
		call(t_dlopen("libx.so", RTLD_NOW), "x_val") == 3);
	{
		const char *fn = NULL, *sn = NULL;
		void *fb = NULL, *sa = NULL;
		int ok = _rtld_dladdr((void *)rp1_val, &fn, &fb, &sn, &sa);
		t_check("dladdr names the library by absolute path",
			ok && fn && fn[0] == '/' &&
				ends_with(fn, "/rp/librp1.so"));
	}
	/* A library opened by absolute path finds its own dependency through
	 * its DT_RUNPATH ${ORIGIN}/sub. */
	{
		char path[512];
		const char *base = argv[0];
		size_t n = t_strlen(base), k = 0;
		/* argv[0] is <tmp>/bin/t_rpath */
		while (n && base[n - 1] != '/')
			n--;
		for (size_t i = 0; i < n && k < sizeof(path) - 32; i++)
			path[k++] = base[i];
		const char *rest = "../dl/libdl1.so";
		for (size_t i = 0; rest[i]; i++)
			path[k++] = rest[i];
		path[k] = 0;
		t_check("absolute dlopen, dependency via its ${ORIGIN} RUNPATH",
			call(t_dlopen(path, RTLD_NOW), "dl1_val") == 12);
		t_check("relative dlopen by path matches the loaded object",
			t_dlopen("dl/libdl1.so", RTLD_NOW) ==
				t_dlopen("libdl1.so", RTLD_NOLOAD));
	}
	t_check("unknown $TOKEN in a path refused",
		t_dlopen("$NOSUCH/libnever.so", RTLD_NOW) == NULL &&
			_rtld_dlerror() != NULL);
#else
	t_puts("t_runpath\n");
	t_check("DT_NEEDED found through the program's RUNPATH",
		ru1_val() == 1);
	/* libru1 has no paths: the program's RUNPATH is not used for its
	 * lookups, so libru2 (in ru) is not found from there... */
	t_check("RUNPATH not inherited by dependencies",
		ru1_try() == 0 && t_dlopen("libru2.so", RTLD_NOLOAD) == NULL);
	/* ...while libru1b's own RUNPATH ${ORIGIN}/sub found libru3. */
	t_check("a dependency's own ${ORIGIN} RUNPATH",
		t_dlopen("libru3.so", RTLD_NOLOAD) != NULL);
	/* LD_LIBRARY_PATH beats RUNPATH: pb/libprec (2) over pa/libprec (1). */
	t_check("LD_LIBRARY_PATH searched before DT_RUNPATH",
		call(t_dlopen("libprec.so", RTLD_NOW), "prec_which") == 2);
#endif
	t_check("a package's library found through its link",
		call(t_dlopen("libpkg1.so.1", RTLD_NOW), "pkg1_val") == 21);
	t_check("RTLD_NOLOAD of an unloaded library loads nothing",
		t_dlopen("libnever.so", RTLD_NOLOAD) == NULL);
	return t_fails ? 1 : 0;
}
