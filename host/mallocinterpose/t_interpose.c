/*
 * A program that replaces the allocator: it defines malloc, free, calloc,
 * realloc, the aligned family and malloc_usable_size, and then makes the C
 * library allocate on its own behalf -- strdup, strndup, asprintf,
 * fmemopen/getline/fclose, open_memstream -- and checks that every one of
 * those blocks came from here and went back here, also for a library opened
 * with dlopen() later, which is then closed and unloaded.  The library's own
 * allocator stays reachable through __libc_malloc and friends and must never
 * see one of these blocks (nor this allocator one of its).
 *
 * Runs on the build host under the host-built loader, against the LikeOS
 * libc.so; only library functions that make no system calls are used.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

typedef struct FILE FILE;
char *strdup(const char *);
char *strndup(const char *, size_t);
int asprintf(char **, const char *, ...);
FILE *fmemopen(void *, size_t, const char *);
long getline(char **, size_t *, FILE *);
int fclose(FILE *);
FILE *open_memstream(char **, size_t *);
int fprintf(FILE *, const char *, ...);
int fflush(FILE *);
void *__libc_malloc(size_t);
void __libc_free(void *);
void *__libc_calloc(size_t, size_t);
void *__libc_realloc(void *, size_t);
void *__libc_memalign(size_t, size_t);
void __cxa_finalize(void *);

/* Called by the plugin's destructor. */
static int g_plugin_gone;
void plugin_gone(void)
{
	g_plugin_gone++;
}

/* ---- The replacement allocator ---------------------------------------- */

#define MAGIC 0x5a110c5a110cUL
#define ARENA (64UL << 20)

struct hdr {
	unsigned long magic;
	size_t size;
	void *start; /* what to give back for an aligned block */
	unsigned long pad;
};

static char *arena, *brk_ptr;
static long n_alloc, n_free, n_foreign;

static void *raw(size_t n, size_t align)
{
	if (!arena) {
		arena = (char *)t_sys(H_MMAP, 0, (long)ARENA, 3, 0x22, -1, 0);
		brk_ptr = arena;
	}
	if (align < 16)
		align = 16;
	char *start = brk_ptr;
	unsigned long p = ((unsigned long)start + sizeof(struct hdr) +
			   align - 1) & ~(align - 1);
	char *end = (char *)p + ((n + 15) & ~15UL);
	if (end > arena + ARENA)
		return NULL;
	brk_ptr = end;
	struct hdr *h = (struct hdr *)p - 1;
	h->magic = MAGIC;
	h->size = n;
	h->start = start;
	__atomic_add_fetch(&n_alloc, 1, __ATOMIC_RELAXED);
	return (void *)p;
}

static int ours(void *p)
{
	return p && (char *)p > arena && (char *)p < arena + ARENA &&
	       ((struct hdr *)p - 1)->magic == MAGIC;
}

void *malloc(size_t n)
{
	return raw(n, 16);
}

void free(void *p)
{
	if (!p)
		return;
	if (!ours(p)) {
		n_foreign++;
		return;
	}
	((struct hdr *)p - 1)->magic = 0;
	__atomic_add_fetch(&n_free, 1, __ATOMIC_RELAXED);
}

void *calloc(size_t a, size_t b)
{
	char *p = raw(a * b, 16);
	for (size_t i = 0; p && i < a * b; i++)
		p[i] = 0;
	return p;
}

void *realloc(void *old, size_t n)
{
	if (old && !ours(old)) {
		n_foreign++;
		return NULL;
	}
	char *p = raw(n, 16);
	if (p && old) {
		size_t k = ((struct hdr *)old - 1)->size;
		for (size_t i = 0; i < k && i < n; i++)
			p[i] = ((char *)old)[i];
		free(old);
	}
	return p;
}

void *memalign(size_t a, size_t n) { return raw(n, a); }
void *aligned_alloc(size_t a, size_t n) { return raw(n, a); }
void *valloc(size_t n) { return raw(n, 4096); }
void *pvalloc(size_t n) { return raw((n + 4095) & ~4095UL, 4096); }
int posix_memalign(void **out, size_t a, size_t n)
{
	*out = raw(n, a);
	return *out ? 0 : 12;
}
size_t malloc_usable_size(void *p)
{
	return ours(p) ? ((struct hdr *)p - 1)->size : 0;
}

