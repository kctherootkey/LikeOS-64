/*
 * RTLD_LOCAL / RTLD_GLOBAL scopes, dlsym on a handle, RTLD_DEFAULT, RTLD_NEXT,
 * RTLD_NOLOAD promotion, STB_GNU_UNIQUE across local scopes, lazy binding in
 * a local scope, and dlopen/dlclose from two threads at once.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"
#include "thread.h"

typedef int (*fn_t)(void);
typedef int *(*pfn_t)(void);

/* The program's own nx(), exported; RTLD_NEXT from here must skip it. */
int nx(void)
{
	return 1;
}

static fn_t sym(void *h, const char *s)
{
	return h ? (fn_t)t_dlsym(h, s) : NULL;
}

static volatile int g_stop;
static volatile int g_thread_bad;

static void churn(void *arg)
{
	const char *name = arg;
	for (int i = 0; i < 200; i++) {
		void *h = t_dlopen(name, RTLD_LAZY);
		fn_t f = sym(h, "lp_call");
		if (!h || !f || f() != 6)
			g_thread_bad = 1;
		if (h)
			_rtld_dlclose(h);
	}
	t_thread_tls_free();
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_scope\n");

	void *ha = t_dlopen("libla.so", RTLD_LAZY); /* LOCAL */
	t_check("dlopen RTLD_LOCAL", ha != NULL);
	t_check("LOCAL object not in the global scope",
		t_dlsym(RTLD_DEFAULT, "shared_sym") == NULL);
	t_check("dlsym on its handle finds it", sym(ha, "shared_sym") != NULL);

	void *hb = t_dlopen("liblb.so", RTLD_NOW);
	fn_t pb = sym(hb, "lb_probe");
	t_check("another LOCAL object does not bind to it",
		pb && pb() == -1);

	t_check("RTLD_NOLOAD|RTLD_GLOBAL promotes a loaded object",
		t_dlopen("libla.so", RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD) == ha);
	t_check("promoted object is in the global scope",
		t_dlsym(RTLD_DEFAULT, "shared_sym") != NULL);
	void *hc = t_dlopen("liblc.so", RTLD_NOW);
	fn_t pc = sym(hc, "lc_probe");
	t_check("a later object binds to the promoted one", pc && pc() == 11);

	void *hp = t_dlopen("liblp.so", RTLD_LAZY);
	fn_t lp = sym(hp, "lp_call");
	t_check("lazy call into a LOCAL dependency", lp && lp() == 6);
	t_check("LOCAL dependency not global",
		t_dlsym(RTLD_DEFAULT, "dep_sym") == NULL);
	t_check("dlsym(handle) searches the dependencies",
		sym(hp, "dep_sym") != NULL);
	_rtld_dlclose(hp);
	t_check("dlclose of a LOCAL group",
		t_dlopen("liblp.so", RTLD_NOLOAD) == NULL);
	hp = t_dlopen("liblp.so", RTLD_LAZY);
	lp = sym(hp, "lp_call");
	t_check("reopened and lazily bound again", lp && lp() == 6);

	fn_t next = (fn_t)t_dlsym(RTLD_NEXT, "nx");
	t_check("RTLD_NEXT skips the caller's own definition",
		next && next() == 2 && nx() == 1);

	void *u1 = t_dlopen("libu1.so", RTLD_NOW);
	void *u2 = t_dlopen("libu2.so", RTLD_NOW);
	pfn_t a1 = u1 ? (pfn_t)t_dlsym(u1, "u1_addr") : NULL;
	pfn_t a2 = u2 ? (pfn_t)t_dlsym(u2, "u2_addr") : NULL;
	int *p1 = a1 ? a1() : NULL, *p2 = a2 ? a2() : NULL;
	t_check("STB_GNU_UNIQUE: one instance across LOCAL scopes",
		p1 && p1 == p2);
	_rtld_dlclose(u1);
	t_check("the object holding it stays loaded",
		p1 && *p1 == 5 && t_dlopen("libu1.so", RTLD_NOLOAD) != NULL);

	struct t_thread t1, t2;
	int s1 = t_thread_start(&t1, churn, "liblp.so");
	int s2 = t_thread_start(&t2, churn, "liblp2.so");
	for (int i = 0; i < 200; i++) {
		void *h = t_dlopen("libres.so", RTLD_NOW);
		fn_t f = sym(h, "res_val");
		if (!f || f() != 99)
			g_thread_bad = 1;
		_rtld_dlclose(h);
	}
	if (!s1)
		t_thread_join(&t1);
	if (!s2)
		t_thread_join(&t2);
	t_check("dlopen/dlclose/lazy binding from three threads",
		!s1 && !s2 && !g_thread_bad);
	(void)g_stop;
	return t_fails ? 1 : 0;
}
