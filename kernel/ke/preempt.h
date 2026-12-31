// LikeOS -- what kind of context is this?
//
// Each processor counts two things (kernel/ke/percpu.h): how many sections
// keep the scheduler off it (percpu_preempt_disable, rcu_read_lock), and how
// many interrupt handlers it is inside of.  The two counters lie side by
// side, so "nothing of that kind" is one comparison with memory.
//
//   in_atomic()      either of the two: nothing here may sleep
//   in_interrupt()   inside a handler, an NMI's included
//   in_hardirq()     inside a handler other than an NMI's
//   in_nmi()         inside an NMI handler
//   in_task()        not inside a handler
//   preemptible()    in_atomic() is false and interrupts are on
//
//   might_sleep()    what follows can put the task to sleep: complains when
//                    that is not allowed here, whether it would really have
//                    slept this time or not
//   cant_sleep()     the opposite: complains when sleeping is allowed
//   non_block_start(), non_block_end()
//                    between them nothing may sleep although it could
//                    (checked with DEBUG=1)
//
// A spinlock does not raise a counter.  Most are taken with interrupts off,
// and that is noticed; a build with DEBUG=1 also counts the locks held.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_PREEMPT_H_
#define _KERNEL_PREEMPT_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/orc_hint.h>

/* Where the counters lie in the per-CPU area; percpu.h checks it. */
#define PERCPU_PREEMPT_COUNT_OFFSET 224
#define PERCPU_IRQ_NESTING_OFFSET 228

/* What an NMI adds to the count of interrupt handlers. */
#define NMI_NESTING 0x100000
#define HARDIRQ_NESTING_MASK (NMI_NESTING - 1)

/* Both counters: the preemption count is the low half. */
#ifdef __LIKEOS_KERNEL_IMAGE__
static inline uint64_t preempt_word(void)
{
	uint64_t v;

	__asm__ volatile("movq %%gs:%c1, %0"
			 : "=r"(v)
			 : "i"(PERCPU_PREEMPT_COUNT_OFFSET));
	return v;
}
static inline int preempt_word_set(void)
{
	int set;

	__asm__ volatile("cmpq $0, %%gs:%c1"
			 : "=@ccne"(set)
			 : "i"(PERCPU_PREEMPT_COUNT_OFFSET));
	return set;
}
#else
/* Kernel code in a host test, where there is no per-CPU area.  A test that
 * keeps such counters itself defines preempt_word() anew. */
#ifndef preempt_word
#define preempt_word() 0ULL
#endif
#define preempt_word_set() (preempt_word() != 0)
#endif

#define preempt_word_irqs() ((int)(preempt_word() >> 32))

#ifndef in_atomic
#define in_atomic() (preempt_word_set())
#define in_interrupt() (preempt_word_irqs() != 0)
#define in_hardirq() ((preempt_word_irqs() & HARDIRQ_NESTING_MASK) != 0)
#define in_nmi() (preempt_word_irqs() >= NMI_NESTING)
#define in_task() (!in_interrupt())
#define preemptible() (!in_atomic() && !irqs_disabled())
#endif

/* Is the interrupt flag of this processor off? */
static inline int irqs_disabled(void)
{
	return !(arch_save_flags() & (1ULL << 9));
}

/* Prints who called and how, ten times at most, and nothing before the boot
 * processor first let interrupts in: until then nothing really sleeps. */
void bug_report_atomic_sleep(const char *file, int line, const char *func)
	__attribute__((cold));
void bug_report_cant_sleep(const char *file, int line, const char *func)
	__attribute__((cold));

#if defined(DEBUG) && defined(__LIKEOS_KERNEL_IMAGE__)
/* Spinlocks held, or inside non_block_start(). */
int debug_sleep_forbidden(void);
void non_block_start(void);
void non_block_end(void);
#else
#define debug_sleep_forbidden() 0
#define non_block_start() ((void)0)
#define non_block_end() ((void)0)
#endif

#define might_sleep()                                                      \
	do {                                                               \
		if (__builtin_expect(preempt_word_set() ||                 \
				     irqs_disabled() ||                    \
				     debug_sleep_forbidden(), 0))          \
			bug_report_atomic_sleep(__FILE__, __LINE__,        \
						__func__);                 \
	} while (0)

#define might_sleep_if(cond)                                               \
	do {                                                               \
		if (cond)                                                  \
			might_sleep();                                     \
	} while (0)

#define cant_sleep()                                                       \
	do {                                                               \
		if (__builtin_expect(!preempt_word_set() &&                \
				     !irqs_disabled() &&                   \
				     !debug_sleep_forbidden(), 0))         \
			bug_report_cant_sleep(__FILE__, __LINE__,          \
					      __func__);                   \
	} while (0)

#endif /* _KERNEL_PREEMPT_H_ */
