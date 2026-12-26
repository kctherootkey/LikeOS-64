// The C library's side of the test: files, memory, output.
//
// Copyright (C) 2026 The LikeOS Project

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int shim_quiet;

int kprintf(const char *fmt, ...)
{
	va_list ap;
	int n = 0;

	if (shim_quiet)
		return 0;
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

void shim_say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
}

int kvsnprintf(char *b, size_t n, const char *fmt, va_list ap)
{
	return vsnprintf(b, n, fmt, ap);
}

int ksnprintf(char *b, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(b, n, fmt, ap);
	va_end(ap);
	return r;
}

void *kalloc(size_t n) { return malloc(n); }
void *kcalloc(size_t n, size_t s) { return calloc(n, s); }
void kfree(void *p) { free(p); }
void *krealloc(void *p, size_t n) { return realloc(p, n); }
void *kmemcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *kmemset(void *d, int c, size_t n) { return memset(d, c, n); }
int kmemcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t kstrlen(const char *s) { return strlen(s); }
int kstrcmp(const char *a, const char *b) { return strcmp(a, b); }
int kstrncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }

/* res/firmware stands in for /lib/firmware */
int firmware_request(const char *name, void **data, size_t *len)
{
	char path[512];
	FILE *f;
	long n;

	snprintf(path, sizeof(path), "res/firmware/%s", name);
	f = fopen(path, "rb");
	if (!f)
		return -ENOENT;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	rewind(f);
	*data = malloc((size_t)n);
	if (fread(*data, 1, (size_t)n, f) != (size_t)n)
		abort();
	fclose(f);
	*len = (size_t)n;
	return 0;
}

void firmware_release(void *data) { free(data); }

/* The n-th file of a directory below res/firmware, sorted by name. */
const char *shim_file(const char *dir, int n)
{
	static struct dirent **list;
	static int count = -1;

	if (count < 0) {
		char path[512];

		snprintf(path, sizeof(path), "res/firmware/%s", dir);
		count = scandir(path, &list, NULL, alphasort);
	}
	return n < count ? list[n]->d_name : NULL;
}
void snd_udelay(unsigned us) { (void)us; }

void *shim_aligned(size_t n)
{
	return aligned_alloc(4096, (n + 4095) & ~(size_t)4095);
}

void shim_free(void *p) { free(p); }