/* The signal-return trampoline the C library expects from the program's
 * start files; never reached here (no signal handlers are installed). */
void __restore_rt(void)
{
}

/* ---- The tests ---------------------------------------------------------- */

static int streq(const char *a, const char *b)
{
	return t_strcmp(a, b) == 0;
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;
	t_puts("t_interpose\n");

	long a0 = n_alloc;
	char *s = strdup("hello");
	t_check("strdup allocates from the replacement",
		ours(s) && streq(s, "hello") && n_alloc == a0 + 1);
	free(s);
	char *s2 = strndup("abcdef", 3);
	t_check("strndup too", ours(s2) && streq(s2, "abc"));
	free(s2);

	char *as = NULL;
	int an = asprintf(&as, "%d-%s", 42, "x");
	t_check("asprintf too", an == 4 && ours(as) && streq(as, "42-x"));
	free(as);

	/* fmemopen: the stream and its state are allocated by the library,
	 * getline grows the caller's line with realloc, fclose frees. */
	static char text[] = "first line\nsecond, somewhat longer line\n";
	/* A first stream, so that the library's list of open streams has
	 * grown (and keeps) whatever it needs before counting starts. */
	FILE *w = fmemopen(text, sizeof(text) - 1, "r");
	if (w)
		fclose(w);
	long f0 = n_free, al0 = n_alloc;
	FILE *f = fmemopen(text, sizeof(text) - 1, "r");
	char *line = NULL;
	size_t cap = 0;
	long l1 = f ? getline(&line, &cap, f) : -1;
	int ok1 = l1 == 11 && ours(line) && streq(line, "first line\n");
	long l2 = f ? getline(&line, &cap, f) : -1;
	int ok2 = l2 == 29 && ours(line);
	t_check("fmemopen stream allocated from the replacement", f != NULL);
	t_check("getline buffer from the replacement, grown by it",
		ok1 && ok2);
	if (f)
		fclose(f);
	free(line);
	t_check("fclose gives everything back to the replacement",
		n_alloc - al0 == n_free - f0);

	char *mb = NULL;
	size_t ms = 0;
	FILE *m = open_memstream(&mb, &ms);
	for (int i = 0; m && i < 200; i++)
		fprintf(m, "line %d of a memstream\n", i);
	if (m)
		fclose(m);
	t_check("open_memstream buffer from the replacement",
		m && ours(mb) && ms > 4000);
	free(mb);

	/* The library's own allocator, reachable by its own names, does not
	 * come here. */
	long a1 = n_alloc;
	void *lm = __libc_malloc(100);
	void *lc = __libc_calloc(10, 10);
	lm = __libc_realloc(lm, 5000);
	void *la = __libc_memalign(256, 100);
	t_check("__libc_malloc family is the library's allocator",
		lm && lc && la && !ours(lm) && !ours(lc) && !ours(la) &&
			!((unsigned long)la & 255) && n_alloc == a1);
	__libc_free(lm);
	__libc_free(lc);
	__libc_free(la);

	/* A library opened later: its allocations, and the C library's on
	 * its behalf, come here too; closing it runs its destructor, unloads
	 * it and drops the exit handler it registered (the handler would
	 * fault if it ran). */
	void *pl = t_dlopen("libplugin.so", RTLD_NOW);
	char *(*pdup)(const char *) =
		pl ? (char *(*)(const char *))t_dlsym(pl, "plugin_dup") : 0;
	void *(*palloc)(void) =
		pl ? (void *(*)(void))t_dlsym(pl, "plugin_alloc") : 0;
	char *ps = pdup ? pdup("plug") : NULL;
	void *pa = palloc ? palloc() : NULL;
	t_check("a dlopen'd library allocates from the replacement",
		ps && pa && ours(ps) && ours(pa) && streq(ps, "plug"));
	free(ps);
	free(pa);
	t_check("dlclose runs its destructor and unloads it",
		pl && _rtld_dlclose(pl) == 0 && g_plugin_gone == 1 &&
			!t_dlopen("libplugin.so", RTLD_NOW | RTLD_NOLOAD));
	__cxa_finalize(NULL);
	t_check("its exit handler went with it", 1);

	t_check("no block of the library's reached the replacement's free",
		n_foreign == 0);
	return t_fails ? 1 : 0;
}
