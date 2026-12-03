/* The local-socket harness (host/test-unix.sh): the host functions of
 * host/unix/uh.c and the kernel-side shim's (uk_shim.c) test hooks.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_UNIX_UK_H
#define HOST_UNIX_UK_H

void *h_calloc(unsigned long n);
void h_free(void *p);
void h_lock(void);
void h_unlock(void);
void h_wait(void);
void h_broadcast(void);
void h_yield(void);
void h_usleep(unsigned long us);
unsigned long long h_now_ms(void);
int h_vprintf(const char *fmt, __builtin_va_list ap);
void h_abort(void) __attribute__((noreturn));
void h_exit(int code) __attribute__((noreturn));
void *h_thread(void (*fn)(void *), void *arg);
void h_join(void *t);

extern int uk_released_entries;
extern int uk_poll_notifies;
/* The calling thread takes part in wake-ups (sched_wake_channel). */
void uk_register_task(void);
/* A plain file at `p' in the harness's name space. */
int uk_vfs_add_file(const char *p);

#endif
