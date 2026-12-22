/*
 * Object lifetime in the loader: constructors in dependency order and
 * destructors in reverse, at start-up, dlopen, dlclose and exit; dlclose
 * unloading the dependencies nobody needs any more (cycles included, NODELETE
 * and objects bound to from outside the tree kept); dlopen by path matched by
 * the file, not the base name; static TLS of a later initial-exec module
 * filled in threads that already exist; the first access to a dynamic TLS
 * block from a signal handler; dlclose and dlopen from dl_iterate_phdr
 * callbacks, in the same thread and while another thread is in one;
 * DT_SYMBOLIC; segment alignment above the page size; bad handles.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"
#include "thread.h"

#define H_GETPID 39
#define H_GETTID 186
#define H_TGKILL 234
#define H_RT_SIGACTION 13
#define H_RT_SIGPROCMASK 14
#define H_MINCORE 27
#define SIGUSR1 10

extern char life_log[256];
extern int life_n;
int tag_A(void);
/* Weak, so that this program also links against a loader without it (and
 * fails there) -- for checking that these tests catch what they test. */
void _rtld_fini(void) __attribute__((weak));

struct phdr_info {
	unsigned long addr;
	const char *name;
	const void *phdr;
	unsigned short phnum;
};
int _rtld_iterate_phdr(int (*cb)(struct phdr_info *, size_t, void *),
		       void *data);

/* What the program itself defines, for the DT_SYMBOLIC check. */
int sym_probe(void)
{
	return 1;
}

static int log_is(int from, const char *want)
{
	int k = 0;

	for (; want[k]; k++)
		if (from + k >= life_n || life_log[from + k] != want[k])
			break;
	if (!want[k] && from + k == life_n)
		return 1;
	life_log[life_n] = 0;
	t_puts("       log: \"");
	t_puts(life_log + from);
	t_puts("\", expected \"");
	t_puts(want);
	t_puts("\"\n");
	return 0;
}

static void *nl(const char *n)
{
	return t_dlopen(n, RTLD_NOW | RTLD_NOLOAD);
}

/* Is the page at `a' mapped at all? */
static int mapped(unsigned long a)
{
	unsigned char v;

	return t_sys(H_MINCORE, (long)(a & ~4095UL), 4096, (long)&v, 0, 0,
		     0) == 0;
}

static unsigned long base_of(void *h, const char *sym)
{
	void *a = t_dlsym(h, sym);
	const char *f, *s;
	void *fb, *sa;

	if (!a || !_rtld_dladdr(a, &f, &fb, &s, &sa))
		return 0;
	return (unsigned long)fb;
}

/* ---- static TLS of a later module, in a thread that already runs ---- */

static volatile int g_ie_go, g_ie_val = -1;
static int (*g_ie_get)(void);

static void ie_thread(void *arg)
{
	(void)arg;
	for (long i = 0; !__atomic_load_n(&g_ie_go, __ATOMIC_ACQUIRE); i++)
		if (i > 4000000000L)
			break;
	if (g_ie_get)
		g_ie_val = g_ie_get();
	t_thread_tls_free();
}

/* ---- the first access to a dynamic block, from a signal handler ---- */

static int (*g_gd_get)(void);
static volatile int g_sig_val = -1;

static void on_usr1(int sig)
{
	(void)sig;
	g_sig_val = g_gd_get();
}

__asm__(".text\n"
	"t_restorer:\n"
	"	movl $15, %eax\n"
	"	syscall\n"
	"	hlt\n");
void t_restorer(void);

struct k_sigaction {
	void (*handler)(int);
	unsigned long flags;
	void (*restorer)(void);
	unsigned long mask;
};

/* ---- dl_iterate_phdr callbacks that close and open ---- */

static void *g_it, *g_it2;
static int g_it_calls;

static int cb_close_open(struct phdr_info *i, size_t sz, void *data)
{
	(void)i;
	(void)sz;
	(void)data;
	if (g_it_calls++ == 0) {
		_rtld_dlclose(g_it);
		g_it2 = t_dlopen("libit2.so", RTLD_NOW);
	}
	return 0;
}

static volatile int g_in_cb, g_closed;
static void *g_it3;

static int cb_wait_open(struct phdr_info *i, size_t sz, void *data)
{
	(void)i;
	(void)sz;
	(void)data;
	__atomic_store_n(&g_in_cb, 1, __ATOMIC_RELEASE);
	for (long n = 0; !__atomic_load_n(&g_closed, __ATOMIC_ACQUIRE); n++)
		if (n > 4000000000L)
			return 1;
	g_it3 = t_dlopen("libit3.so", RTLD_NOW);
	return 1;
}

