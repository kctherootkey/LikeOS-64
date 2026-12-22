/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _STDLIB_H
#define _STDLIB_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <bits/throw.h>
/* alloca() is available after <stdlib.h>, as it is on the BSDs and on
 * GNU systems: decades of ported code (Mesa's c99_alloca.h among them)
 * relies on exactly that and never includes <alloca.h> itself. */
#include <alloca.h>

/* Longest multibyte character: four bytes, the most UTF-8 uses.  MB_CUR_MAX is
 * the same constant rather than a locale-dependent call because there is one
 * encoding here; code that sizes a buffer with it gets the right answer
 * whichever it uses.  MB_LEN_MAX is also in <limits.h>, with the same value. */
#define MB_CUR_MAX  4
#ifndef MB_LEN_MAX
#define MB_LEN_MAX  4
#endif

/* Multibyte conversions.  The C standard puts mbtowc/wctomb/mbstowcs/wcstombs
 * here as well as in <wchar.h>; the shared declaration lives in one place so
 * the two headers cannot disagree. */
#include <bits/multibyte.h>

// Memory allocation
void* malloc(size_t size) __THROW;
void* calloc(size_t nmemb, size_t size) __THROW;
void* realloc(void* ptr, size_t size) __THROW;
void free(void* ptr) __THROW;
void* aligned_alloc(size_t alignment, size_t size) __THROW;
int posix_memalign(void** memptr, size_t alignment, size_t size) __THROW;

// String conversion
int atoi(const char* nptr);
long atol(const char* nptr);
long long atoll(const char* nptr);
long strtol(const char* nptr, char** endptr, int base);
unsigned long strtoul(const char* nptr, char** endptr, int base);
long long strtoll(const char* nptr, char** endptr, int base);
unsigned long long strtoull(const char* nptr, char** endptr, int base);
double strtod(const char* nptr, char** endptr);
float strtof(const char* nptr, char** endptr);
long double strtold(const char* nptr, char** endptr);
/* The same in a given locale (<locale.h>'s locale_t, spelled as the struct
 * so this header need not pull <locale.h> in).  Every locale here has '.'
 * as its radix character. */
#include <bits/locale_t.h>
double strtod_l(const char* nptr, char** endptr, locale_t loc);
float strtof_l(const char* nptr, char** endptr, locale_t loc);
long double strtold_l(const char* nptr, char** endptr, locale_t loc);
long strtol_l(const char* nptr, char** endptr, int base, locale_t loc);
unsigned long strtoul_l(const char* nptr, char** endptr, int base, locale_t loc);
long long strtoll_l(const char* nptr, char** endptr, int base, locale_t loc);
unsigned long long strtoull_l(const char* nptr, char** endptr, int base,
                              locale_t loc);
double atof(const char* nptr);

// Process control
void exit(int status) __attribute__((noreturn));
/*
 * C99 7.20.4.4: terminate without running atexit handlers, C++ static
 * destructors or stream flushes.  The same thing _exit(2) does, and named
 * separately because _exit is POSIX and this is the C standard's spelling --
 * code that includes only <stdlib.h> is entitled to find it here.
 */
void _Exit(int status) __attribute__((noreturn));
void abort(void) __attribute__((noreturn));

// Environment
char* getenv(const char* name);
/* getenv() that answers NULL in a set-user-ID/set-group-ID process. */
char* secure_getenv(const char* name);
/* realloc(ptr, nmemb * size) with the multiplication checked for overflow. */
void* reallocarray(void* ptr, size_t nmemb, size_t size) __THROW;
int system(const char *command);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
int clearenv(void);
int putenv(char* string);

/* Iterate all environment variables (the entries of `environ').
 * Call with *cookie = 0 to start; returns name/value pairs.  The name is a
 * per-thread copy valid until this thread's next call; the value points
 * into the entry.  Returns 0 when no more variables. */
int env_iter(int *cookie, const char **name, const char **value);
/* Return count of environment variables */
int env_count(void);

/* Make envp[] the environment (called by _start before main) */
void __libc_init_environ(char **envp);

// Path utilities
char* realpath(const char* path, char* resolved_path);

// Utilities
int abs(int n);
long labs(long n);

/* Quotient and remainder together; both truncate toward zero. */
typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;
typedef struct { long long quot, rem; } lldiv_t;

long long llabs(long long j);
/* intmax_t comes from <stdint.h>, which is where it is defined; do not
 * redeclare it here. */
#include <stdint.h>
intmax_t imaxabs(intmax_t j);
div_t   div(int num, int den);
ldiv_t  ldiv(long num, long den);
lldiv_t lldiv(long long num, long long den);
/* Pseudo-random numbers.  rand() and random() share one generator (the
 * degree-31 additive-feedback one), so seeding either affects both.  Not for
 * anything security-related — use getrandom() for that. */
#define RAND_MAX 2147483647

int   rand(void);
void  srand(unsigned int seed);
int   rand_r(unsigned int* seedp);

/* The SVID 48-bit generator.  A different, independently-seeded sequence from
 * rand()/random() above -- seeding one does not affect the other.
 *
 * The e/n/j variants take the caller's own state and are reentrant; the plain
 * names share one global state and are not. */
double drand48(void);
long   lrand48(void);
long   mrand48(void);
double erand48(unsigned short xsubi[3]);
long   nrand48(unsigned short xsubi[3]);
long   jrand48(unsigned short xsubi[3]);
void   srand48(long seed);
unsigned short* seed48(unsigned short seed16v[3]);
void   lcong48(unsigned short param[7]);
long  random(void);
void  srandom(unsigned int seed);
char* initstate(unsigned int seed, char* state, size_t size);
char* setstate(char* state);

void qsort(void* base, size_t nmemb, size_t size, int (*compar)(const void*, const void*));
void qsort_r(void* base, size_t nmemb, size_t size,
             int (*compar)(const void*, const void*, void*), void* arg);
void* bsearch(const void* key, const void* base, size_t nmemb, size_t size, int (*compar)(const void*, const void*));
int mkstemp(char* templ);
int mkstemps(char* templ, int suffixlen);
int mkostemp(char* templ, int oflags);
int mkostemps(char* templ, int suffixlen, int oflags);
char* mktemp(char* templ);
char* mkdtemp(char* templ);

/* Pseudo-terminals.
 *
 * <stdlib.h> is where POSIX.1-2008 puts these -- an odd home for them, but the
 * standard one, and it is where portable code and every configure script goes
 * looking.  They are also visible through <unistd.h>, which is where this tree
 * has always found them.
 *
 * posix_openpt() opens a new master and returns its descriptor; grantpt() sets
 * the owner and permissions of the slave; unlockpt() releases it; ptsname()
 * gives the slave's path (in a static buffer, so ptsname_r() for anything with
 * threads).  <util.h> has openpty() and forkpty(), which are these four and a
 * fork wrapped up.  ptsname_r() is not POSIX; it is the reentrant form
 * everybody implements. */
int posix_openpt(int flags);
int grantpt(int fd);
int unlockpt(int fd);
char* ptsname(int fd);
int   ptsname_r(int fd, char* buf, size_t buflen);

/* System load averages over the last 1, 5 and 15 minutes.  Returns the number
 * of values actually stored (at most 3), or -1 on failure.  Declared here
 * because that is where both BSD and glibc put it. */
int getloadavg(double loadavg[], int nelem);

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

/* atexit / at_quick_exit */
int atexit(void (*func)(void));
int at_quick_exit(void (*func)(void));
void quick_exit(int status);

#ifdef __cplusplus
}
#endif

#endif
