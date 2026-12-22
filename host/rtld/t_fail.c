/*
 * dlopen failure paths: a failed dlopen must leave nothing behind -- no
 * object, no mapping, no TLS module id, no static TLS space -- so that the
 * next dlopen of the same name tries again from scratch and later loads find
 * everything they had before.  argv[1] is the directory holding:
 *
 *   liba.so -> libb.so -> libgone.so   (libgone.so.keep: the missing one;
 *                                       liba.so has a dynamic TLS block)
 *   libok.so, libtd.so (dynamic TLS), libtrunc.so (cut short inside its
 *   writable segment), libtext.so (not an object at all),
 *   libiebig.so (initial-exec TLS larger than the surplus),
 *   libiedep.so (initial-exec TLS that fits, needs libgone.so),
 *   libieok.so (initial-exec TLS that fits)
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

#define H_READ 0
#define H_OPEN 2
#define H_CLOSE 3
#define H_RENAME 82

struct phdr_info {
	unsigned long addr;
	const char *name;
	const void *phdr;
	unsigned short phnum;
	unsigned long long adds;
	unsigned long long subs;
	size_t tls_modid;
	void *tls_data;
};
int _rtld_iterate_phdr(int (*cb)(struct phdr_info *, size_t, void *),
		       void *data);

static const char *g_dir;

static int has_sub(const char *s, const char *sub)
{
	size_t n = t_strlen(sub);

	if (!s)
		return 0;
	for (; *s; s++) {
		size_t k = 0;

		while (k < n && s[k] == sub[k])
			k++;
		if (k == n)
			return 1;
	}
	return 0;
}

static char *path(const char *name)
{
	static char buf[8][4096];
	static int n;
	char *b = buf[n++ & 7];
	size_t i = 0;

	for (const char *s = g_dir; *s && i < 4000; s++)
		b[i++] = *s;
	b[i++] = '/';
	for (const char *s = name; *s && i < 4094; s++)
		b[i++] = *s;
	b[i] = 0;
	return b;
}

/* Is anything mapped from a file in the test directory whose name ends
 * in `name'?  -1 if the map could not be read. */
static int mapped(const char *name)
{
	static char maps[1 << 20];
	long fd = t_sys(H_OPEN, (long)"/proc/self/maps", 0, 0, 0, 0, 0);
	size_t len = 0;
	char want[4200];
	char *p;
	int hit = 0;

	if (fd < 0)
		return -1;
	for (;;) {
		long r = t_sys(H_READ, fd, (long)(maps + len),
			       (long)(sizeof(maps) - 1 - len), 0, 0, 0);
		if (r <= 0)
			break;
		len += (size_t)r;
		if (len == sizeof(maps) - 1)
			break;
	}
	t_sys(H_CLOSE, fd, 0, 0, 0, 0, 0);
	maps[len] = 0;
	p = path(name);
	for (len = 0; p[len] && len < sizeof(want) - 2; len++)
		want[len] = p[len];
	want[len++] = '\n';
	want[len] = 0;
	hit = has_sub(maps, want);
	return hit;
}

struct census {
	int n;
	long long net;
	const char *find;
	size_t modid;
};

static int census_cb(struct phdr_info *i, size_t size, void *data)
{
	struct census *c = data;

	(void)size;
	c->n++;
	c->net = (long long)(i->adds - i->subs);
	if (c->find && has_sub(i->name, c->find))
		c->modid = i->tls_modid;
	return 0;
}

static struct census census(const char *find)
{
	struct census c = { 0, 0, find, 0 };

	_rtld_iterate_phdr(census_cb, &c);
	return c;
}

static void *nl(const char *name)
{
	return t_dlopen(path(name), RTLD_NOW | RTLD_NOLOAD);
}

/* dlopen `name' expecting failure, and check that nothing stayed. */
static void expect_fail(const char *label, const char *name,
			const char *err_has, const char *err_has2)
{
	struct census before = census(NULL);
	void *h = t_dlopen(path(name), RTLD_NOW);
	const char *e = _rtld_dlerror();
	struct census after = census(NULL);

	t_puts("  [");
	t_puts(label);
	t_puts("] dlerror: ");
	t_puts(e ? e : "(none)");
	t_puts("\n");
	t_check("dlopen fails", h == NULL);
	t_check("dlerror names the object that failed",
		e && has_sub(e, err_has) && has_sub(e, path(name)));
	if (err_has2)
		t_check("dlerror says why", e && has_sub(e, err_has2));
	t_check("dlerror is cleared once read", _rtld_dlerror() == NULL);
	t_check("no object left behind",
		after.n == before.n && !nl("liba.so") && !nl("libb.so") &&
			!nl(name));
	t_check("adds and removals balance", after.net == before.net);
	t_check("nothing left mapped",
		mapped("liba.so") == 0 && mapped("libb.so") == 0 &&
			mapped(name) == 0);
}

