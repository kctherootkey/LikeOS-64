/*
 * One TLS module of many (t_tls.c): built once per N, odd N with TLS
 * descriptors (-mtls-dialect=gnu2), even N with __tls_get_addr.  The pointer
 * initialiser needs a relocation inside .tdata, so a block copied from an
 * unrelocated image would be caught.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
static int target;
__thread int tv = N;
__thread int *tptr = &target;
__thread char pad[N * 8 + 1];

int tm_get(void)
{
	return tv;
}

void tm_set(int v)
{
	tv = v;
	pad[N * 8] = (char)v;
}

int tm_ptr_ok(void)
{
	return tptr == &target;
}
