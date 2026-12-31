/*
 * boot/kaslr.c on the PC.  The including file says what the processor and
 * the firmware answer.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_KASLR_PURE_H
#define HOST_KASLR_PURE_H

#include <efi.h>
#include <efilib.h>

/* Called as the C functions they are here. */
#undef uefi_call_wrapper
#define uefi_call_wrapper(func, va_num, ...) (func)(__VA_ARGS__)

#define KASLR_FAKE_CPU
static void cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d);
static int rdseed64(UINT64 *v);
static int rdrand64(UINT64 *v);
static UINT64 rdtsc64(void);

/* The C library, without its headers: they and the firmware's disagree. */
int printf(const char *, ...);
int snprintf(char *, unsigned long, const char *, ...);
void *malloc(unsigned long);
void *calloc(unsigned long, unsigned long);
void free(void *);
void exit(int) __attribute__((noreturn));
int memcmp(const void *, const void *, unsigned long);
void *memcpy(void *, const void *, unsigned long);
void *memmove(void *, const void *, unsigned long);
void *memset(void *, int, unsigned long);
int strcmp(const char *, const char *);
char *strstr(const char *, const char *);
unsigned long strlen(const char *);
unsigned long long strtoull(const char *, char **, int);
void *fopen(const char *, const char *);
unsigned long fread(void *, unsigned long, unsigned long, void *);
int fseek(void *, long, int);
long ftell(void *);
int fclose(void *);

static inline UINT8 *read_file(const char *path, UINT64 *size)
{
	void *f = fopen(path, "rb");
	UINT8 *p;

	if (!f) {
		printf("cannot open %s\n", path);
		exit(2);
	}
	fseek(f, 0, 2);
	*size = ftell(f);
	fseek(f, 0, 0);
	p = malloc(*size + 1);
	if (fread(p, 1, *size, f) != *size)
		exit(2);
	fclose(f);
	return p;
}

/* A small generator: the same numbers in every run. */
static UINT64 rnd_state = 88172645463325252ULL;

static inline UINT64 rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state * 0x2545F4914F6CDD1DULL;
}

static inline UINT64 rnd_below(UINT64 n)
{
	return (rnd() >> 11) % n;
}

#endif
