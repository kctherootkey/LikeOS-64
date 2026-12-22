/*
 * backtrace, backtrace_symbols, backtrace_symbols_fd (<execinfo.h>).
 *
 * The unwinder is the program's: _Unwind_Backtrace is a weak symbol and
 * comes from whatever C++ runtime the program carries (libgcc's or
 * libunwind), so this library does not need one of its own.  Without it the
 * frame-pointer chain is followed instead, and only while every frame lies
 * inside the thread's own stack (or the alternate signal stack it started
 * on), so a frame without a frame pointer ends the walk instead of sending it
 * through arbitrary memory.  Whether the unwinder itself is safe to use from a
 * signal handler is the unwinder's matter (its first call may allocate).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <execinfo.h>
#include <elf.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include "../pthread/pthread_internal.h"

/* ---- Unwinding ----------------------------------------------------------- */

struct _Unwind_Context;
typedef int (*unwind_trace_fn)(struct _Unwind_Context *, void *);
extern int _Unwind_Backtrace(unwind_trace_fn, void *) __attribute__((weak));
extern uintptr_t _Unwind_GetIP(struct _Unwind_Context *) __attribute__((weak));

#define URC_NO_REASON 0
#define URC_END_OF_STACK 5

struct bt_state {
	void **buf;
	int size;
	int n;
	int skip; /* frames still to drop: backtrace() itself */
};

static int bt_step(struct _Unwind_Context *ctx, void *arg)
{
	struct bt_state *st = arg;
	uintptr_t ip = _Unwind_GetIP(ctx);

	if (st->skip > 0) {
		st->skip--;
		return URC_NO_REASON;
	}
	if (!ip || st->n >= st->size)
		return URC_END_OF_STACK;
	st->buf[st->n++] = (void *)ip;
	return URC_NO_REASON;
}

extern Elf64_auxv_t *__libc_auxv;

/* The bounds of the calling thread's own stack: [*lo, *hi).  For a thread
 * this library created, the stack above its guard area up to its control
 * block.  For the initial thread, up to the auxiliary vector the kernel put at
 * the top of its stack, and down as far as the part the kernel always maps at
 * exec (2 MiB) -- deeper frames exist, but where the region really ends is
 * not known here.  0 if unknown. */
#define MAIN_STACK_SURE (2UL * 1024 * 1024)

static int thread_stack(uintptr_t *lo, uintptr_t *hi)
{
	struct __pthread *tcb = __pthread_self();

	if (tcb && tcb->stack_base) {
		*lo = (uintptr_t)tcb->stack_base + tcb->guard_size;
		*hi = (uintptr_t)tcb;
		return 1;
	}
	*hi = (uintptr_t)__libc_auxv;
	if (!*hi)
		return 0;
	*lo = *hi > MAIN_STACK_SURE ? *hi - MAIN_STACK_SURE : 0;
	return 1;
}

/* Follow the frame-pointer chain from `fp', the frame of backtrace() itself
 * ([fp] is the caller's frame, [fp + 8] the return address into it).
 *
 * Only memory known to be mapped is read: the region `fp' is in -- the
 * alternate signal stack when a handler running on it called this, else the
 * thread's stack -- and, once the chain leaves the alternate stack (the
 * frame a signal interrupted), the thread's stack.  Within a region frames
 * only go up.  Every call made is async-signal-safe (sigaltstack), as
 * backtrace() is used from crash handlers. */
static int fp_walk(uintptr_t *fp, void **buf, int size)
{
	uintptr_t lo = 0, hi = 0, tlo = 0, thi = 0;
	int have_thread = thread_stack(&tlo, &thi);
	int on_alt = 0;
	stack_t ss;
	int n = 0;

	if (sigaltstack(NULL, &ss) == 0 && (ss.ss_flags & SS_ONSTACK) &&
	    (uintptr_t)fp >= (uintptr_t)ss.ss_sp &&
	    (uintptr_t)fp < (uintptr_t)ss.ss_sp + ss.ss_size) {
		lo = (uintptr_t)fp;
		hi = (uintptr_t)ss.ss_sp + ss.ss_size;
		on_alt = 1;
	} else if (have_thread) {
		lo = (uintptr_t)fp;
		hi = thi;
	}

	while (n < size && hi && (uintptr_t)fp >= lo &&
	       (uintptr_t)fp + 16 <= hi && !((uintptr_t)fp & 7)) {
		uintptr_t ret = fp[1];
		uintptr_t *next = (uintptr_t *)fp[0];

		if (!ret)
			break;
		buf[n++] = (void *)ret;
		if (on_alt && ((uintptr_t)next < lo || (uintptr_t)next >= hi)) {
			/* Out of the handler's frames into the interrupted
			 * code's, on the thread's own stack. */
			on_alt = 0;
			if (!have_thread)
				break;
			lo = tlo;
			hi = thi;
			fp = next;
			continue;
		}
		if (next <= fp)
			break; /* frames only go up the stack */
		fp = next;
	}
	return n;
}

