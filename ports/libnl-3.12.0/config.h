/*
 * config.h - what libnl 3.12.0's configure would find on LikeOS.
 *
 * Stands in for the include/config.h configure writes from config.h.in
 * (Makefile.likeos puts this directory first on the include path, so the
 * library's "config.h" is this file).  Only the entries the library's code
 * reads matter; the rest follow the template for completeness.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_LIBNL_CONFIG_H
#define LIKEOS_LIBNL_CONFIG_H

/* pthreads are in the C library: the caches and the port allocator keep
 * their locks (DISABLE_PTHREADS stays undefined). */
#define HAVE_LIBPTHREAD 1

/* The C library has getprotobyname()/getprotobynumber() but not the
 * reentrant _r forms; libnl then uses the plain ones. */
#define HAVE_DECL_GETPROTOBYNAME_R 0
#define HAVE_DECL_GETPROTOBYNUMBER_R 0

/* No strerror_l(): nl_strerror_l() falls back to strerror(). */
/* #undef HAVE_STRERROR_L */

#define HAVE_DLFCN_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_WCHAR_H 1
#define STDC_HEADERS 1

/* configure's default (--enable-debug): the debug messages are compiled in
 * and printed only when the NLDBG environment variable asks for them. */
#define NL_DEBUG 1

#define PACKAGE "libnl"
#define PACKAGE_BUGREPORT ""
#define PACKAGE_NAME "libnl"
#define PACKAGE_STRING "libnl 3.12.0"
#define PACKAGE_TARNAME "libnl"
#define PACKAGE_URL "http://www.infradead.org/~tgr/libnl/"
#define PACKAGE_VERSION "3.12.0"
#define VERSION "3.12.0"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#endif /* LIKEOS_LIBNL_CONFIG_H */
