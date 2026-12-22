/*
 * More TLS modules than the old fixed vector held, module ids reused after
 * dlclose, blocks for new threads, static and surplus slices.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"
#include "thread.h"

#define NMOD 100

typedef int (*get_t)(void);
typedef void (*set_t)(int);

int ts_get(void);

static void *h[NMOD];
static get_t g[NMOD];
static set_t s[NMOD];
static get_t okp[NMOD];
static int expect[NMOD];

static char *name(char *buf, const char *pfx, int n)
{
	int k = 0;
	for (; pfx[k]; k++)
		buf[k] = pfx[k];
	if (n >= 100)
		buf[k++] = (char)('0' + n / 100);
	if (n >= 10)
		buf[k++] = (char)('0' + (n / 10) % 10);
	buf[k++] = (char)('0' + n % 10);
	buf[k++] = '.';
	buf[k++] = 's';
	buf[k++] = 'o';
	buf[k] = 0;
	return buf;
}

static int open_mod(int i, const char *pfx, int n)
{
	char b[32];
	h[i] = t_dlopen(name(b, pfx, n), RTLD_NOW);
	if (!h[i])
		return 0;
	g[i] = (get_t)t_dlsym(h[i], "tm_get");
	s[i] = (set_t)t_dlsym(h[i], "tm_set");
	okp[i] = (get_t)t_dlsym(h[i], "tm_ptr_ok");
	return g[i] && s[i] && okp[i];
}

static volatile int g_thr_ok;

/* In a new thread every module reads its initial value. */
static void fresh(void *arg)
{
	int ok = 1;
	(void)arg;
	for (int i = 0; i < NMOD; i++) {
		if (g[i]() != expect[i] || !okp[i]())
			ok = 0;
		s[i](-i);
		if (g[i]() != -i)
			ok = 0;
	}
	if (ts_get() != 42)
		ok = 0;
	g_thr_ok = ok;
	t_thread_tls_free();
}

static volatile int g_spin_stop, g_spin_bad;

/* Reads a fixed set of modules while the main thread opens and closes
 * others (and so moves the generation on). */
static void spin(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&g_spin_stop, __ATOMIC_ACQUIRE))
		for (int i = 1; i < 10; i += 2)
			if (g[i]() != expect[i])
				g_spin_bad = 1;
	t_thread_tls_free();
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_tls\n");
	t_check("static TLS of a start-up library", ts_get() == 42);

	int all = 1;
	for (int i = 0; i < NMOD; i++) {
		expect[i] = i;
		if (!open_mod(i, "libtm", i))
			all = 0;
	}
	t_check("100 TLS modules open", all);
	all = 1;
	for (int i = 0; i < NMOD && h[i]; i++)
		if (g[i]() != i || !okp[i]())
			all = 0;
	t_check("each reads its own initial value, relocated", all);
	for (int i = 0; i < NMOD && h[i]; i++)
		s[i](i + 1000);
	all = 1;
	for (int i = 0; i < NMOD && h[i]; i++)
		if (g[i]() != i + 1000)
			all = 0;
	t_check("writes stay in each module's block", all);

	struct t_thread t;
	g_thr_ok = 0;
	if (t_thread_start(&t, fresh, NULL) == 0) {
		t_thread_join(&t);
		t_check("a new thread gets fresh blocks", g_thr_ok);
	} else {
		t_check("thread start", 0);
	}
	all = 1;
	for (int i = 0; i < NMOD && h[i]; i++)
		if (g[i]() != i + 1000)
			all = 0;
	t_check("the main thread's values untouched", all);

	/* Close the even ones; their ids go back and the new modules get
	 * them.  The main thread still holds blocks for the old ids: the new
	 * modules must not see those. */
	for (int i = 0; i < NMOD; i += 2)
		_rtld_dlclose(h[i]);
	all = 1;
	for (int i = 0; i < NMOD; i += 2) {
		expect[i] = 500 + i;
		if (!open_mod(i, "libtn", 500 + i))
			all = 0;
	}
	t_check("50 replacement modules open", all);
	all = 1;
	for (int i = 0; i < NMOD && h[i]; i++)
		if (i % 2 == 0 ? g[i]() != 500 + i : g[i]() != i + 1000)
			all = 0;
	t_check("reused ids give fresh blocks, survivors keep values", all);

	g_thr_ok = 0;
	if (t_thread_start(&t, fresh, NULL) == 0) {
		t_thread_join(&t);
		t_check("new thread after reuse", g_thr_ok);
	}

	/* Initial-exec module opened late: a surplus slice. */
	void *ie = t_dlopen("libie.so", RTLD_NOW);
	get_t ieg = ie ? (get_t)t_dlsym(ie, "ie_get") : NULL;
	t_check("initial-exec module in the static surplus", ieg && ieg() == 9);

	/* Generation churn under a reader in another thread (whose blocks
	 * start from the initial values, expect[] for the odd ones). */
	g_spin_stop = 0;
	g_spin_bad = 0;
	if (t_thread_start(&t, spin, NULL) == 0) {
		for (int k = 0; k < 30; k++) {
			_rtld_dlclose(h[98]);
			open_mod(98, "libtn", 598);
		}
		__atomic_store_n(&g_spin_stop, 1, __ATOMIC_RELEASE);
		t_thread_join(&t);
		t_check("reads stay right while ids are recycled", !g_spin_bad);
	}
	return t_fails ? 1 : 0;
}
