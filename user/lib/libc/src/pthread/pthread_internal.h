/*
 * LikeOS POSIX Threads - Internal Definitions
 *
 * Shared internal structures between pthread implementation files.
 * Not part of the public API.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _PTHREAD_INTERNAL_H
#define _PTHREAD_INTERNAL_H

#include "../../include/pthread.h"
#include "../../include/sched.h"

/* Thread-specific data: PTHREAD_KEYS_MAX keys in all.  The values of the
 * first MAX_TSD_KEYS live in the TCB; the rest in an extension block the
 * thread maps the first time it stores one of them (tsd_ext). */
#define MAX_TSD_KEYS 128
#define TSD_KEYS_TOTAL 1024
#define TSD_EXT_KEYS (TSD_KEYS_TOTAL - MAX_TSD_KEYS)

/* Bytes the dynamic loader reserves at and above the thread pointer for this
 * structure.  The TCB lives INSIDE the TLS allocation so that %fs:0 is both
 * the ABI self-pointer and the start of struct __pthread; see rtld_init_tls()
 * in user/lib/rtld/rtld.c, where RTLD_TCB_RESERVE must hold the same value.
 * A static assertion below fails the build if the structure outgrows it. */
#define LIKEOS_TCB_RESERVE 2048

// Thread states
#define THREAD_STATE_RUNNING    0
#define THREAD_STATE_EXITED     1
#define THREAD_STATE_DETACHED   2
#define THREAD_STATE_JOINED     3

/*
 * Thread Control Block (TCB) - Internal structure for pthread_t
 * 
 * This structure is allocated at the high end of each thread's stack region.
 * The 'self' pointer at offset 0 allows FS:0 to point to the TCB itself.
 */
struct __pthread {
    // Self pointer (must be first for TLS access via FS:[0])
    struct __pthread* self;
    
    // Thread identity
    pid_t tid;                      // Thread ID from kernel
    volatile int tid_futex;         // Futex for join (cleared on exit by CLONE_CHILD_CLEARTID)
    
    // Thread state
    volatile int state;             // THREAD_STATE_*
    void* retval;                   // Return value from thread function
    
    // Stack information
    void* stack_base;               // mmap'd region base
    size_t stack_guard;             // Stack canary — MUST stay at offset 0x28 (%fs:0x28)
    size_t stack_size;              // Total size including guard
    size_t guard_size;              // Guard page size
    
    /* Whoever CASes this 0 -> 1 owns freeing the stack, and nobody else may
     * touch it.
     *
     * Without a single claim, pthread_exit() and pthread_detach() each decided
     * independently and could BOTH decline: a detach arriving after
     * pthread_exit() had already read detach_state as JOINABLE, but before the
     * kernel cleared tid_futex, left the exit taking the joinable path (leave
     * the stack for a joiner) and the detach taking its "not finished yet"
     * path (leave it for the exit).  Since the detach is precisely the
     * statement that nobody will ever join, the stack was then orphaned -- 2 MB
     * plus a guard page per thread, for good.  A thread pool that detaches
     * each worker as it finishes hits that window constantly. */
    volatile int stack_claim;

    // Attributes (copied from pthread_attr_t at creation)
    int detach_state;
    cpu_set_t cpuset;
    int cpuset_valid;
    
    // TLS/TSD support
    void* tsd_values[MAX_TSD_KEYS];  // Thread-specific data values
    
    // Robust mutexes this thread holds.  list.next is NULL until the thread
    // locks its first one, which is when the kernel is told of the list
    // (pthread_mutex.c).
    struct robust_list_head robust_list;
    
    // Linked list of all threads (for cleanup)
    struct __pthread* next;
    struct __pthread* prev;
    
    // Start routine and argument (saved for stack traces/debugging)
    void* (*start_routine)(void*);
    void* start_arg;
    
    // Cancellation state (stub)
    int cancel_state;
    int cancel_type;
    int canceled;

    // Allocator per-thread state (owned by src/malloc/malloc.c)
    void* malloc_tcache;            // Per-thread allocation cache (or dead sentinel)
    void* malloc_arena;             // Arena this thread is attached to

    /* errno, per POSIX: one copy PER THREAD.
     *
     * It used to be a single process-wide global, which is not merely a
     * standards deviation -- it silently breaks any code that tests errno
     * after a failed call, because another thread's syscall (or one of the
     * libc functions that deliberately zero errno) can overwrite it in
     * between.  libxcb decides an X connection is dead unless a failing
     * read reports EAGAIN or EINTR, so a mail client with worker threads
     * lost its display at random: the read failed with EAGAIN as usual and
     * a different thread had already replaced the value by the time it was
     * read back.
     *
     * Carved out of the padding below, so every preceding offset is
     * unchanged -- stack_guard in particular must stay at %fs:0x28. */
    int errno_val;

    // Padding to ensure alignment
    char _pad[28];
	/* Thread name, pthread_setname_np().  Fixed 16 bytes INCLUDING the
	 * terminator, the size every conventional Unix uses, so ported code's
	 * truncation expectations hold.  At the END of the struct: the front
	 * is ABI (self at %fs:0, the canary at %fs:0x28 -- the static asserts
	 * below guard exactly that). */
	char name[16];