/* Asking for its own frame address gives this function a frame pointer of
 * its own, which is where the walk starts. */
int __attribute__((noinline)) backtrace(void **buffer, int size)
{
	uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);

	if (!buffer || size <= 0)
		return 0;
	if (_Unwind_Backtrace && _Unwind_GetIP) {
		struct bt_state st = { buffer, size, 0, 1 };
		_Unwind_Backtrace(bt_step, &st);
		if (st.n > 0)
			return st.n;
	}
	return fp_walk(fp, buffer, size);
}

/* ---- Names --------------------------------------------------------------- */

/* The loader's dladdr (no lock taken: see the loader).  Absent in a static
 * program, which then gets addresses only. */
extern int _rtld_dladdr(const void *addr, const char **fname, void **fbase,
			const char **sname, void **saddr) __attribute__((weak));

/* "object(symbol+0xoffset) [0xaddress]" for `addr' into `out' (at least
 * `cap' bytes, cap > 0); its length.  Pure: no allocation, no lock. */
static size_t format_frame(char *out, size_t cap, const void *addr)
{
	const char *fname = NULL, *sname = NULL;
	void *fbase = NULL, *saddr = NULL;
	size_t n = 0;

#define PUT(c)                         \
	do {                           \
		if (n + 1 < cap)       \
			out[n++] = (c); \
	} while (0)
#define PUTS(s)                                \
	do {                                   \
		for (const char *_p = (s); *_p; _p++) \
			PUT(*_p);              \
	} while (0)

	if (_rtld_dladdr &&
	    !_rtld_dladdr(addr, &fname, &fbase, &sname, &saddr))
		fname = sname = NULL;

	uintptr_t base = 0;
	int have_paren = 0;
	if (fname && *fname)
		PUTS(fname);
	if (sname && *sname && saddr) {
		PUT('(');
		PUTS(sname);
		base = (uintptr_t)saddr;
		have_paren = 1;
	} else if (fname && fbase) {
		PUT('(');
		base = (uintptr_t)fbase;
		have_paren = 1;
	}
	if (have_paren) {
		uintptr_t a = (uintptr_t)addr;
		uintptr_t off = a >= base ? a - base : base - a;
		char hex[2 + 16];
		int k = 0;

		PUT(a >= base ? '+' : '-');
		PUT('0');
		PUT('x');
		do {
			hex[k++] = "0123456789abcdef"[off & 15];
			off >>= 4;
		} while (off);
		while (k)
			PUT(hex[--k]);
		PUT(')');
	}
	if (n)
		PUT(' ');
	PUT('[');
	PUT('0');
	PUT('x');
	{
		uintptr_t a = (uintptr_t)addr;
		char hex[16];
		int k = 0;
		do {
			hex[k++] = "0123456789abcdef"[a & 15];
			a >>= 4;
		} while (a);
		while (k)
			PUT(hex[--k]);
	}
	PUT(']');
#undef PUTS
#undef PUT
	out[n] = '\0';
	return n;
}

/* Room for one line: a path, a symbol and two numbers. */
#define LINE_MAX_BYTES 1024

char **backtrace_symbols(void *const *buffer, int size)
{
	if (!buffer || size <= 0)
		return NULL;

	char line[LINE_MAX_BYTES];
	size_t strings = 0;
	for (int i = 0; i < size; i++)
		strings += format_frame(line, sizeof(line), buffer[i]) + 1;

	size_t table = (size_t)size * sizeof(char *);
	char **out = malloc(table + strings);
	if (!out)
		return NULL;
	char *p = (char *)out + table;
	for (int i = 0; i < size; i++) {
		size_t len = format_frame(line, sizeof(line), buffer[i]);
		memcpy(p, line, len + 1);
		out[i] = p;
		p += len + 1;
	}
	return out;
}

void backtrace_symbols_fd(void *const *buffer, int size, int fd)
{
	char line[LINE_MAX_BYTES];

	if (!buffer)
		return;
	for (int i = 0; i < size; i++) {
		size_t len = format_frame(line, sizeof(line) - 1, buffer[i]);
		line[len++] = '\n';
		const char *q = line;
		while (len) {
			ssize_t w = write(fd, q, len);
			if (w <= 0)
				break;
			q += w;
			len -= (size_t)w;
		}
	}
}
