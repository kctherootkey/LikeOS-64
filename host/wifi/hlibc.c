/* Libc-side helpers of the wireless compat layer harness.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <malloc.h>
#include <stddef.h>

size_t wl_host_usable_size(const void *p);

size_t wl_host_usable_size(const void *p)
{
	return malloc_usable_size((void *)p);
}
