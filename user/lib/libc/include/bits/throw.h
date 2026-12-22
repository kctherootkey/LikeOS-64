/*
 * bits/throw.h - __THROW, the exception specification of the C library's
 * functions in C++.
 *
 * INTERNAL: include <sys/cdefs.h>, <stdlib.h> or <malloc.h>, not this file.
 *
 * __THROW marks a C library function that never throws.  In C++ that is
 * part of the function's type, so code that redeclares or defines such a
 * function has to spell it the same way, or the two declarations conflict.
 * It is `noexcept' there (`throw()' before C++11), and nothing in C.
 *
 * The functions a program may replace with its own carry it: the allocator
 * family of <stdlib.h> and <malloc.h> (malloc, free, calloc, realloc,
 * aligned_alloc, posix_memalign, memalign, valloc, pvalloc,
 * malloc_usable_size, mallinfo ...).  An allocator shim that defines them
 * with __THROW, as C++ allocators do, then matches these declarations.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _BITS_THROW_H
#define _BITS_THROW_H

#ifndef __THROW
# if defined __cplusplus && __cplusplus >= 201103L
#  define __THROW   noexcept (true)
# elif defined __cplusplus
#  define __THROW   throw ()
# else
#  define __THROW
# endif
#endif

#endif /* _BITS_THROW_H */