static void iter_thread(void *arg)
{
	(void)arg;
	_rtld_iterate_phdr(cb_wait_open, NULL);
	t_thread_tls_free();
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;

	/* ---- start-up: dependencies first ---- */
	t_puts("t_life\n");
	t_check("start-up constructors run dependencies first",
		log_is(0, "CBA") && tag_A() == 'A');

	/* ---- dlopen and dlclose of a tree ---- */
	int at = life_n;
	void *d = t_dlopen("libda.so", RTLD_NOW);
	if (!d) {
		const char *e = _rtld_dlerror();
		t_puts("       ");
		t_puts(e ? e : "?");
		t_puts("\n");
	}
	t_check("dlopen runs the constructors dependencies first",
		d && log_is(at, "FED"));
	at = life_n;
	t_check("dlclose of the last handle succeeds", _rtld_dlclose(d) == 0);
	t_check("dlclose runs the destructors in reverse order",
		log_is(at, "def"));
	t_check("the dependencies nobody needs are unloaded",
		!nl("libda.so") && !nl("libdb.so") && !nl("libdc.so"));

	/* ---- a dependency cycle ---- */
	at = life_n;
	d = t_dlopen("libcy1.so", RTLD_NOW);
	t_check("a cycle is constructed once each", d && log_is(at, "HG"));
	at = life_n;
	_rtld_dlclose(d);
	t_check("a cycle is unloaded as a whole",
		log_is(at, "gh") && !nl("libcy1.so") && !nl("libcy2.so"));

	/* ---- NODELETE ---- */
	at = life_n;
	d = t_dlopen("libnd.so", RTLD_NOW | RTLD_NODELETE);
	_rtld_dlclose(d);
	void *again = nl("libnd.so");
	t_check("RTLD_NODELETE keeps it loaded", d && again == d &&
						 log_is(at, "N"));
	_rtld_dlclose(again);

	/* ---- a dependency shared with the start-up set ---- */
	d = t_dlopen("libdx.so", RTLD_NOW);
	_rtld_dlclose(d);
	void *lc = nl("liblc.so");
	t_check("a start-up object stays when a dlopen'd user goes",
		d && lc != NULL);
	_rtld_dlclose(lc);

	/* ---- a binding outside the dependency tree keeps its target ---- */
	void *rd = t_dlopen("librdef.so", RTLD_NOW | RTLD_GLOBAL);
	void *ru = t_dlopen("libruse.so", RTLD_NOW);
	int (*ru_call)(void) = ru ? (int (*)(void))t_dlsym(ru, "ru_call") : 0;
	_rtld_dlclose(rd);
	void *rd2 = nl("librdef.so");
	t_check("an object bound to stays while its user does",
		rd && ru && ru_call && rd2 == rd && ru_call() == 77);
	_rtld_dlclose(rd2);
	_rtld_dlclose(ru);
	t_check("and goes with it", !nl("librdef.so") && !nl("libruse.so"));

	/* ---- bad handles ---- */
	int junk;
	t_check("dlclose of something that is no handle fails",
		_rtld_dlclose(&junk) == -1 && _rtld_dlerror() != NULL);
	t_check("dlsym on something that is no handle fails",
		t_dlsym(&junk, "tag_A") == NULL && _rtld_dlerror() != NULL);
	t_check("dlclose of a handle already closed fails",
		_rtld_dlclose(d) == -1);

	/* ---- opened by path: the file decides, not the base name ---- */
	void *sa = t_dlopen("id/a/libsame.so", RTLD_NOW);
	void *sb = t_dlopen("id/b/libsame.so", RTLD_NOW);
	void *sl = t_dlopen("id/link.so", RTLD_NOW);
	void *sd = t_dlopen("id/b/../a/libsame.so", RTLD_NOW);
	int (*va)(void) = sa ? (int (*)(void))t_dlsym(sa, "same_val") : 0;
	int (*vb)(void) = sb ? (int (*)(void))t_dlsym(sb, "same_val") : 0;
	t_check("two files with one base name are two objects",
		sa && sb && sa != sb && va && vb && va() == 1 && vb() == 2);
	t_check("a link to a loaded file is that object", sl == sa);
	t_check("another path to it too", sd == sa);
	void *sn = t_dlopen("id/b/libsame.so", RTLD_NOW | RTLD_NOLOAD);
	t_check("RTLD_NOLOAD by path finds it by the file", sn == sb);
	_rtld_dlclose(sn);
	_rtld_dlclose(sd);
	_rtld_dlclose(sl);
	_rtld_dlclose(sb);
	_rtld_dlclose(sa);

	/* ---- static TLS of a later module in an existing thread ---- */
	struct t_thread th;
	int started = t_thread_start(&th, ie_thread, NULL) == 0;
	void *ie = t_dlopen("libie2.so", RTLD_NOW);
	g_ie_get = ie ? (int (*)(void))t_dlsym(ie, "ie_get") : 0;
	__atomic_store_n(&g_ie_go, 1, __ATOMIC_RELEASE);
	if (started)
		t_thread_join(&th);
	t_check("a later initial-exec module's TLS is set up in a running "
		"thread",
		started && g_ie_get && g_ie_val == 9 && g_ie_get() == 9);

	/* ---- dynamic TLS first touched in a signal handler ---- */
	void *gd = t_dlopen("libgd.so", RTLD_NOW);
	g_gd_get = gd ? (int (*)(void))t_dlsym(gd, "tm_get") : 0;
	struct k_sigaction act = { on_usr1, 0x04000000UL, t_restorer, 0 };
	unsigned long before = 0, after = 1;
	t_sys(H_RT_SIGACTION, SIGUSR1, (long)&act, 0, 8, 0, 0);
	t_sys(H_RT_SIGPROCMASK, 0, 0, (long)&before, 8, 0, 0);
	if (g_gd_get)
		t_sys(H_TGKILL, t_sys(H_GETPID, 0, 0, 0, 0, 0, 0),
		      t_sys(H_GETTID, 0, 0, 0, 0, 0, 0), SIGUSR1, 0, 0, 0);
	t_sys(H_RT_SIGPROCMASK, 0, 0, (long)&after, 8, 0, 0);
	t_check("a dynamic TLS block made from a signal handler",
		g_gd_get && g_sig_val == 900);
	t_check("the signal mask is the same afterwards", before == after);

	/* ---- dlclose and dlopen from a dl_iterate_phdr callback ---- */
	g_it = t_dlopen("libit.so", RTLD_NOW);
	unsigned long itb = base_of(g_it, "it_val");
	_rtld_iterate_phdr(cb_close_open, NULL);
	t_check("dlclose and dlopen from a callback return",
		g_it && itb && g_it2 && g_it_calls > 1);
	t_check("the closed one is gone after the walk",
		!nl("libit.so") && !mapped(itb));

	/* ...and while another thread's callback waits to call dlopen. */
	unsigned long it2b = base_of(g_it2, "it2_val");
	started = t_thread_start(&th, iter_thread, NULL) == 0;
	for (long n = 0; started && !__atomic_load_n(&g_in_cb, __ATOMIC_ACQUIRE);
	     n++)
		if (n > 4000000000L)
			break;
	int closed = _rtld_dlclose(g_it2) == 0;
	__atomic_store_n(&g_closed, 1, __ATOMIC_RELEASE);
	if (started)
		t_thread_join(&th);
	t_check("dlclose does not wait for another thread's walk",
		started && closed && g_it3 != NULL);
	t_check("what it closed is released once the walk is over",
		it2b && !nl("libit2.so") && !mapped(it2b));

	/* ---- DT_SYMBOLIC ---- */
	void *sp = t_dlopen("libsym_plain.so", RTLD_NOW);
	void *ss = t_dlopen("libsym_sym.so", RTLD_NOW);
	int (*cp)(void) = sp ? (int (*)(void))t_dlsym(sp, "sym_call") : 0;
	int (*cs)(void) = ss ? (int (*)(void))t_dlsym(ss, "sym_call") : 0;
	t_check("without DT_SYMBOLIC the program's definition comes first",
		cp && cp() == 1);
	t_check("with DF_SYMBOLIC the object's own comes first",
		cs && cs() == 2);

	/* ---- a segment aligned above the page size ---- */
	void *al = t_dlopen("liblal.so", RTLD_NOW);
	unsigned long alb = base_of(al, "al_x");
	t_check("a 2 MiB p_align is honoured",
		alb && !(alb & 0x1fffffUL) &&
			*(int *)t_dlsym(al, "al_x") == 5);

	/* ---- exit: whatever is still initialised, latest first ---- */
	at = life_n;
	t_check("the loader has an exit hook", _rtld_fini != 0);
	if (_rtld_fini)
		_rtld_fini();
	t_check("exit runs the remaining destructors in reverse order",
		log_is(at, "nabc"));
	t_check("dlclose during exit unloads nothing",
		_rtld_dlclose(al) == 0 && mapped(alb));

	return t_fails ? 1 : 0;
}
