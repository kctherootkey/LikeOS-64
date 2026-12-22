/*
 * Constructor and destructor arrays for the main executable.
 *
 * An ELF program's constructors -- functions marked
 * __attribute__((constructor)), and every C++ static initialiser -- are listed
 * in .init_array, and something has to walk that list before main() runs.  The
 * dynamic linker does it for shared libraries but deliberately skips the main
 * object (rtld_init_dso: `if (d->initialized || d->is_main) return;`), because
 * on a conventional system the C runtime start-up code does that one.  Ours did
 * not, so no executable's constructors had ever run.
 *
 * That fails silently, which is what makes it nasty: nothing reports an error,
 * the program simply starts with whatever state the constructors were supposed
 * to establish still missing.  NetSurf is the case that exposed it -- libnsfb
 * registers each display surface from a constructor, so with none of them
 * running the browser found no surfaces at all, picked a NULL name for the
 * default one and dereferenced it.
 *
 * A dynamic executable's arrays are found through its own dynamic section
 * (DT_PREINIT_ARRAY, DT_INIT_ARRAY, DT_FINI_ARRAY), located from the program
 * headers the kernel passes in the auxiliary vector.  The bracketing symbols
 * cannot be relied on there: this code is in libc.so, so it sees them only if
 * the program exports them, and a program linked with a version script that
 * keeps everything local (Chromium's) exports neither -- its constructors
 * never ran.
 *
 * A static program has no dynamic section; there the symbols come from the
 * linker script, which already brackets both sections.  They are weak so a
 * program linked without either section still links: start and end then
 * compare equal and the loops do nothing.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stddef.h>
#include <stdint.h>
#include <elf.h>
#include <sys/auxv.h>

/* Entries are called with (argc, argv, envp).  Constructors written in C take
 * no arguments and ignore them; passing them is what the reference runtime
 * does, and some code does declare the three-argument form. */
typedef void (*init_fn_t)(int, char **, char **);
typedef void (*fini_fn_t)(void);

extern init_fn_t __preinit_array_start[] __attribute__((weak));
extern init_fn_t __preinit_array_end[] __attribute__((weak));
extern init_fn_t __init_array_start[] __attribute__((weak));
extern init_fn_t __init_array_end[] __attribute__((weak));
extern fini_fn_t __fini_array_start[] __attribute__((weak));
extern fini_fn_t __fini_array_end[] __attribute__((weak));

static int fini_done;

struct main_arrays {
	init_fn_t *preinit, *init;
	fini_fn_t *fini;
	size_t npreinit, ninit, nfini;
};

/* The main program's arrays from its dynamic section; 0 when it has none
 * (a static program). */
static int main_dynamic_arrays(struct main_arrays *a)
{
	const Elf64_Phdr *ph = (const Elf64_Phdr *)getauxval(AT_PHDR);
	unsigned long phnum = getauxval(AT_PHNUM);
	const Elf64_Dyn *dyn = NULL;
	uintptr_t bias = 0;
	unsigned long i;
	int have_bias = 0;

	if (!ph || !phnum)
		return 0;
	for (i = 0; i < phnum; i++) {
		if (ph[i].p_type == PT_PHDR) {
			bias = (uintptr_t)ph - (uintptr_t)ph[i].p_vaddr;
			have_bias = 1;
		}
	}
	/* A dynamic program has PT_PHDR; without it, the symbols below. */
	for (i = 0; i < phnum; i++)
		if (ph[i].p_type == PT_DYNAMIC)
			dyn = (const Elf64_Dyn *)(ph[i].p_vaddr + bias);
	if (!dyn || !have_bias)
		return 0;

	for (; dyn->d_tag != DT_NULL; dyn++) {
		switch (dyn->d_tag) {
		case DT_PREINIT_ARRAY:
			a->preinit = (init_fn_t *)(dyn->d_un.d_ptr + bias);
			break;
		case DT_PREINIT_ARRAYSZ:
			a->npreinit = dyn->d_un.d_val / sizeof(init_fn_t);
			break;
		case DT_INIT_ARRAY:
			a->init = (init_fn_t *)(dyn->d_un.d_ptr + bias);
			break;
		case DT_INIT_ARRAYSZ:
			a->ninit = dyn->d_un.d_val / sizeof(init_fn_t);
			break;
		case DT_FINI_ARRAY:
			a->fini = (fini_fn_t *)(dyn->d_un.d_ptr + bias);
			break;
		case DT_FINI_ARRAYSZ:
			a->nfini = dyn->d_un.d_val / sizeof(fini_fn_t);
			break;
		default:
			break;
		}
	}
	return 1;
}

/* The main program's arrays: from the dynamic section, or else from the
 * linker-script symbols. */
static void main_arrays(struct main_arrays *a)
{
	a->preinit = a->init = NULL;
	a->fini = NULL;
	a->npreinit = a->ninit = a->nfini = 0;
	if (main_dynamic_arrays(a))
		return;
	if (__preinit_array_start && __preinit_array_end) {
		a->preinit = __preinit_array_start;
		a->npreinit =
			(size_t)(__preinit_array_end - __preinit_array_start);
	}
	if (__init_array_start && __init_array_end) {
		a->init = __init_array_start;
		a->ninit = (size_t)(__init_array_end - __init_array_start);
	}
	if (__fini_array_start && __fini_array_end) {
		a->fini = __fini_array_start;
		a->nfini = (size_t)(__fini_array_end - __fini_array_start);
	}
}

/* Run before main().  Called from crt1. */
/* An entry of 0 or -1 is a placeholder some linkers leave, not a
 * function. */
#define ARRAY_FN_OK(f) ((f) && (uintptr_t)(f) != (uintptr_t)-1)

void __libc_run_init_array(int argc, char **argv, char **envp)
{
	struct main_arrays a;
	size_t i;

	main_arrays(&a);
	/* .preinit_array first, as the standard requires: it exists precisely
	 * so a few things can run ahead of ordinary constructors. */
	for (i = 0; i < a.npreinit; i++)
		if (ARRAY_FN_OK(a.preinit[i]))
			a.preinit[i](argc, argv, envp);
	for (i = 0; i < a.ninit; i++)
		if (ARRAY_FN_OK(a.init[i]))
			a.init[i](argc, argv, envp);
}

/* Run at exit, in REVERSE order -- a destructor must be able to rely on
 * everything constructed after it still being intact when it runs.
 *
 * Guarded against running twice: exit() calls this, and so does the return
 * path from main(), and a program that calls exit() from inside main would
 * otherwise tear everything down twice. */
void __libc_run_fini_array(void)
{
	struct main_arrays a;
	size_t i;

	if (fini_done)
		return;
	fini_done = 1;

	main_arrays(&a);
	i = a.nfini;
	while (i > 0) {
		i--;
		if (ARRAY_FN_OK(a.fini[i]))
			a.fini[i]();
	}
}
