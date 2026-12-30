/*
 * LikeOS dlfcn.c - Dynamic linking API wrappers
 *
 * These thin wrappers call into ld-likeos.so's exported symbols.
 * When a dynamically linked program is loaded, the runtime linker
 * (ld-likeos.so) is already mapped into the process and its symbols
 * are available via the GOT/PLT.
 *
 * The _rtld_* functions are provided by ld-likeos.so with default
 * visibility, so they appear in the global symbol scope.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dlfcn.h>
#include <link.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Declarations of the runtime linker functions */
/* `caller' is an address in the calling object: a relative name is searched
 * along that object's DT_RPATH/DT_RUNPATH, and RTLD_NEXT/RTLD_DEFAULT are
 * relative to it. */
extern void *_rtld_dlopen_from(const char *filename, int flags,
			       const void *caller);
extern void *_rtld_dlsym_from(void *handle, const char *symbol,
			      const void *caller);
extern void *_rtld_dlvsym_from(void *handle, const char *symbol,
			       const char *version, const void *caller);
extern int _rtld_dlclose(void *handle);
extern char *_rtld_dlerror(void);
extern int _rtld_find_object(void *addr, struct dl_find_object *result);
extern int _rtld_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *),
			      void *data);
extern int _rtld_dladdr(const void *addr, const char **fname, void **fbase,
			const char **sname, void **saddr);
extern int _rtld_dlinfo(void *handle, int request, void *arg);
extern void _rtld_lock(void);
extern void _rtld_unlock(void);

/* dlerror() is per thread, as in every other implementation: the message
 * describes THIS thread's last dlopen/dlsym/dlclose.  The loader keeps one
 * process-wide buffer that every call clears on entry, so the wrappers below
 * hold the loader lock around the call and the fetch of its outcome, and
 * keep the result here.  Without this a thread whose dlsym had just failed
 * could see dlerror() return NULL because another thread resolved a symbol
 * in between -- and GLib's g_module_symbol() reads "NULL symbol, no error"
 * as success, which is how GStreamer's start-up came to call a null
 * function pointer in the web process. */
/* The usual message fits the buffer inline; one naming a library by a long
 * path goes to a per-thread heap copy instead of being cut short. */
#define DL_ERROR_MAX 256
static __thread char dl_error_inline[DL_ERROR_MAX];
static __thread char *dl_error_heap;
static __thread size_t dl_error_heap_cap;
static __thread char *dl_error_buf;
static __thread int dl_error_set;

static void dl_capture_error(void)
{
	const char *m = _rtld_dlerror();
	size_t n = 0;

	if (!m) {
		dl_error_set = 0;
		return;
	}
	while (m[n])
		n++;
	dl_error_buf = dl_error_inline;
	if (n >= DL_ERROR_MAX) {
		if (n + 1 > dl_error_heap_cap) {
			char *b = realloc(dl_error_heap, n + 1);
			if (b) {
				dl_error_heap = b;
				dl_error_heap_cap = n + 1;
			}
		}
		if (n + 1 <= dl_error_heap_cap)
			dl_error_buf = dl_error_heap;
		else
			n = DL_ERROR_MAX - 1; /* no memory: the start of it */
	}
	memcpy(dl_error_buf, m, n);
	dl_error_buf[n] = '\0';
	dl_error_set = 1;
}

__attribute__((noinline)) void *dlopen(const char *filename, int flags)
{
	const void *caller = __builtin_return_address(0);
	_rtld_lock();
	void *r = _rtld_dlopen_from(filename, flags, caller);
	dl_capture_error();
	_rtld_unlock();
	return r;
}

static void *dlsym_from(void *handle, const char *symbol, const void *caller)
{
	_rtld_lock();
	void *r = _rtld_dlsym_from(handle, symbol, caller);
	dl_capture_error();
	_rtld_unlock();
	return r;
}

__attribute__((noinline)) void *dlsym(void *handle, const char *symbol)
{
	return dlsym_from(handle, symbol, __builtin_return_address(0));
}

int dlclose(void *handle)
{
	_rtld_lock();
	int r = _rtld_dlclose(handle);
	dl_capture_error();
	_rtld_unlock();
	return r;
}

/* This thread's last message, once: the next call answers NULL, as the
 * interface specifies. */
char *dlerror(void)
{
	if (!dl_error_set)
		return NULL;
	dl_error_set = 0;
	return dl_error_buf;
}

int dladdr(const void *addr, Dl_info *info)
{
	if (!info)
		return 0;
	info->dli_fname = NULL;
	info->dli_fbase = NULL;
	info->dli_sname = NULL;
	info->dli_saddr = NULL;
	/* Unlike the rest of this file, a failure here is not an error to
	 * report: dladdr() returns zero for an address that belongs to no
	 * object, and callers use it as the question rather than as an
	 * assertion.  dlerror() is deliberately left alone. */
	return _rtld_dladdr(addr, &info->dli_fname, &info->dli_fbase,
			    &info->dli_sname, &info->dli_saddr);
}

int dlinfo(void *handle, int request, void *arg)
{
	_rtld_lock();
	int r = _rtld_dlinfo(handle, request, arg);
	dl_capture_error();
	_rtld_unlock();
	return r;
}

int dl_iterate_phdr(int (*callback)(struct dl_phdr_info *info, size_t size,
				    void *data),
		    void *data)
{
	return _rtld_iterate_phdr(callback, data);
}

int _dl_find_object(void *address, struct dl_find_object *result)
{
	return _rtld_find_object(address, result);
}

/* The definition of exactly that version of the symbol (a hidden one, such
 * as an old ABI kept beside the default, included). */
__attribute__((noinline)) void *dlvsym(void *handle, const char *symbol,
					const char *version)
{
	const void *caller = __builtin_return_address(0);
	_rtld_lock();
	void *r = _rtld_dlvsym_from(handle, symbol, version, caller);
	dl_capture_error();
	_rtld_unlock();
	return r;
}