	/* The handlers pthread_cleanup_push() installed and pthread_cleanup_pop()
	 * has not yet removed, innermost first; pthread_exit() runs them.  Each
	 * record lives in the frame of the block that pushed it. */
	struct __ptcb *cleanup;

	/* Values of keys MAX_TSD_KEYS .. TSD_KEYS_TOTAL-1, TSD_EXT_KEYS of
	 * them, or NULL until one is stored (pthread_tsd.c). */
	void **tsd_ext;

	/* The thread's locale from uselocale(), NULL for the global one
	 * (src/locale/locale.c). */
	void *locale;
};

/* The calling thread's kernel id, from its TCB.
 *
 * Every lock and unlock used to ask the kernel with a gettid() syscall --
 * for a plain mutex too, where the answer is only recorded -- and a thread
 * living in GLib takes and releases locks by the hundred thousand per
 * second, so it spent most of its time entering and leaving the kernel.
 * A WebKit process on a busy page showed 100% CPU with `gettid' as the
 * last syscall of every busy thread.
 *
 * The TCB's tid is written by the kernel at clone (CLONE_PARENT_SETTID) and
 * by __pthread_init_main for the main thread; fork refreshes it in the
 * child (__pthread_fork_child).  Zero means "not yet known": the loader's
 * and the kernel's bootstrap TLS blocks are zero-filled, and a thread can
 * in principle run before its creator's clone returns -- both fall back to
 * the syscall.  A vfork child shares its parent's TCB and therefore reads
 * the parent's id, which is what the vfork discipline (nothing but exec or
 * _exit) already assumes. */
static inline pid_t __pthread_tid(void)
{
	struct __pthread *tcb;
	__asm__ volatile("mov %%fs:0, %0" : "=r"(tcb));
	pid_t tid = tcb ? tcb->tid : 0;
	if (tid <= 0)
		tid = gettid();
	return tid;
}

/* The futex calls of the synchronisation objects.
 *
 * `shared' is the object's process-shared attribute.  A private futex is
 * keyed by the process and the ADDRESS of the word, which is the quicker
 * form but never meets a waiter that sleeps on the same word through another
 * mapping, in this process or another; the shared form is keyed by the memory
 * itself.  Waiter and waker must agree, so every wait and every wake of an
 * object goes through these with the object's own attribute. */
extern int futex_wait(volatile int *uaddr, int val,
		      const struct timespec *timeout);
extern int futex_wait_shared(volatile int *uaddr, int val,
			     const struct timespec *timeout);
extern int futex_wake(volatile int *uaddr, int count);
extern int futex_wake_shared(volatile int *uaddr, int count);
extern int __futex_wait_deadline(volatile int *uaddr, int val,
				 const struct timespec *abstime, int clock_id,
				 int shared);

static inline void __pt_futex_wait(volatile int *uaddr, int val, int shared)
{
	if (shared)
		futex_wait_shared(uaddr, val, NULL);
	else
		futex_wait(uaddr, val, NULL);
}

static inline void __pt_futex_wake(volatile int *uaddr, int count, int shared)
{
	if (shared)
		futex_wake_shared(uaddr, count);
	else
		futex_wake(uaddr, count);
}

/* The loader reserves exactly LIKEOS_TCB_RESERVE bytes at the thread pointer
 * for this structure.  If it ever outgrows that, threads would scribble past
 * the end of their TLS allocation — fail the build instead. */
_Static_assert(sizeof(struct __pthread) <= LIKEOS_TCB_RESERVE,
	       "struct __pthread outgrew the loader's TCB reserve "
	       "(raise RTLD_TCB_RESERVE in user/lib/rtld/rtld.c and "
	       "LIKEOS_TCB_RESERVE here together)");

/* %fs:0 is the self-pointer and %fs:0x28 the stack canary: both are fixed by
 * the ABI and by compiler-generated code, so their offsets are not ours to
 * change. */
_Static_assert(__builtin_offsetof(struct __pthread, self) == 0,
	       "self must be at offset 0 (%fs:0)");
_Static_assert(__builtin_offsetof(struct __pthread, stack_guard) == 0x28,
	       "stack_guard must be at offset 0x28 (%fs:0x28)");

/* stack_guard must sit at exactly offset 0x28 so GCC's -fstack-protector
 * finds the canary via %fs:0x28.  Tighten the layout here if this fires. */
_Static_assert(__builtin_offsetof(struct __pthread, stack_guard) == 0x28,
               "stack_guard must be at offset 0x28 (%fs:0x28 canary slot)");

// Get current thread's TCB
static inline struct __pthread* __pthread_self(void) {
    struct __pthread* tcb;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(tcb));
    return tcb;
}

// TSD destructor caller (defined in pthread_tsd.c)
extern void __pthread_tsd_run_destructors(void);
extern volatile int __tsd_lock;

// Destructors for this thread's `thread_local` objects, registered through
// __cxa_thread_atexit_impl (defined in stdlib/cxa_atexit.c).  Distinct from the
// TSD destructors above: those belong to a pthread_key_t and are keyed by it,
// these belong to an object the compiler laid out in this thread's TLS block.
extern void __libc_thread_finalize(void);

#endif /* _PTHREAD_INTERNAL_H */
