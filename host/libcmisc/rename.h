/* Put in front of a source file of the C library that is built for the build
 * machine: its functions get names of their own, beside those of the build
 * machine's library.  The headers come first, because they may bind a function
 * to a symbol of another name, which the new name must not inherit.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIBCMISC_RENAME_H
#define LIBCMISC_RENAME_H

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

int lk_sscanf(const char *, const char *, ...);
int lk_vsscanf(const char *, const char *, va_list);
int lk_fscanf(FILE *, const char *, ...);
int lk_vfscanf(FILE *, const char *, va_list);
int lk_scanf(const char *, ...);
int lk_vscanf(const char *, va_list);
int lk_swscanf(const wchar_t *, const wchar_t *, ...);
int lk_vswscanf(const wchar_t *, const wchar_t *, va_list);
int lk_fwscanf(FILE *, const wchar_t *, ...);
int lk_vfwscanf(FILE *, const wchar_t *, va_list);
int lk_wscanf(const wchar_t *, ...);
int lk_vwscanf(const wchar_t *, va_list);

int lk_fwide(FILE *, int);
int lk_swprintf(wchar_t *, size_t, const wchar_t *, ...);
int lk_vswprintf(wchar_t *, size_t, const wchar_t *, va_list);
int lk_fwprintf(FILE *, const wchar_t *, ...);
int lk_vfwprintf(FILE *, const wchar_t *, va_list);
int lk_wprintf(const wchar_t *, ...);
int lk_vwprintf(const wchar_t *, va_list);

long lk_strtol(const char *, char **, int);
unsigned long lk_strtoul(const char *, char **, int);
long long lk_strtoll(const char *, char **, int);
unsigned long long lk_strtoull(const char *, char **, int);
intmax_t lk_strtoimax(const char *, char **, int);
uintmax_t lk_strtoumax(const char *, char **, int);
long lk_wcstol(const wchar_t *, wchar_t **, int);
unsigned long lk_wcstoul(const wchar_t *, wchar_t **, int);
long long lk_wcstoll(const wchar_t *, wchar_t **, int);
unsigned long long lk_wcstoull(const wchar_t *, wchar_t **, int);
intmax_t lk_wcstoimax(const wchar_t *, wchar_t **, int);
uintmax_t lk_wcstoumax(const wchar_t *, wchar_t **, int);
float lk_wcstof(const wchar_t *, wchar_t **);
double lk_wcstod(const wchar_t *, wchar_t **);
long double lk_wcstold(const wchar_t *, wchar_t **);

#ifdef LIBCMISC_RENAME
#define sscanf lk_sscanf
#define vsscanf lk_vsscanf
#define fscanf lk_fscanf
#define vfscanf lk_vfscanf
#define scanf lk_scanf
#define vscanf lk_vscanf
#define swscanf lk_swscanf
#define vswscanf lk_vswscanf
#define fwscanf lk_fwscanf
#define vfwscanf lk_vfwscanf
#define wscanf lk_wscanf
#define vwscanf lk_vwscanf
#define fwide lk_fwide
#define swprintf lk_swprintf
#define vswprintf lk_vswprintf
#define fwprintf lk_fwprintf
#define vfwprintf lk_vfwprintf
#define wprintf lk_wprintf
#define vwprintf lk_vwprintf
#define strtol lk_strtol
#define strtoul lk_strtoul
#define strtoll lk_strtoll
#define strtoull lk_strtoull
#define strtoimax lk_strtoimax
#define strtoumax lk_strtoumax
#define wcstol lk_wcstol
#define wcstoul lk_wcstoul
#define wcstoll lk_wcstoll
#define wcstoull lk_wcstoull
#define wcstoimax lk_wcstoimax
#define wcstoumax lk_wcstoumax
#define wcstof lk_wcstof
#define wcstod lk_wcstod
#define wcstold lk_wcstold
#endif

#endif
