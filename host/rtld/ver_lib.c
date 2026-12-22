/*
 * Symbol-version test libraries, one source built four ways:
 *   OLD  vf@@V1 only (what an older program was linked against)
 *   NEW  vf@V1 (hidden, old behaviour) and vf@@V2 (default); the static
 *        linker puts the hidden one first in the hash chain, a second copy
 *        has the two swapped (swap_ver_syms.py)
 *   UNV  no version information at all
 *   BAS  version information, but vf outside every named version (the
 *        object's base version); only vother is in V1
 *   MID  a library linked against OLD: calls vf through its PLT (lazy)
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#if defined(OLD)
int vf(void)
{
	return 1;
}
#elif defined(NEW)
int vf_v1(void)
{
	return 1;
}
int vf_v2(void)
{
	return 2;
}
__asm__(".symver vf_v1, vf@V1");
__asm__(".symver vf_v2, vf@@V2");
#elif defined(UNV)
int vf(void)
{
	return 3;
}
#elif defined(BAS)
int vf(void)
{
	return 4;
}
int vother(void)
{
	return 0;
}
#elif defined(MID)
int vf(void);
int mid_vf(void)
{
	return vf();
}
#else
#error variant
#endif
