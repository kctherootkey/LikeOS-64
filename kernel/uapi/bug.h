// LikeOS — Central debug / assertion infrastructure
//
// Single place to define all kernel debugging macros.  Include this header
// (directly or via a per-subsystem header) in every kernel .c file so the
// assertions are uniformly available across the whole tree.
//
// Provided facilities:
//
//   BUG()                     Unconditional fatal kernel BUG.
//   BUG_ON(cond)              Fatal if cond is true.
//   WARN_ON(cond)             Print warning and continue; evaluates to cond.
//   WARN(cond, fmt, ...)      Warn with a custom message; evaluates to cond.
//   WARN_ON_ONCE(cond)        Like WARN_ON but fires at most once per site.
//   WARN_ONCE(cond, fmt, ...) Like WARN but fires at most once per site.
//   WARN_RATELIMIT(cond, ...) Rate-limited warning (≤ 10 per call site).
//   WARN_TAINT, WARN_TAINT_ONCE   WARN and WARN_ONCE (the kind of taint is
//                             not kept: every warning taints the kernel).
//   VM_BUG_ON(cond)           MM-specific fatal assertion (DEBUG builds only).
//   VM_WARN_ON(cond)          MM-specific non-fatal warning (DEBUG only).
//   BUILD_BUG_ON(cond)        Compile-time assertion, and its relatives.
//   lockdep_assert_held(lk)   Assert a lock is held (DEBUG only).
//   might_sleep(), in_atomic(), ...   kernel/ke/preempt.h
//   refcount_t                Hardened reference-counter type.
//   refcount_set/read/inc/dec_and_test/inc_not_zero  Refcount operations.
//   likely(x) / unlikely(x)  Branch-prediction hints.
//
// How BUG and WARN work: the site is a comparison and, out of the way, the
// two-byte instruction UD2.  It raises an exception that no correct code
// raises; the handler (kernel/ke/bug.c) finds the site in a table with its
// file, line and condition, prints them with the registers as they were and
// the calls that led there, and for a warning goes on behind the UD2.  A
// warning with a message prints that first, by an ordinary call.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_BUG_H_
#define _KERNEL_BUG_H_

#include <kernel/uapi/types.h>
#include <kernel/io/console.h> /* kprintf() */
#include <kernel/ke/preempt.h> /* irqs_disabled(), might_sleep() */

// panic() is declared in interrupt.h; forward-declared here so bug.h can be
// included without dragging in the full interrupt header.
extern void panic(const char *fmt, ...)
	__attribute__((noreturn, format(printf, 1, 2)));

// ============================================================================
// Branch-prediction hints
// ============================================================================
#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

// ============================================================================
// The table of BUG and WARN sites
//
// The three addresses are distances from the field itself, so nothing has to
// be corrected when the kernel is loaded somewhere else.
// ============================================================================
struct bug_entry {
	int32_t addr; /* the UD2 */
	int32_t file;
	int32_t cond; /* the condition as text, "" when there is none */
	uint16_t line;
	volatile uint16_t flags;
};

#define BUGFLAG_WARNING (1u << 0)
#define BUGFLAG_ONCE (1u << 1) /* report it the first time only */
#define BUGFLAG_DONE (1u << 2) /* ... which was */
#define BUGFLAG_PRINTED (1u << 3) /* __warn_printk() has begun the report */

/* Handles the UD2 of a site at regs' RIP: 1 when it was a warning, reported
 * if it had to be, and RIP now stands behind it; 0 when the exception has to
 * be treated as fatal.  `regs' is the frame of kernel/ke/interrupt.asm. */
int handle_bug_trap(uint64_t *regs);

/* The beginning of a warning's report, with its message. */
void __warn_printk(const char *fmt, ...)
	__attribute__((cold, format(printf, 1, 2)));
/* Prints the calls that led here. */
void dump_stack(void);
/* Counts a site's warnings: 0 once there have been enough. */
int __warn_ratelimit(int *count) __attribute__((cold));

/* ---- the parts of a crash report (kernel/ke/bug.c) ---- */

