/*
 * TLS descriptors (-mtls-dialect=gnu2).  Built twice: linked by the program
 * (a static slice: the descriptor returns its argument) and opened with
 * dlopen (a dynamic module: the DTV path).  PFX keeps the two sets of names
 * apart so neither interposes on the other.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define NAME(x) CAT(PFX, x)

static __thread int local_v = 31;	/* module-relative descriptor */
__thread int NAME(dv) = 77;		/* symbol descriptor */
__thread long NAME(arr)[64] = { 1, 2, 3 };
extern __thread int missing_tls __attribute__((weak));
/* Used by the register check in tdesc_regs.S. */
__thread int NAME(dvx) __attribute__((visibility("hidden"))) = 1234;

int NAME(get)(void)
{
	return NAME(dv) + local_v + (int)NAME(arr)[2];
}

void NAME(set)(int v)
{
	NAME(dv) = v;
}

int NAME(missing_null)(void)
{
	return &missing_tls == 0;
}

int *NAME(dvx_addr)(void)
{
	return &NAME(dvx);
}
