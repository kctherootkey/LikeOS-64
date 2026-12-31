// LikeOS -- the kernel's own symbols
//
// Everything here can be called from any context (interrupts, NMI, a crash
// report): nothing is allocated, no lock is taken, and only the read-only
// table is read which host/kallsyms.py puts into the kernel image.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_KALLSYMS_H_
#define _KERNEL_KALLSYMS_H_

#include <kernel/uapi/types.h>

/* Room for any symbol's name with its 0. */
#define KSYM_NAME_LEN 256
/* Room for what the sprint_ functions write: name+0x123/0x456. */
#define KSYM_SYMBOL_LEN (KSYM_NAME_LEN + 40)

/* Is the address inside the kernel's code? */
int kernel_text_address(uint64_t addr);

/* The symbol an address belongs to: its name goes into name[KSYM_NAME_LEN],
 * and the distance from its start and its size to *offset and *size (either
 * may be NULL).  Returns name, or NULL when the address is not one of the
 * kernel image's. */
const char *kallsyms_lookup(uint64_t addr, uint64_t *size, uint64_t *offset,
			    char *name);

/* The address of the symbol with this name, or 0.  Goes through the whole
 * table: not for anything that runs often. */
uint64_t kallsyms_lookup_name(const char *name);

/* The table's entries by number: 1 and the entry, or 0 behind the last one.
 * *type is the letter nm prints. */
int kallsyms_get(uint32_t index, uint64_t *addr, char *type, char *name);

/* The table as text, a line "address type name" for each symbol: the piece
 * of it from byte `off' on, at most `cap' bytes into buf; returns how many, 0
 * at the end.  The addresses are zeros unless `show'.  *where, 0 at first, is
 * where the reader remembers its place between two calls, so that reading
 * on does not begin at the top; two callers may share it. */
long kallsyms_read(uint64_t *where, uint64_t off, char *buf, long cap,
		   int show);

/* name+0x12/0x80, or the plain number when it is no symbol's.  They return
 * the length and write at most KSYM_SYMBOL_LEN bytes. */
int sprint_symbol(char *buf, uint64_t addr);
/* Only the name. */
int sprint_symbol_no_offset(char *buf, uint64_t addr);
/* For an address a call returns to: a call can be the last instruction of a
 * function, and then it returns to the beginning of the next one. */
int sprint_backtrace(char *buf, uint64_t addr);

#endif /* _KERNEL_KALLSYMS_H_ */
