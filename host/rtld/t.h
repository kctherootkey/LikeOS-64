/*
 * Freestanding helpers for the loader test programs: they run on the build
 * host under the host-built copy of ld-likeos.so (see host/test-rtld.sh), with
 * no C library at all, so output, exit and the loader's interface are reached
 * directly.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef T_H
#define T_H

typedef unsigned long size_t;
typedef unsigned long uintptr_t;
typedef unsigned long long uint64_t;

#define NULL ((void *)0)

static inline long t_sys(long n, long a, long b, long c, long d, long e,
			 long f)
{
	long r;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	__asm__ volatile("syscall"
			 : "=a"(r)
			 : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8),
			   "r"(r9)
			 : "rcx", "r11", "memory");
	return r;
}

/* The host's call numbers: these programs run on the build host. */
#define H_WRITE 1
#define H_MMAP 9
#define H_MPROTECT 10
#define H_MUNMAP 11
#define H_EXIT_GROUP 231
#define H_FUTEX 202
#define H_CLONE 56

static inline size_t t_strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

static inline int t_strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

static inline void t_puts(const char *s)
{
	t_sys(H_WRITE, 1, (long)s, (long)t_strlen(s), 0, 0, 0);
}

static inline void t_putu(unsigned long v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		b[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	t_puts(b + i);
}

static int t_fails;

static inline void t_check(const char *what, int ok)
{
	t_puts(ok ? "  ok   " : "  FAIL ");
	t_puts(what);
	t_puts("\n");
	if (!ok)
		t_fails++;
}

static inline void t_exit(int code)
{
	t_sys(H_EXIT_GROUP, code, 0, 0, 0, 0, 0);
	__builtin_unreachable();
}

/* The loader's interface (the C library wraps these on LikeOS). */
#define RTLD_LAZY 0x0001
#define RTLD_NOW 0x0002
#define RTLD_NOLOAD 0x0004
#define RTLD_GLOBAL 0x0100
#define RTLD_LOCAL 0x0000
#define RTLD_NODELETE 0x1000
#define RTLD_DEFAULT ((void *)0)
#define RTLD_NEXT ((void *)-1)
void *_rtld_dlopen_from(const char *, int, const void *);
void *_rtld_dlsym_from(void *, const char *, const void *);
int _rtld_dlclose(void *);
char *_rtld_dlerror(void);
int _rtld_dladdr(const void *, const char **, void **, const char **, void **);
unsigned long _rtld_tls_size(void);
unsigned long _rtld_tls_align(void);
void _rtld_tls_init(void *);
void _rtld_tls_free(void *);

/* The program is the caller: tmain lives in it. */
#define t_dlopen(n, f) _rtld_dlopen_from((n), (f), (const void *)tmain)
#define t_dlsym(h, s) _rtld_dlsym_from((h), (s), (const void *)tmain)

/* Each program defines this; _start (start.S) calls it with argc, argv, envp
 * and exits with its result. */
int tmain(int argc, char **argv, char **envp);

#endif
