/*
 * Where libraries are placed: in the area the kernel chooses, at the
 * alignment they ask for, in one piece of which closing leaves nothing; and
 * a library there is no room for is refused with nothing left behind.
 *
 * With an argument it prints the address of its library and of the loader,
 * for the script to compare over several runs.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "t.h"

#define H_READ 0
#define H_OPEN 2
#define H_CLOSE 3
#define H_PRLIMIT 302
#define RLIMIT_AS 9
#define ROUNDS 1000

struct phdr {
	unsigned int p_type, p_flags;
	unsigned long p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};
struct phdr_info {
	unsigned long dlpi_addr;
	const char *dlpi_name;
	const struct phdr *dlpi_phdr;
	unsigned short dlpi_phnum;
	unsigned long long dlpi_adds, dlpi_subs;
	size_t dlpi_tls_modid;
	void *dlpi_tls_data;
};
int _rtld_iterate_phdr(int (*cb)(struct phdr_info *, size_t, void *), void *);

struct extent {
	unsigned long in, lo, hi; /* an address inside; the range it covers */
};

static int extent_cb(struct phdr_info *i, size_t sz, void *data)
{
	struct extent *e = data;
	unsigned long lo = ~0UL, hi = 0;

	(void)sz;
	for (int k = 0; k < i->dlpi_phnum; k++) {
		const struct phdr *p = &i->dlpi_phdr[k];
		unsigned long a = i->dlpi_addr + p->p_vaddr;

		if (p->p_type != 1)
			continue;
		if ((a & ~4095UL) < lo)
			lo = a & ~4095UL;
		if (((a + p->p_memsz + 4095) & ~4095UL) > hi)
			hi = (a + p->p_memsz + 4095) & ~4095UL;
	}
	if (e->in >= lo && e->in < hi) {
		e->lo = lo;
		e->hi = hi;
		return 1;
	}
	return 0;
}

/* The mappings of this process, as text. */
static char g_maps[1 << 18];

static void read_maps(void)
{
	long fd = t_sys(H_OPEN, (long)"/proc/self/maps", 0, 0, 0, 0, 0);
	size_t len = 0;
	long r;

	while ((r = t_sys(H_READ, fd, (long)(g_maps + len),
			  (long)(sizeof(g_maps) - 1 - len), 0, 0, 0)) > 0)
		len += (size_t)r;
	g_maps[len] = 0;
	t_sys(H_CLOSE, fd, 0, 0, 0, 0, 0);
}

static unsigned long hex(const char **p)
{
	unsigned long v = 0;

	for (;; (*p)++) {
		char c = **p;

		if (c >= '0' && c <= '9')
			v = v * 16 + (unsigned long)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v = v * 16 + (unsigned long)(c - 'a' + 10);
		else
			return v;
	}
}

struct census {
	unsigned long n, bytes; /* all mappings */
	unsigned long inside; /* bytes mapped within [lo, hi) */
	unsigned long none; /* PROT_NONE bytes */
};

static struct census census(unsigned long lo, unsigned long hi)
{
	struct census c = { 0, 0, 0, 0 };
	const char *p = g_maps;

	read_maps();
	while (*p) {
		unsigned long a = hex(&p), b;

		p++;
		b = hex(&p);
		c.n++;
		c.bytes += b - a;
		if (p[1] == '-' && p[2] == '-' && p[3] == '-')
			c.none += b - a;
		if (b > lo && a < hi)
			c.inside += (b < hi ? b : hi) - (a > lo ? a : lo);
		while (*p && *p++ != '\n')
			;
	}
	return c;
}

static void put_hex(unsigned long v)
{
	char b[20];
	int i = 19;

	b[i] = 0;
	do {
		b[--i] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v);
	t_puts(b + i);
}

static struct extent extent_of(void *h, const char *sym)
{
	struct extent e = { 0, 0, 0 };

	e.in = h ? (unsigned long)t_dlsym(h, sym) : 0;
	if (e.in)
		_rtld_iterate_phdr(extent_cb, &e);
	return e;
}

