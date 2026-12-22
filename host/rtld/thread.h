/*
 * A thread for the loader tests, set up the way the C library does it on
 * LikeOS: a block with the loader's TLS area below the thread pointer and a
 * control block at it, filled by _rtld_tls_init, then a raw clone.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef THREAD_H
#define THREAD_H
#include "t.h"

long t_clone(unsigned long flags, void *stack, int *ctid, void *tls,
	     void (*fn)(void *), void *arg);

struct t_thread {
	void *map;
	size_t len;
	void *tp;
	int tid; /* cleared by the kernel when the thread is gone */
};

#define T_STACK (256 * 1024)

static inline int t_thread_start(struct t_thread *t, void (*fn)(void *),
				 void *arg)
{
	size_t tls = _rtld_tls_size(), al = _rtld_tls_align();
	unsigned long top, cur;

	if (al < 64)
		al = 64;
	t->len = (T_STACK + tls + al + 4096 + 4095) & ~4095UL;
	t->map = (void *)t_sys(H_MMAP, 0, (long)t->len, 3, 0x22, -1, 0);
	if ((long)t->map < 0 && (long)t->map > -4096)
		return -1;
	top = (unsigned long)t->map + t->len - 4096; /* room for the TCB */
	top &= ~(al - 1);
	t->tp = (void *)top;
	_rtld_tls_init(t->tp);
	*(void **)t->tp = t->tp;
	__asm__ volatile("mov %%fs:0x28, %0" : "=r"(cur));
	*(unsigned long *)((char *)t->tp + 0x28) = cur;
	t->tid = 1;
	/* VM FS FILES SIGHAND THREAD SYSVSEM SETTLS CHILD_CLEARTID */
	unsigned long fl = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 |
			   0x80000 | 0x200000;
	unsigned long stack = (top - tls - 64) & ~15UL;
	long r = t_clone(fl, (void *)stack, &t->tid, t->tp, fn, arg);
	return r < 0 ? -1 : 0;
}

static inline void t_thread_join(struct t_thread *t)
{
	for (;;) {
		int v = __atomic_load_n(&t->tid, __ATOMIC_ACQUIRE);
		if (!v)
			break;
		t_sys(H_FUTEX, (long)&t->tid, 0, v, 0, 0, 0);
	}
	t_sys(H_MUNMAP, (long)t->map, (long)t->len, 0, 0, 0, 0);
}

/* Run from the thread itself before it returns: what the C library does on
 * the way out of every thread. */
static inline void t_thread_tls_free(void)
{
	void *tp;
	__asm__ volatile("mov %%fs:0, %0" : "=r"(tp));
	_rtld_tls_free(tp);
}
#endif