/* Between these two no other processor prints a report, and the caller stays
 * on this one (interrupts off, or percpu_preempt_disable()).  A report that
 * another processor is at is waited for, but not for ever; if it was the last
 * one of this machine, report_begin() does not return.  They nest. */
void report_begin(void);
void report_end(void);
/* The same for a report of a machine that goes on: it waits only so long as
 * the other processors can do without this one, and then comes among the
 * lines of somebody else's. */
void report_begin_warning(void);
/* The last report is complete: nobody else prints one, and the other
 * processors are stopped, for which they get a moment. */
void report_stop_others(void);
/* Are they to stop?  For the NMI handler, which gets those that have their
 * interrupts off. */
int report_stopping(void);
/* This processor stops for good. */
void report_halt(void) __attribute__((noreturn));
/* The number of this processor, 0 when it cannot be told. */
uint32_t report_cpu(void);
/* Who: "CPU: 1 PID: 44 Comm: cat Not tainted". */
void report_who(void);
/* Which kernel: its build ID, and with `moved' how far it was moved from the
 * address it was linked for.  Only a machine that stops says that. */
void report_kernel(int moved);
/* The registers of an interrupted instruction (the frame of
 * kernel/ke/interrupt.asm), and the control registers as they are now. */
void report_registers(const uint64_t *regs);
/* The line of the BUG() these registers are from, if they are. */
void report_bug(const uint64_t *regs);

/* A kernel image, and the test of all this, has the exception handler. */
#if defined(__LIKEOS_KERNEL_IMAGE__) || defined(BUG_USES_TRAP)

/* `inline': a long text, but two bytes of code. */
#define __BUG_TRAP(text, bugflags)                                         \
	__asm__ __volatile__ __inline__(                                   \
		"1:\tud2\n"                                                \
		"\t.pushsection __bug_table, \"aw\"\n"                     \
		"\t.long 1b - .\n"                                        \
		"\t.long %c0 - .\n"                                       \
		"\t.long %c1 - .\n"                                       \
		"\t.short %c2, %c3\n"                                      \
		"\t.popsection"                                            \
		:                                                          \
		: "i"(__FILE__), "i"(text), "i"(__LINE__), "i"(bugflags))

#define __BUG_TEXT(text)                                                   \
	do {                                                               \
		__BUG_TRAP(text, 0);                                       \
		__builtin_unreachable();                                   \
	} while (0)
#define __WARN_TEXT(text, bugflags)                                        \
	__BUG_TRAP(text, BUGFLAG_WARNING | (bugflags))
/* The message first, by a call to a cold function: that also moves the whole
 * branch out of the function's hot part. */
