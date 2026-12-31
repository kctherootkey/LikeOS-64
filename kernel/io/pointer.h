// LikeOS -- how the kernel prints pointers
//
// The kernel lies at an address nobody outside may learn, and a message in
// the log is outside.  So a plain %p prints a number that is the same for
// the same pointer until the next boot, but says nothing about where that
// is.  For the cases where more is wanted there are, in kprintf() and in the
// wireless drivers' printk():
//
//   %p        the hash of the pointer
//   %pK       for what a program reads: the address itself if the process
//             may see addresses (g_kptr_restrict), otherwise zeros
//   %pS       name+0x12/0x80 for an address in the kernel
//   %ps       the name alone
//   %pB       like %pS, for a return address in a stack trace
//   %px       the address itself: only where that is the point
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_POINTER_H_
#define _KERNEL_POINTER_H_

#include <kernel/ke/kallsyms.h>
#include <kernel/uapi/types.h>

/* The text for a pointer whose conversion has `ext' behind the 'p'.  It goes
 * into buf[KSYM_SYMBOL_LEN]; returns how many characters of `ext' belong to
 * the conversion.  Any context. */
int pointer_text(char *buf, const char *ext, const void *ptr);

/* Who may see the kernel's addresses (/proc/sys/kernel/kptr_restrict).
 * 0: %pK is as %p.  1: root.  2: nobody. */
extern int g_kptr_restrict;

/* May /proc/kallsyms show addresses to one who is, or is not, root? */
static inline int kernel_addresses_shown(int root)
{
	return root && __atomic_load_n(&g_kptr_restrict, __ATOMIC_RELAXED) < 2;
}

/* Makes the key of the hash; until then %p prints (____ptrval____).  Called
 * when there are random numbers. */
void pointer_hash_init(void);

#endif /* _KERNEL_POINTER_H_ */