/* The module id libtd.so gets, and that it loads and works. */
static size_t td_modid(void)
{
	void *h = t_dlopen(path("libtd.so"), RTLD_NOW);
	int (*f)(void) = h ? (int (*)(void))t_dlsym(h, "td_get") : NULL;
	size_t id = census("libtd.so").modid;

	t_check("libtd.so loads and its TLS reads", f && f() == 5);
	if (h)
		_rtld_dlclose(h);
	return id;
}

int tmain(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2)
		return 2;
	g_dir = argv[1];

	size_t id0 = td_modid();
	t_check("libtd.so has a TLS module id", id0 != 0);

	t_puts("missing dependency two levels down (liba -> libb -> libgone)\n");
	expect_fail("tree 1", "liba.so", "libgone.so", "no such file");
	expect_fail("tree 2", "liba.so", "libgone.so", "no such file");
	t_puts("the dependency in the middle on its own\n");
	expect_fail("mid", "libb.so", "libgone.so", "no such file");
	t_check("the TLS module id liba.so took is given back",
		td_modid() == id0);

	t_puts("other failures after the object is taken\n");
	expect_fail("truncated", "libtrunc.so", "libtrunc.so", "cannot read");
	expect_fail("truncated again", "libtrunc.so", "libtrunc.so",
		    "cannot read");
	expect_fail("not an object", "libtext.so", "libtext.so",
		    "not a valid shared object");
	expect_fail("missing", "libnothere.so", "libnothere.so",
		    "no such file");
	expect_fail("static TLS", "libiebig.so", "libiebig.so", "static TLS");
	expect_fail("static TLS again", "libiebig.so", "libiebig.so",
		    "static TLS");

	t_puts("static TLS space taken by a load that failed later\n");
	expect_fail("static TLS, missing dependency", "libiedep.so",
		    "libgone.so", "no such file");
	expect_fail("static TLS, missing dependency again", "libiedep.so",
		    "libgone.so", "no such file");
	{
		void *h = t_dlopen(path("libieok.so"), RTLD_NOW);
		int (*f)(void) =
			h ? (int (*)(void))t_dlsym(h, "ieok_get") : NULL;

		if (!h) {
			t_puts("  dlerror: ");
			t_puts(_rtld_dlerror());
			t_puts("\n");
		}
		t_check("the space was given back: libieok.so loads", h != NULL);
		t_check("and its initial-exec TLS reads", f && f() == 3);
	}

	t_puts("a good library still loads\n");
	{
		void *h = t_dlopen(path("libok.so"), RTLD_NOW);
		int (*f)(void) = h ? (int (*)(void))t_dlsym(h, "ok_value") :
				     NULL;

		t_check("libok.so loads", h != NULL);
		t_check("and works", f && f() == 42);
		if (h)
			_rtld_dlclose(h);
		t_check("and closes", mapped("libok.so") == 0);
	}

	t_puts("the missing dependency appears: the same name now loads\n");
	if (t_sys(H_RENAME, (long)path("libgone.so.keep"),
		  (long)path("libgone.so"), 0, 0, 0, 0) != 0) {
		t_check("rename libgone.so.keep", 0);
	} else {
		void *h = t_dlopen(path("liba.so"), RTLD_NOW);
		int (*f)(void) = h ? (int (*)(void))t_dlsym(h, "a_value") :
				     NULL;

		if (!h) {
			t_puts("  dlerror: ");
			t_puts(_rtld_dlerror());
			t_puts("\n");
		}
		t_check("liba.so loads", h != NULL);
		t_check("and calls through both dependencies", f && f() == 80);
		void *h2 = t_dlopen(path("liba.so"), RTLD_NOW);
		t_check("a second dlopen finds the same object", h2 == h);
		if (h2)
			_rtld_dlclose(h2);
		if (h)
			_rtld_dlclose(h);
		t_check("and both close", mapped("liba.so") == 0 &&
						  mapped("libgone.so") == 0);
	}

	return t_fails ? 1 : 0;
}