#define __WARN_PRINTF(fmt, ...)                                            \
	do {                                                               \
		__warn_printk(fmt, ##__VA_ARGS__);                         \
		__BUG_TRAP("", BUGFLAG_WARNING | BUGFLAG_PRINTED);         \
	} while (0)

#define WARN_ON_ONCE(cond)                                                 \
	({                                                                 \
		int __ret_once = !!(cond);                                 \
		if (unlikely(__ret_once))                                  \
			__WARN_TEXT(#cond, BUGFLAG_ONCE);                  \
		unlikely(__ret_once);                                      \
	})

#else /* kernel code in a host test: plain messages */

#define __BUG_TEXT(text)                                                   \
	do {                                                               \
		kprintf("BUG: kernel BUG at %s:%d in %s()! %s\n",          \
			__FILE__, __LINE__, __func__, (text));             \
		__asm__ volatile("ud2");                                   \
		__builtin_unreachable();                                   \
	} while (0)
#define __WARN_TEXT(text, bugflags)                                        \
	kprintf("WARNING: at %s:%d %s(): %s\n", __FILE__, __LINE__,        \
		__func__, (text))
#define __WARN_PRINTF(fmt, ...)                                            \
	kprintf("WARNING: at %s:%d %s(): " fmt "\n", __FILE__, __LINE__,   \
		__func__, ##__VA_ARGS__)

#define WARN_ON_ONCE(cond)                                                 \
	({                                                                 \
		static unsigned char __warned_once;                        \
		int __ret_once = !!(cond);                                 \
		if (unlikely(__ret_once) &&                                \
		    !__atomic_exchange_n(&__warned_once, 1,                \
					 __ATOMIC_RELAXED))                \
			__WARN_TEXT(#cond, 0);                             \
		unlikely(__ret_once);                                      \
	})

#define __warn_ratelimit(count)                                            \
	(__atomic_fetch_add((count), 1, __ATOMIC_RELAXED) < 10)

#endif

// ============================================================================
// BUG() / BUG_ON() — unrecoverable kernel bugs: the machine stops
// ============================================================================
#define BUG() __BUG_TEXT("")

#define BUG_ON(cond)                                                       \
	do {                                                               \
		if (unlikely(cond))                                        \
			__BUG_TEXT(#cond);                                 \
	} while (0)

// ============================================================================
// WARN_ON / WARN — non-fatal warnings, execution continues
//
// All of them evaluate to the boolean value of the condition so that callers
// can write:
//     if (WARN_ON(ptr == NULL)) return -EINVAL;
// ============================================================================
#define WARN_ON(cond)                                                      \
	({                                                                 \
		int __ret_warn_on = !!(cond);                              \
		if (unlikely(__ret_warn_on))                               \
			__WARN_TEXT(#cond, 0);                             \
		unlikely(__ret_warn_on);                                   \
	})

#define WARN(cond, fmt, ...)                                               \
	({                                                                 \
		int __ret_warn = !!(cond);                                 \
		if (unlikely(__ret_warn))                                  \
			__WARN_PRINTF(fmt, ##__VA_ARGS__);                 \
		unlikely(__ret_warn);                                      \
	})

#define WARN_ONCE(cond, fmt, ...)                                          \
	({                                                                 \
		static unsigned char __warned;                             \
		int __ret_wo = !!(cond);                                   \
		if (unlikely(__ret_wo) &&                                  \
		    !__atomic_load_n(&__warned, __ATOMIC_RELAXED) &&       \
		    !__atomic_exchange_n(&__warned, 1, __ATOMIC_RELAXED))  \
			__WARN_PRINTF(fmt, ##__VA_ARGS__);                 \
		unlikely(__ret_wo);                                        \
	})

#define WARN_TAINT(cond, taint, fmt, ...) WARN(cond, fmt, ##__VA_ARGS__)
#define WARN_TAINT_ONCE(cond, taint, fmt, ...)                             \
	WARN_ONCE(cond, fmt, ##__VA_ARGS__)

// ============================================================================
// WARN_RATELIMIT — rate-limited warning (at most 10 messages per call site)
//
// Useful in hot paths (interrupt handlers, network RX) where a single bad
// condition can generate thousands of log lines per second.
// ============================================================================
#define WARN_RATELIMIT(cond, fmt, ...)                                     \
	({                                                                 \
		int __ret_rl = !!(cond);                                   \
		if (unlikely(__ret_rl)) {                                  \
			static int __rl_count;                             \
			if (__warn_ratelimit(&__rl_count))                 \
				__WARN_PRINTF(fmt, ##__VA_ARGS__);         \
		}                                                          \
		unlikely(__ret_rl);                                        \
	})

// ============================================================================
// VM_BUG_ON / VM_WARN_ON — MM-specific assertions
//
// VM_BUG_ON is fatal only in DEBUG builds; in production it compiles away.
// Prefer VM_WARN_ON for conditions that are suspicious but not immediately
// fatal to a running system.
// ============================================================================
#ifdef DEBUG
#define VM_BUG_ON(cond) BUG_ON(cond)
#define VM_WARN_ON(cond) WARN_ON(cond)
#else
#define VM_BUG_ON(cond)       \
	do {                  \
		(void)(cond); \
	} while (0)
#define VM_WARN_ON(cond)      \
	do {                  \
		(void)(cond); \
	} while (0)
#endif

// ============================================================================
// BUILD_BUG_ON — compile-time assertion
//
// Turns a logical error into a compilation failure so it is caught before
// the kernel ever boots.  Use for struct layout constraints, array-size
// assumptions, and similar static invariants.
// ============================================================================
#define BUILD_BUG_ON(cond) \
	_Static_assert(!(cond), "BUILD_BUG_ON failed: " #cond)
#define BUILD_BUG_ON_MSG(cond, msg) _Static_assert(!(cond), msg)
#define BUILD_BUG_ON_NOT_POWER_OF_2(n) \
	BUILD_BUG_ON((n) == 0 || (((n) & ((n) - 1)) != 0))
#define BUILD_BUG() BUILD_BUG_ON(1)
/* The same inside an expression, with the value 0. */
#define BUILD_BUG_ON_ZERO(e) ((int)(sizeof(struct { int : (-!!(e)); })))

// ============================================================================
// lockdep_assert_held() — assert that a lock is currently held (DEBUG)
//
// Works on everything with a member `locked': spinlocks, mutexes, the
// sleeping locks of the filesystems.  For a spinlock the holder has to be
// this very task as well.
//
// The spinlock_t type must be in scope at each call site; this header does
// not include sched.h to avoid circular-include issues.  All callers that
// use spinlocks already include sched.h.
// ============================================================================
#ifdef DEBUG
#ifdef __LIKEOS_KERNEL_IMAGE__
struct spinlock;
int spin_debug_held_by_me(const volatile struct spinlock *lock);
#define __lock_is_held(lock)                                               \
	_Generic((lock),                                                   \
		 struct spinlock *: spin_debug_held_by_me(                 \
			 (const volatile void *)(lock)),                   \
		 default: (lock)->locked != 0)
#else
#define __lock_is_held(lock) ((lock)->locked != 0)
#endif
#define lockdep_assert_held(lock)                                          \
	((void)WARN(!__lock_is_held(lock), "%s is not held", #lock))
#else
#define lockdep_assert_held(lock) \
	do {                      \
		(void)(lock);     \
	} while (0)
#endif

// ============================================================================
// refcount_t — hardened reference counter
//
// Wraps a volatile int with atomic operations and overflow / underflow
// detection.  Use in place of raw integer counters wherever object lifetime
// is tracked by reference counting.
// ============================================================================
typedef struct {
	volatile int counter;
} refcount_t;

#define REFCOUNT_INIT(n)       \
	{                      \
		.counter = (n) \
	}

static inline void refcount_set(refcount_t *r, int n)
{
	__atomic_store_n(&r->counter, n, __ATOMIC_RELAXED);
}

static inline int refcount_read(const refcount_t *r)
{
	return __atomic_load_n(&r->counter, __ATOMIC_RELAXED);
}

// Increment the reference count.
// Warns if incrementing from zero — this indicates a use-after-free.
static inline void refcount_inc(refcount_t *r)
{
	int old = __atomic_fetch_add(&r->counter, 1, __ATOMIC_RELAXED);
	WARN(old <= 0,
	     "refcount_inc on zero/negative counter (use-after-free?)");
}

// Decrement the reference count and return non-zero if it reached zero.
// The caller must free the object when the return value is non-zero.
// Warns if the counter goes negative (double-free / unbalanced put).
static inline int refcount_dec_and_test(refcount_t *r)
{
	int n = __atomic_sub_fetch(&r->counter, 1, __ATOMIC_RELEASE);
	if (unlikely(n < 0)) {
		WARN(1, "refcount_dec_and_test went negative (double-free?)");
		__atomic_store_n(&r->counter, 0, __ATOMIC_RELAXED); /* clamp */
		return 0;
	}
	return n == 0;
}

// Increment only if the counter is currently non-zero.
// Returns non-zero on success.  Safe against concurrent teardown.
static inline int refcount_inc_not_zero(refcount_t *r)
{
	int old, desired;
	do {
		old = __atomic_load_n(&r->counter, __ATOMIC_RELAXED);
		if (old <= 0)
			return 0;
		desired = old + 1;
	} while (!__atomic_compare_exchange_n(&r->counter, &old, desired,
					      /* weak */ 1, __ATOMIC_ACQ_REL,
					      __ATOMIC_RELAXED));
	return 1;
}

#endif /* _KERNEL_BUG_H_ */
