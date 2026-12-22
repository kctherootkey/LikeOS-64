/*
 * TLS descriptors: static slice (library linked by the program), dynamic
 * module (dlopen), undefined weak, and the register contract of the
 * descriptor functions on their fast and slow paths.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"
#include "thread.h"

int s_get(void);
void s_set(int);
int s_missing_null(void);
int *s_dvx_addr(void);
int s_regcheck(long *off);

typedef int (*get_t)(void);
typedef void (*set_t)(int);
typedef int *(*addr_t)(void);
typedef int (*rc_t)(long *);

static unsigned long tp(void)
{
	unsigned long v;
	__asm__ volatile("mov %%fs:0, %0" : "=r"(v));
	return v;
}

static get_t dget;
static set_t dset;
static addr_t daddr;
static rc_t drc;
static volatile int g_thr_ok;

static void in_thread(void *arg)
{
	long off = 0;
	(void)arg;
	int ok = dget() == 77 + 31 + 3;
	ok = ok && drc(&off) == 0 && (int *)(tp() + off) == daddr();
	ok = ok && *(int *)(tp() + off) == 1234;
	ok = ok && s_get() == 77 + 31 + 3;
	g_thr_ok = ok;
	t_thread_tls_free();
}

int tmain(int argc, char **argv, char **envp)
{
	long off = 0;
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_tlsdesc\n");

	t_check("static slice: initial values", s_get() == 77 + 31 + 3);
	s_set(5);
	t_check("static slice: write", s_get() == 5 + 31 + 3);
	t_check("static slice: undefined weak is NULL", s_missing_null());
	int rc = s_regcheck(&off);
	t_check("static slice: registers preserved", rc == 0);
	t_check("static slice: offset right",
		(int *)(tp() + off) == s_dvx_addr());

	void *h = t_dlopen("libtd_d.so", RTLD_NOW);
	dget = h ? (get_t)t_dlsym(h, "d_get") : NULL;
	dset = h ? (set_t)t_dlsym(h, "d_set") : NULL;
	daddr = h ? (addr_t)t_dlsym(h, "d_dvx_addr") : NULL;
	drc = h ? (rc_t)t_dlsym(h, "d_regcheck") : NULL;
	get_t dmiss = h ? (get_t)t_dlsym(h, "d_missing_null") : NULL;
	t_check("dynamic module opened", dget && dset && daddr && drc && dmiss);
	if (!(dget && dset && daddr && drc && dmiss))
		return 1;
	/* First access: the slow path allocates the block. */
	rc = drc(&off);
	t_check("dynamic: registers preserved on the slow path", rc == 0);
	t_check("dynamic: offset right", (int *)(tp() + off) == daddr());
	t_check("dynamic: value from the image", *(int *)(tp() + off) == 1234);
	rc = drc(&off);
	t_check("dynamic: registers preserved on the fast path", rc == 0);
	t_check("dynamic: initial values", dget() == 77 + 31 + 3);
	dset(8);
	t_check("dynamic: write", dget() == 8 + 31 + 3);
	t_check("dynamic: undefined weak is NULL", dmiss());

	/* Another TLS module moves the generation on: the next descriptor
	 * call takes the slow path again and must still keep registers. */
	void *h2 = t_dlopen("libtm1.so", RTLD_NOW);
	rc = drc(&off);
	t_check("dynamic: registers preserved after a generation change",
		rc == 0 && (int *)(tp() + off) == daddr() && h2);
	t_check("dynamic: value kept across it", dget() == 8 + 31 + 3);

	struct t_thread t;
	if (t_thread_start(&t, in_thread, NULL) == 0) {
		t_thread_join(&t);
		t_check("descriptors in a new thread", g_thr_ok);
	}
	return t_fails ? 1 : 0;
}