/* The address-space limit, in bytes above what is mapped now; 0: as at
 * start.  The hard limit stays: only a privileged process can raise it. */
static void limit_as(unsigned long room)
{
	static unsigned long start[2];
	unsigned long lim[2];

	if (!start[1])
		t_sys(H_PRLIMIT, 0, RLIMIT_AS, 0, (long)start, 0, 0);
	lim[0] = room ? census(0, 0).bytes + room : start[0];
	lim[1] = start[1];
	t_check(room ? "limit set" : "limit lifted",
		t_sys(H_PRLIMIT, 0, RLIMIT_AS, (long)lim, 0, 0, 0) == 0);
}

static int has(const char *s, const char *sub)
{
	size_t n = t_strlen(sub);

	for (; s && *s; s++) {
		size_t k = 0;

		while (k < n && s[k] == sub[k])
			k++;
		if (k == n)
			return 1;
	}
	return 0;
}

static void one(const char *lib, const char *sym, unsigned long align)
{
	struct census before, open, after;
	struct extent e;
	void *h;

	t_puts(lib);
	t_puts("\n");
	/* Once, so that what the loader keeps for itself is there. */
	h = t_dlopen(lib, RTLD_NOW);
	t_check("opens", h != NULL);
	if (!h)
		return;
	_rtld_dlclose(h);
	before = census(0, 0);
	h = t_dlopen(lib, RTLD_NOW);
	e = extent_of(h, sym);
	open = census(e.lo, e.hi);
	t_check("lies at its alignment", e.lo && !(e.lo & (align - 1)));
	t_check("its whole range is mapped or reserved",
		e.hi > e.lo && open.inside == e.hi - e.lo);
	t_check("nothing else was mapped for it",
		open.bytes - before.bytes == e.hi - e.lo);
	t_check("closes", h && _rtld_dlclose(h) == 0);
	after = census(e.lo, e.hi);
	t_check("and its range is free again",
		after.inside == 0 && after.bytes == before.bytes &&
			after.n == before.n);

	int bad = 0;
	for (int i = 0; i < ROUNDS; i++) {
		h = t_dlopen(lib, RTLD_NOW);
		if (!h || !t_dlsym(h, sym) || _rtld_dlclose(h) != 0)
			bad++;
	}
	after = census(0, 0);
	t_check("1000 times opened and closed", bad == 0);
	t_check("nothing left mapped",
		after.n == before.n && after.bytes == before.bytes);

	/* Less room than the library needs. */
	limit_as(4096);
	h = t_dlopen(lib, RTLD_NOW);
	const char *why = _rtld_dlerror();
	limit_as(0);
	t_check("without room for it, it is refused",
		!h && has(why, "no address space"));
	after = census(0, 0);
	t_check("and nothing is left mapped",
		after.n == before.n && after.bytes == before.bytes);
	if (align > 4096) {
		/* Room for the library, not for finding its alignment. */
		limit_as(e.hi - e.lo + 4096);
		h = t_dlopen(lib, RTLD_NOW);
		limit_as(0);
		if (h)
			_rtld_dlclose(h);
		after = census(0, 0);
		t_check("nothing left with room for the library only",
			after.n == before.n && after.bytes == before.bytes);
	}
	h = t_dlopen(lib, RTLD_NOW);
	t_check("with room again it opens", h && t_dlsym(h, sym));
	if (h)
		_rtld_dlclose(h);
}

int tmain(int argc, char **argv, char **envp)
{
	(void)argv;
	(void)envp;
	if (argc > 1) {
		void *h = t_dlopen("libres.so", RTLD_NOW);

		put_hex((unsigned long)(h ? t_dlsym(h, "res_val") : NULL));
		t_puts(" ");
		put_hex((unsigned long)_rtld_dlopen_from);
		t_puts("\n");
		return h ? 0 : 1;
	}
	t_puts("t_place\n");
	one("libres.so", "res_val", 4096);
	one("liblal.so", "al_x", 0x200000);
	return t_fails ? 1 : 0;
}
