/* sprint_symbol() and its relatives for kernel code in a host program that
 * has no kernel image and so no symbol table: every address is written as
 * the number it is, as the kernel does with an address of no symbol.  And
 * the process %pK asks about, in a program that has none.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/ke/cred.h>
#include <kernel/ke/kallsyms.h>

__attribute__((weak)) cred_t *current_cred(void)
{
	return 0;
}

static int plain(char *buf, uint64_t addr)
{
	int n = 0;

	buf[n++] = '0';
	buf[n++] = 'x';
	for (int shift = 60; shift >= 0; shift -= 4)
		buf[n++] = "0123456789abcdef"[(addr >> shift) & 15];
	buf[n] = 0;
	return n;
}

int sprint_symbol(char *buf, uint64_t addr)
{
	return plain(buf, addr);
}

int sprint_symbol_no_offset(char *buf, uint64_t addr)
{
	return plain(buf, addr);
}

int sprint_backtrace(char *buf, uint64_t addr)
{
	return plain(buf, addr);
}
