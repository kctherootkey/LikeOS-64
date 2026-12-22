/*
 * <execinfo.h> -- the calling thread's stack as an array of return
 * addresses, and their symbolic names.
 *
 * backtrace() unwinds with _Unwind_Backtrace when the program has an unwinder
 * (a C++ runtime brings one); otherwise it follows the frame-pointer chain as
 * far as it stays inside the thread's stack.  backtrace_symbols_fd() allocates
 * no memory and takes no lock, so a crash handler may call it; the first
 * backtrace() of a process may have to let the unwinder set itself up, so a
 * crash handler should make one call early.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _EXECINFO_H
#define _EXECINFO_H

#ifdef __cplusplus
extern "C" {
#endif

/* Store up to `size' return addresses, innermost first; the number stored. */
int backtrace(void **buffer, int size);

/* One malloc'd block: `size' strings "object(symbol+0xoffset) [0xaddress]"
 * (parts not known are left out), freed with a single free(). */
char **backtrace_symbols(void *const *buffer, int size);

/* The same lines written to `fd', one per address. */
void backtrace_symbols_fd(void *const *buffer, int size, int fd);

#ifdef __cplusplus
}
#endif

#endif /* _EXECINFO_H */
