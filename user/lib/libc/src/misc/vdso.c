/*
 * The vDSO: a small shared object the kernel maps into every process
 * (auxv AT_SYSINFO_EHDR) whose functions answer clock_gettime(),
 * gettimeofday(), time(), clock_getres() and getcpu() from a read-only data
 * page, without entering the kernel.  The symbols carry version LIKEOS_1.
 *
 * Looked up on first use rather than at startup, because a library's
 * constructor can read the clock before the C library has seen the auxiliary
 * vector: until it has, every call goes to the kernel and nothing is
 * remembered.  Once looked up the answer is final -- found, or not there, in
 * which case the wrappers keep making the system call.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <elf.h>
#include <stddef.h>
#include <string.h>
#include "vdso.h"

extern Elf64_auxv_t *__libc_auxv;

static const char *const vdso_names[VDSO_NSYMS] = {
	[VDSO_CLOCK_GETTIME] = "__vdso_clock_gettime",
	[VDSO_GETTIMEOFDAY] = "__vdso_gettimeofday",
	[VDSO_TIME] = "__vdso_time",
	[VDSO_GETCPU] = "__vdso_getcpu",
	[VDSO_CLOCK_GETRES] = "__vdso_clock_getres",
};

/* 0: not looked up yet; 1: done (each slot then holds the function or
 * NULL). */
static int vdso_done;
static void *vdso_fn[VDSO_NSYMS];

static int name_eq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* The number of symbols a DT_GNU_HASH table covers: one past the highest
 * index any bucket chain reaches. */
static size_t gnu_hash_count(const uint32_t *gh)
{
	uint32_t nbuckets = gh[0], symoffset = gh[1], bloom = gh[2];
	const uint32_t *buckets = gh + 4 + bloom * 2; /* 64-bit bloom words */
	const uint32_t *chain = buckets + nbuckets;
	uint32_t last = 0;

	for (uint32_t i = 0; i < nbuckets; i++)
		if (buckets[i] > last)
			last = buckets[i];
	if (last < symoffset)
		return symoffset;
	while (!(chain[last - symoffset] & 1))
		last++;
	return (size_t)last + 1;
}

/* Is version index `ndx' the definition named `want'? */
static int version_is(const Elf64_Verdef *vd, const char *strtab,
		      unsigned ndx, const char *want)
{
	for (;;) {
		if ((vd->vd_ndx & 0x7fff) == ndx && !(vd->vd_flags & VER_FLG_BASE)) {
			const Elf64_Verdaux *a =
				(const Elf64_Verdaux *)((const char *)vd +
							vd->vd_aux);
			return name_eq(strtab + a->vda_name, want);
		}
		if (!vd->vd_next)
			return 0;
		vd = (const Elf64_Verdef *)((const char *)vd + vd->vd_next);
	}
}

static void vdso_resolve(uintptr_t base)
{
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)base;
	const Elf64_Phdr *ph;
	const Elf64_Dyn *dyn = NULL;
	intptr_t bias = 0;
	int have_load = 0;

	if (memcmp(eh->e_ident, "\177ELF", 4) != 0 ||
	    eh->e_ident[4] != 2 /* 64-bit */)
		return;
	ph = (const Elf64_Phdr *)(base + eh->e_phoff);
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD && !have_load) {
			/* The image is mapped from its first byte at `base'. */
			bias = (intptr_t)base -
			       (intptr_t)(ph[i].p_vaddr - ph[i].p_offset);
			have_load = 1;
		} else if (ph[i].p_type == PT_DYNAMIC) {
			dyn = (const Elf64_Dyn *)ph[i].p_vaddr;
		}
	}
	if (!have_load || !dyn)
		return;
	dyn = (const Elf64_Dyn *)((uintptr_t)dyn + bias);

	const uint32_t *hash = NULL, *gnu_hash = NULL;
	const Elf64_Sym *symtab = NULL;
	const char *strtab = NULL;
	const Elf64_Versym *versym = NULL;
	const Elf64_Verdef *verdef = NULL;
	for (; dyn->d_tag != DT_NULL; dyn++) {
		uintptr_t p = (uintptr_t)dyn->d_un.d_ptr + bias;
		switch (dyn->d_tag) {
		case DT_HASH:
			hash = (const uint32_t *)p;
			break;
		case DT_GNU_HASH:
			gnu_hash = (const uint32_t *)p;
			break;
		case DT_SYMTAB:
			symtab = (const Elf64_Sym *)p;
			break;
		case DT_STRTAB:
			strtab = (const char *)p;
			break;
		case DT_VERSYM:
			versym = (const Elf64_Versym *)p;
			break;
		case DT_VERDEF:
			verdef = (const Elf64_Verdef *)p;
			break;
		}
	}
	if (!symtab || !strtab || (!hash && !gnu_hash))
		return;
	size_t nsyms = hash ? hash[1] : gnu_hash_count(gnu_hash);

	for (size_t i = 1; i < nsyms; i++) {
		const Elf64_Sym *s = &symtab[i];
		int type = ELF64_ST_TYPE(s->st_info);
		int bind = ELF64_ST_BIND(s->st_info);

		if (s->st_shndx == 0 || (type != STT_FUNC && type != STT_NOTYPE) ||
		    (bind != STB_GLOBAL && bind != STB_WEAK))
			continue;
		if (versym && verdef &&
		    !version_is(verdef, strtab, versym[i] & 0x7fff, "LIKEOS_1"))
			continue;
		for (int k = 0; k < VDSO_NSYMS; k++)
			if (!vdso_fn[k] && name_eq(strtab + s->st_name,
						   vdso_names[k]))
				vdso_fn[k] = (void *)((uintptr_t)s->st_value +
						      bias);
	}
}

void *__libc_vdso_sym(int which)
{
	if (__atomic_load_n(&vdso_done, __ATOMIC_ACQUIRE))
		return vdso_fn[which];
	/* The auxiliary vector is not known yet: ask the kernel this time. */
	if (!__libc_auxv)
		return NULL;
	/* Several threads may get here at once; they compute the same
	 * answer, and only the first to finish publishes it. */
	static int resolving;
	if (__atomic_exchange_n(&resolving, 1, __ATOMIC_ACQ_REL))
		return NULL; /* another thread is at it: the syscall for now */
	uintptr_t base = 0;
	for (Elf64_auxv_t *a = __libc_auxv; a->a_type != AT_NULL; a++)
		if (a->a_type == AT_SYSINFO_EHDR) {
			base = (uintptr_t)a->a_un.a_val;
			break;
		}
	if (base)
		vdso_resolve(base);
	__atomic_store_n(&vdso_done, 1, __ATOMIC_RELEASE);
	return vdso_fn[which];
}
