/*
 * Libraries for the symbol-scope tests (t_scope.c), selected by -D:
 *   LA    defines shared_sym
 *   PROBE uses shared_sym weakly; PROBE names its probe function
 *   LDEP  defines dep_sym
 *   LP    needs libldep (lazily bound call)
 *   NX    defines nx (what RTLD_NEXT from the program must find)
 *   RES   a plain library for the address-reservation test
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifdef LA
int shared_sym(void)
{
	return 11;
}
#endif
#ifdef PROBE
extern int shared_sym(void) __attribute__((weak));
int PROBE(void)
{
	return shared_sym ? shared_sym() : -1;
}
#endif
#ifdef LDEP
int dep_sym(void)
{
	return 5;
}
#endif
#ifdef LP
int dep_sym(void);
int lp_call(void)
{
	return dep_sym() + 1;
}
#endif
#ifdef NX
int nx(void)
{
	return 2;
}
#endif
#ifdef RES
int res_val(void)
{
	return 99;
}
#endif
