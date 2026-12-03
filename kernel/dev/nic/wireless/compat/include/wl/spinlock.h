/* LikeOS wireless compat layer -- locks and waiting (spinlock.h,
 * rwlock.h, seqlock.h, u64_stats_sync.h, mutex.h, rwsem.h, semaphore.h,
 * completion.h, wait.h, preempt.h, bottom_half.h, smp.h, percpu.h,
 * cleanup.h guards).
 *
 * Context model.  Softirq-class work here (NAPI polls, the timer wheel,
 * this layer's tasklets) runs in kernel threads, never on top of an
 * interrupted task: ksoftirqd, the network timer softirq and the tasklet
 * workers.  A CPU's preemption gate (percpu_preempt_disable) keeps every
 * other thread off that CPU.  So:
 *   * spin_lock() raises the gate before it takes the lock, as the
 *     conventional spin_lock disables preemption: the holder is never
 *     switched away from, per-CPU data is stable, and a sleep under the
 *     lock is a bug that might_sleep() reports;
 *   * spin_lock_bh() / local_bh_disable() are the same gate: while it is
 *     up, no softirq-class thread can run on this CPU, which is exactly
 *     what "bottom halves disabled" has to guarantee; one on another CPU
 *     spins on the lock until it is released;
 *   * spin_lock_irqsave(lock, flags) takes the flags by name, in the
 *     conventional form (the LikeOS form passes a pointer).
 * In a file that includes this header, the conventional forms of
 * spin_lock*, local_irq_save, mutex_init, preempt_disable apply.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_SPINLOCK_H
#define WL_SPINLOCK_H

#include <wl/types.h>
#include <wl/atomic.h>
#include <wl/printk.h>

/* ---- the CPU, preemption and bottom halves ---- */
/* Per-CPU nesting of bottom-half-disabled sections (wl_sched.c). */
extern volatile int wl_bh_count[MAX_CPUS];

static inline void wl_gate_up(void)
{
	percpu_preempt_disable();
}
static inline void wl_gate_down(void)
{
	percpu_preempt_enable();
}
#undef preempt_disable
#undef preempt_enable
#define preempt_disable() wl_gate_up()
#define preempt_enable() wl_gate_down()
#define preempt_enable_no_resched() wl_gate_down()
#define preempt_disable_notrace() wl_gate_up()
#define preempt_enable_notrace() wl_gate_down()
#define migrate_disable() wl_gate_up()
#define migrate_enable() wl_gate_down()
#define preempt_count() percpu_preempt_count()
#define preemptible() (percpu_preempt_count() == 0 && !irqs_disabled())
static inline void local_bh_disable(void)
{
	wl_gate_up();
	wl_bh_count[this_cpu_id()]++;
}
static inline void local_bh_enable(void)
{
	wl_bh_count[this_cpu_id()]--;
	wl_gate_down();
}
#define _local_bh_enable() local_bh_enable()
/* In a hard interrupt handler. */
static inline bool in_hardirq(void)
{
	return this_cpu()->interrupt_nesting > 0;
}
#define in_irq() in_hardirq()
/* Bottom halves disabled by a section of this layer. */
static inline bool in_softirq(void)
{
	return wl_bh_count[this_cpu_id()] > 0;
}
#define in_serving_softirq() in_softirq()
static inline bool in_interrupt(void)
{
	return in_hardirq() || in_softirq();
}
static inline bool in_atomic(void)
{
	return percpu_preempt_count() != 0 || irqs_disabled();
}
static inline bool in_task(void)
{
	return !in_hardirq();
}
#define in_nmi() 0
#define softirq_count() (in_softirq() ? 1 : 0)
#define hardirq_count() (in_hardirq() ? 1 : 0)

/* Sleeping where it is not allowed: report once per call site. */
void wl_report_atomic_sleep(const char *file, int line, const char *func);
#undef might_sleep
#define might_sleep()                                                    \
	do {                                                             \
		if (unlikely(percpu_preempt_count() != 0 ||              \
			     irqs_disabled()))                           \
			wl_report_atomic_sleep(__FILE__, __LINE__, __func__); \
	} while (0)
#define might_sleep_if(cond)                                             \
	do {                                                             \
		if (cond)                                                \
			might_sleep();                                   \
	} while (0)
#define cant_sleep() WARN_ON_ONCE(!in_atomic())
#define might_resched() do { } while (0)
#define cond_resched()                                                   \
	({                                                               \
		might_sleep();                                           \
		if (sched_need_resched())                                \
			sched_yield_in_kernel();                         \
		0;                                                       \
	})
#define cond_resched_rcu() do { } while (0)
#define need_resched() (sched_need_resched() != 0)

/* ---- interrupts ---- */
/* The kernel's local_irq_save() (no arguments, returns the flags),
 * reached past the conventional one-argument macro below. */
static inline unsigned long wl_irq_save_raw(void)
{
	return (unsigned long)(local_irq_save)();
}
#undef local_irq_save
#define local_irq_save(flags)                                            \
	do {                                                             \
		(flags) = wl_irq_save_raw();                             \
	} while (0)
#ifdef WL_HOST
#define local_irq_disable() ((void)wl_irq_save_raw())
#define local_irq_enable() local_irq_restore(0x200)
#else
#define local_irq_disable() __asm__ volatile("cli" ::: "memory")
#define local_irq_enable() __asm__ volatile("sti" ::: "memory")
#endif
#define raw_local_irq_save(flags) local_irq_save(flags)
#define raw_local_irq_restore(flags) local_irq_restore(flags)
#define local_save_flags(flags)                                          \
	do {                                                             \
		(flags) = irqs_disabled() ? 0UL : 0x200UL;               \
	} while (0)
#define lockdep_assert_irqs_disabled() WARN_ON_ONCE(!irqs_disabled())
#define lockdep_assert_irqs_enabled() WARN_ON_ONCE(irqs_disabled())
#define lockdep_assert_in_softirq() do { } while (0)
#define lockdep_assert_in_rcu_read_lock() do { } while (0)
#define lockdep_assert_preemption_disabled() WARN_ON_ONCE(percpu_preempt_count() == 0 && !irqs_disabled())

/* ---- SMP ---- */
#define smp_processor_id() ((int)this_cpu_id())
#define raw_smp_processor_id() ((int)this_cpu_id())
static inline int get_cpu(void)
{
	wl_gate_up();
	return (int)this_cpu_id();
}
#define put_cpu() wl_gate_down()
#define num_online_cpus() ((unsigned int)percpu_get_online_count())
#define num_possible_cpus() ((unsigned int)percpu_get_online_count())
#define num_present_cpus() ((unsigned int)percpu_get_online_count())
#define nr_cpu_ids ((unsigned int)percpu_get_online_count())
/* The most CPUs the kernel runs on (kernel/ke/percpu.h MAX_CPUS). */
#ifndef NR_CPUS
#define NR_CPUS MAX_CPUS
#endif
#define cpu_online(cpu) ((unsigned int)(cpu) < percpu_get_online_count())
#define cpu_possible(cpu) cpu_online(cpu)
#ifndef for_each_possible_cpu
#define for_each_possible_cpu(cpu)                                       \
	for ((cpu) = 0; (unsigned int)(cpu) < percpu_get_online_count(); (cpu)++)
#endif
#ifndef for_each_present_cpu
#define for_each_present_cpu(cpu) for_each_possible_cpu(cpu)
#endif
#define cpu_to_node(cpu) 0
#define numa_node_id() 0
#define NUMA_NO_NODE (-1)
#define dev_to_node(dev) NUMA_NO_NODE

/* Per-CPU variables.  DEFINE_PER_CPU makes an array of MAX_CPUS; dynamic
 * ones (alloc_percpu) are an array behind a pointer to its first
 * element. */
#define DEFINE_PER_CPU(type, name) __typeof__(type) name[MAX_CPUS]
#define DECLARE_PER_CPU(type, name) extern __typeof__(type) name[MAX_CPUS]
#define per_cpu(var, cpu) ((var)[(cpu)])
#define __this_cpu_read(var) ((var)[this_cpu_id()])
#define this_cpu_read(var) ((var)[this_cpu_id()])
#define __this_cpu_write(var, v) ((var)[this_cpu_id()] = (v))
#define this_cpu_write(var, v) ((var)[this_cpu_id()] = (v))
#define this_cpu_inc(var) ((var)[this_cpu_id()]++)
#define this_cpu_add(var, v) ((var)[this_cpu_id()] += (v))
void *wl_alloc_percpu(size_t size, size_t align);
void wl_free_percpu(void *p);
#define alloc_percpu(type)                                               \
	((type *)wl_alloc_percpu(sizeof(type), __alignof__(type)))
#define alloc_percpu_gfp(type, gfp) alloc_percpu(type)
#define __alloc_percpu(size, align) wl_alloc_percpu((size), (align))
#define free_percpu(p) wl_free_percpu(p)
#define per_cpu_ptr(ptr, cpu)                                            \
	((typeof(ptr))((char *)(ptr) + (size_t)(cpu) * wl_percpu_stride(sizeof(*(ptr)), __alignof__(*(ptr)))))
#define this_cpu_ptr(ptr) per_cpu_ptr(ptr, this_cpu_id())
#define raw_cpu_ptr(ptr) this_cpu_ptr(ptr)
static inline size_t wl_percpu_stride(size_t size, size_t align)
{
	if (align < 64)
		align = 64; /* each CPU's copy on its own cache line */
	return (size + align - 1) & ~(align - 1);
}

/* ---- spinlocks ---- */
typedef spinlock_t raw_spinlock_t;
#define __SPIN_LOCK_UNLOCKED(name) SPINLOCK_INIT(#name)
#define __RAW_SPIN_LOCK_UNLOCKED(name) SPINLOCK_INIT(#name)
#define DEFINE_SPINLOCK(x) spinlock_t x = SPINLOCK_INIT(#x)
#define DEFINE_RAW_SPINLOCK(x) DEFINE_SPINLOCK(x)
#define spin_lock_init(l) spinlock_init((l), #l)
#define raw_spin_lock_init(l) spin_lock_init(l)

/* The LikeOS primitives under the names below; the macros take the
 * gate. */
static inline void wl_spin_lock(spinlock_t *l)
{
	wl_gate_up();
	spin_lock(l);
}
static inline void wl_spin_unlock(spinlock_t *l)
{
	spin_unlock(l);
	wl_gate_down();
}
static inline int wl_spin_trylock(spinlock_t *l)
{
	wl_gate_up();
	if (spin_trylock(l))
		return 1;
	wl_gate_down();
	return 0;
}
static inline unsigned long wl_spin_lock_irqsave(spinlock_t *l)
{
	unsigned long f = wl_irq_save_raw();

	wl_gate_up();
	spin_lock(l);
	return f;
}
static inline void wl_spin_unlock_irqrestore(spinlock_t *l, unsigned long f)
{
	spin_unlock(l);
	wl_gate_down();
	local_irq_restore(f);
}
/* The _bh forms count exactly as local_bh_disable() + spin_lock() (two
 * gate levels), because drivers mix the spellings: iwlwifi takes its
 * register lock with local_bh_disable(); spin_lock() and drops it with
 * spin_unlock_bh(), others the other way round.  Counted once here, every
 * such pair left the CPU's preemption gate raised for good. */
static inline void wl_spin_lock_bh(spinlock_t *l)
{
	local_bh_disable();
	wl_spin_lock(l);
}
static inline void wl_spin_unlock_bh(spinlock_t *l)
{
	wl_spin_unlock(l);
	local_bh_enable();
}
static inline int wl_spin_trylock_bh(spinlock_t *l)
{
	local_bh_disable();
	if (wl_spin_trylock(l))
		return 1;
	local_bh_enable();
	return 0;
}
static inline void wl_spin_lock_irq(spinlock_t *l)
{
	local_irq_disable();
	wl_gate_up();
	spin_lock(l);
}
static inline void wl_spin_unlock_irq(spinlock_t *l)
{
	spin_unlock(l);
	wl_gate_down();
	local_irq_enable();
}

#define spin_lock(l) wl_spin_lock(l)
#define spin_unlock(l) wl_spin_unlock(l)
#define spin_trylock(l) wl_spin_trylock(l)
#define spin_lock_nested(l, sub) wl_spin_lock(l)
#define spin_lock_bh(l) wl_spin_lock_bh(l)
#define spin_unlock_bh(l) wl_spin_unlock_bh(l)
#define spin_trylock_bh(l) wl_spin_trylock_bh(l)
#define spin_lock_irq(l) wl_spin_lock_irq(l)
#define spin_unlock_irq(l) wl_spin_unlock_irq(l)
#define spin_lock_irqsave(l, flags)                                      \
	do {                                                             \
		(flags) = wl_spin_lock_irqsave(l);                       \
	} while (0)
#define spin_lock_irqsave_nested(l, flags, sub) spin_lock_irqsave(l, flags)
#define spin_unlock_irqrestore(l, flags) wl_spin_unlock_irqrestore((l), (flags))
#define spin_trylock_irqsave(l, flags)                                   \
	({                                                               \
		int __ok;                                                \
		(flags) = wl_irq_save_raw();                             \
		__ok = wl_spin_trylock(l);                               \
		if (!__ok)                                               \
			local_irq_restore(flags);                        \
		__ok;                                                    \
	})
#define raw_spin_lock(l) spin_lock(l)
#define raw_spin_unlock(l) spin_unlock(l)
#define raw_spin_trylock(l) spin_trylock(l)
#define raw_spin_lock_irq(l) spin_lock_irq(l)
#define raw_spin_unlock_irq(l) spin_unlock_irq(l)
#define raw_spin_lock_bh(l) spin_lock_bh(l)
#define raw_spin_unlock_bh(l) spin_unlock_bh(l)
#define raw_spin_lock_irqsave(l, flags) spin_lock_irqsave(l, flags)
#define raw_spin_unlock_irqrestore(l, flags) spin_unlock_irqrestore(l, flags)
#define assert_spin_locked(l) WARN_ON_ONCE(!spin_is_locked(l))
#define spin_is_contended(l) 0
#define spin_needbreak(l) 0
#define spin_unlock_wait(l)                                              \
	do {                                                             \
		while (spin_is_locked(l))                                \
			cpu_relax();                                     \
	} while (0)

/* ---- reader/writer spinlocks ---- */
typedef struct {
	volatile int cnt; /* > 0 readers, -1 a writer, 0 free */
	volatile int locked; /* nonzero while held (lockdep_assert_held) */
	const char *name;
} rwlock_t;
#define __RW_LOCK_UNLOCKED(n) { .cnt = 0, .locked = 0, .name = #n }
#define DEFINE_RWLOCK(x) rwlock_t x = __RW_LOCK_UNLOCKED(x)
#define rwlock_init(l)                                                   \
	do {                                                             \
		(l)->cnt = 0;                                            \
		(l)->locked = 0;                                         \
		(l)->name = #l;                                          \
	} while (0)
static inline void wl_raw_read_lock(rwlock_t *l)
{
	for (;;) {
		int c = __atomic_load_n(&l->cnt, __ATOMIC_RELAXED);

		if (c >= 0 && __atomic_compare_exchange_n(&l->cnt, &c, c + 1, 0,
							  __ATOMIC_ACQUIRE,
							  __ATOMIC_RELAXED))
			break;
		cpu_relax();
	}
	l->locked = 1;
}
static inline void wl_raw_read_unlock(rwlock_t *l)
{
	if (__atomic_sub_fetch(&l->cnt, 1, __ATOMIC_RELEASE) == 0)
		l->locked = 0;
}
static inline void wl_raw_write_lock(rwlock_t *l)
{
	for (;;) {
		int z = 0;

		if (__atomic_compare_exchange_n(&l->cnt, &z, -1, 0,
						__ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED))
			break;
		cpu_relax();
	}
	l->locked = 1;
}
static inline void wl_raw_write_unlock(rwlock_t *l)
{
	l->locked = 0;
	__atomic_store_n(&l->cnt, 0, __ATOMIC_RELEASE);
}
#define read_lock(l) do { wl_gate_up(); wl_raw_read_lock(l); } while (0)
#define read_unlock(l) do { wl_raw_read_unlock(l); wl_gate_down(); } while (0)
#define write_lock(l) do { wl_gate_up(); wl_raw_write_lock(l); } while (0)
#define write_unlock(l) do { wl_raw_write_unlock(l); wl_gate_down(); } while (0)
/* as local_bh_disable() + read_lock()/write_lock(): see wl_spin_lock_bh */
#define read_lock_bh(l) do { local_bh_disable(); read_lock(l); } while (0)
#define read_unlock_bh(l) do { read_unlock(l); local_bh_enable(); } while (0)
#define write_lock_bh(l) do { local_bh_disable(); write_lock(l); } while (0)
#define write_unlock_bh(l) do { write_unlock(l); local_bh_enable(); } while (0)
#define read_lock_irqsave(l, flags)                                      \
	do {                                                             \
		(flags) = wl_irq_save_raw();                             \
		wl_gate_up();                                            \
		wl_raw_read_lock(l);                                     \
	} while (0)
#define read_unlock_irqrestore(l, flags)                                 \
	do {                                                             \
		wl_raw_read_unlock(l);                                   \
		wl_gate_down();                                          \
		local_irq_restore(flags);                                \
	} while (0)
#define write_lock_irqsave(l, flags)                                     \
	do {                                                             \
		(flags) = wl_irq_save_raw();                             \
		wl_gate_up();                                            \
		wl_raw_write_lock(l);                                    \
	} while (0)
#define write_unlock_irqrestore(l, flags)                                \
	do {                                                             \
		wl_raw_write_unlock(l);                                  \
		wl_gate_down();                                          \
		local_irq_restore(flags);                                \
	} while (0)
#define read_lock_irq(l) do { local_irq_disable(); read_lock(l); } while (0)
#define read_unlock_irq(l) do { read_unlock(l); local_irq_enable(); } while (0)
#define write_lock_irq(l) do { local_irq_disable(); write_lock(l); } while (0)
#define write_unlock_irq(l) do { write_unlock(l); local_irq_enable(); } while (0)

/* ---- sequence counters ---- */
typedef struct {
	volatile unsigned int sequence;
} seqcount_t;
typedef seqcount_t seqcount_spinlock_t;
#define SEQCNT_ZERO(name) { .sequence = 0 }
#define seqcount_init(s) ((s)->sequence = 0)
#define seqcount_spinlock_init(s, lock) seqcount_init(s)
static inline unsigned int read_seqcount_begin(const seqcount_t *s)
{
	unsigned int ret;

	for (;;) {
		ret = __atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE);
		if (!(ret & 1))
			break;
		cpu_relax();
	}
	return ret;
}
static inline int read_seqcount_retry(const seqcount_t *s, unsigned int start)
{
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	return __atomic_load_n(&s->sequence, __ATOMIC_RELAXED) != start;
}
static inline void write_seqcount_begin(seqcount_t *s)
{
	__atomic_store_n(&s->sequence, s->sequence + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}
static inline void write_seqcount_end(seqcount_t *s)
{
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&s->sequence, s->sequence + 1, __ATOMIC_RELAXED);
}
#define raw_read_seqcount_begin read_seqcount_begin
#define raw_read_seqcount_retry read_seqcount_retry
#define raw_write_seqcount_begin write_seqcount_begin
#define raw_write_seqcount_end write_seqcount_end
#define __read_seqcount_begin read_seqcount_begin
#define __read_seqcount_retry read_seqcount_retry
typedef struct {
	seqcount_t seqcount;
	spinlock_t lock;
} seqlock_t;
#define __SEQLOCK_UNLOCKED(name) { SEQCNT_ZERO(name), SPINLOCK_INIT(#name) }
#define DEFINE_SEQLOCK(x) seqlock_t x = __SEQLOCK_UNLOCKED(x)
#define seqlock_init(sl)                                                 \
	do {                                                             \
		seqcount_init(&(sl)->seqcount);                          \
		spin_lock_init(&(sl)->lock);                             \
	} while (0)
#define read_seqbegin(sl) read_seqcount_begin(&(sl)->seqcount)
#define read_seqretry(sl, start) read_seqcount_retry(&(sl)->seqcount, (start))
#define write_seqlock(sl)                                                \
	do {                                                             \
		spin_lock(&(sl)->lock);                                  \
		write_seqcount_begin(&(sl)->seqcount);                   \
	} while (0)
#define write_sequnlock(sl)                                              \
	do {                                                             \
		write_seqcount_end(&(sl)->seqcount);                     \
		spin_unlock(&(sl)->lock);                                \
	} while (0)
#define write_seqlock_bh(sl)                                             \
	do {                                                             \
		spin_lock_bh(&(sl)->lock);                               \
		write_seqcount_begin(&(sl)->seqcount);                   \
	} while (0)
#define write_sequnlock_bh(sl)                                           \
	do {                                                             \
		write_seqcount_end(&(sl)->seqcount);                     \
		spin_unlock_bh(&(sl)->lock);                             \
	} while (0)
#define write_seqlock_irqsave(sl, flags)                                 \
	do {                                                             \
		spin_lock_irqsave(&(sl)->lock, flags);                   \
		write_seqcount_begin(&(sl)->seqcount);                   \
	} while (0)
#define write_sequnlock_irqrestore(sl, flags)                            \
	do {                                                             \
		write_seqcount_end(&(sl)->seqcount);                     \
		spin_unlock_irqrestore(&(sl)->lock, flags);              \
	} while (0)

/* 64-bit statistics: plain 64-bit loads and stores are atomic here. */
struct u64_stats_sync {
	int unused;
};
typedef struct {
	u64 v;
} u64_stats_t;
#define u64_stats_init(syncp) ((void)(syncp))
#define u64_stats_update_begin(syncp) ((void)(syncp))
#define u64_stats_update_end(syncp) ((void)(syncp))
#define u64_stats_update_begin_irqsave(syncp) ({ (void)(syncp); 0UL; })
#define u64_stats_update_end_irqrestore(syncp, flags) ((void)(syncp), (void)(flags))
#define u64_stats_fetch_begin(syncp) ({ (void)(syncp); 0U; })
#define u64_stats_fetch_retry(syncp, start) ({ (void)(syncp); (void)(start); 0; })
static inline u64 u64_stats_read(const u64_stats_t *p)
{
	return __atomic_load_n(&p->v, __ATOMIC_RELAXED);
}
static inline void u64_stats_set(u64_stats_t *p, u64 val)
{
	__atomic_store_n(&p->v, val, __ATOMIC_RELAXED);
}
static inline void u64_stats_add(u64_stats_t *p, unsigned long val)
{
	__atomic_store_n(&p->v, p->v + val, __ATOMIC_RELAXED);
}
static inline void u64_stats_inc(u64_stats_t *p)
{
	u64_stats_add(p, 1);
}

/* ---- mutexes (the LikeOS struct mutex) ---- */
#define mutex_init(m) mutex_init((m), #m)
#define mutex_lock_nested(m, sub) mutex_lock(m)
#define mutex_lock_interruptible_nested(m, sub) mutex_lock_interruptible(m)
#define mutex_lock_io(m) mutex_lock(m)
#define devm_mutex_init(dev, m) ({ mutex_init(m); 0; })
static inline bool mutex_trylock_bool(struct mutex *m)
{
	return mutex_trylock(m) != 0;
}
/* Drop a use; for the last one take the mutex first (returned held). */
static inline bool refcount_dec_and_mutex_lock(refcount_t *r,
					       struct mutex *lock)
{
	if (refcount_dec_not_one(r))
		return 0;
	mutex_lock(lock);
	if (!refcount_dec_and_test(r)) {
		mutex_unlock(lock);
		return 0;
	}
	return 1;
}
#define kref_put_mutex(k, release, lock)                                 \
	(refcount_dec_and_mutex_lock(&(k)->refcount, (lock)) ?           \
	 ((release)(k), 1) : 0)

/* ---- reader/writer semaphores and counting semaphores (wl_sched.c) ---- */
struct rw_semaphore {
	spinlock_t wait_lock;
	int readers; /* active readers */
	int writer; /* 1 while a writer holds it */
	volatile int locked; /* nonzero while held (lockdep_assert_held) */
	struct wait_queue_head wait;
	const char *name;
};
void wl_init_rwsem(struct rw_semaphore *s, const char *name);
#define init_rwsem(s) wl_init_rwsem((s), #s)
#define DECLARE_RWSEM(name)                                              \
	struct rw_semaphore name = { .wait_lock = SPINLOCK_INIT(#name),   \
				     .wait = WAIT_QUEUE_HEAD_INIT(#name), \
				     .name = #name }
void down_read(struct rw_semaphore *s);
int down_read_trylock(struct rw_semaphore *s);
int down_read_interruptible(struct rw_semaphore *s);
void up_read(struct rw_semaphore *s);
void down_write(struct rw_semaphore *s);
int down_write_trylock(struct rw_semaphore *s);
void up_write(struct rw_semaphore *s);
void downgrade_write(struct rw_semaphore *s);
#define down_read_nested(s, sub) down_read(s)
#define down_write_nested(s, sub) down_write(s)
static inline int rwsem_is_locked(struct rw_semaphore *s)
{
	return s->locked;
}
#define lockdep_assert_held_write(l) lockdep_assert_held(l)
#define lockdep_assert_held_read(l) lockdep_assert_held(l)
#define lockdep_assert_held_once(l) lockdep_assert_held(l)
#define lockdep_assert_not_held(l) do { (void)(l); } while (0)
#define lockdep_assert(c) WARN_ON_ONCE(!(c))
#define lockdep_assert_once(c) WARN_ON_ONCE(!(c))
#define lockdep_is_held(l) ((l)->locked != 0)
#define lockdep_set_class(l, key) do { (void)(key); } while (0)
#define lockdep_set_class_and_name(l, key, name) do { (void)(key); } while (0)
#define lockdep_set_subclass(l, sub) do { } while (0)
#define lockdep_init_map(m, n, k, s) do { } while (0)
#define lock_map_acquire(m) do { } while (0)
#define lock_map_acquire_read(m) do { } while (0)
#define lock_map_acquire_try(m) do { } while (0)
#define lock_map_release(m) do { } while (0)
#define lockdep_off() do { } while (0)
#define lockdep_on() do { } while (0)
#define lockdep_register_key(k) do { (void)(k); } while (0)
#define lockdep_unregister_key(k) do { (void)(k); } while (0)
#define might_lock(l) do { } while (0)
#define might_lock_read(l) do { } while (0)
struct lock_class_key {
	int unused;
};
struct lockdep_map {
	int unused;
};
#define STATIC_LOCKDEP_MAP_INIT(n, k) { 0 }
#define SINGLE_DEPTH_NESTING 1

struct semaphore {
	spinlock_t lock;
	int count;
	struct wait_queue_head wait;
};
void sema_init(struct semaphore *sem, int val);
void down(struct semaphore *sem);
int down_interruptible(struct semaphore *sem);
int down_killable(struct semaphore *sem);
int down_trylock(struct semaphore *sem); /* 0 taken, 1 busy */
int down_timeout(struct semaphore *sem, long jiffies);
void up(struct semaphore *sem);

/* ---- wait queues (the LikeOS wait_event family; timeouts in jiffies,
 * which are milliseconds here) ---- */
typedef struct wait_queue_head wait_queue_head_t;
typedef struct wait_queue_entry wait_queue_entry_t;
#define init_waitqueue_head(h) wq_head_init((h), #h)
#define __WAIT_QUEUE_HEAD_INITIALIZER(name) WAIT_QUEUE_HEAD_INIT(#name)
#define wake_up_interruptible(h) wake_up(h)
#define wake_up_interruptible_all(h) wake_up(h)
#define wake_up_nr(h, nr) wake_up(h)
#define wake_up_locked(h) wake_up(h)
#define wake_up_poll(h, key) ((void)wq_wake_poll((h), (key)))
#define wake_up_interruptible_poll(h, key) wake_up_poll(h, key)
static inline bool waitqueue_active(struct wait_queue_head *h)
{
#ifdef WL_HOST
	(void)h;
	return 1; /* the host's wait queues keep no list */
#else
	return READ_ONCE(h->first) != NULL;
#endif
}
#define wq_has_sleeper(h) (smp_mb(), waitqueue_active(h))
#define wait_event_interruptible(wq_head, condition)                     \
	({                                                               \
		long __wei = 0;                                          \
		if (!(condition))                                        \
			__wei = __wait_event_core(wq_head, condition, 0, \
						  WQ_WAIT_INTERRUPTIBLE); \
		__wei < 0 ? __wei : 0;                                   \
	})
#define wait_event_killable_timeout(wq_head, condition, timeout)         \
	wait_event_interruptible_timeout(wq_head, condition, timeout)
#define wait_event_freezable(wq_head, condition) wait_event_interruptible(wq_head, condition)
#define wait_event_idle(wq_head, condition) wait_event(wq_head, condition)
#define wait_event_idle_timeout(wq_head, condition, timeout)             \
	wait_event_timeout(wq_head, condition, timeout)
#define wait_event_cmd(wq_head, condition, cmd1, cmd2)                   \
	do {                                                             \
		while (!(condition)) {                                   \
			cmd1;                                            \
			(void)wait_event_timeout(wq_head, condition, 10); \
			cmd2;                                            \
		}                                                        \
	} while (0)
#define wait_event_lock_irq(wq_head, condition, lock)                    \
	wait_event_cmd(wq_head, condition, spin_unlock_irq(&(lock)),     \
		       spin_lock_irq(&(lock)))

/* The old sleep idiom: set_current_state() + schedule_timeout().  There
 * is no wake-up by another task here: schedule_timeout() sleeps the time
 * out (interruptible forms included) and returns 0. */
#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
#define TASK_UNINTERRUPTIBLE 2
#define TASK_KILLABLE 0x102
#define TASK_IDLE 0x402
#define MAX_SCHEDULE_TIMEOUT LONG_MAX
#define set_current_state(s) do { (void)(s); } while (0)
#define __set_current_state(s) do { (void)(s); } while (0)
/* In a thread made by kthread_create: sleep until wake_up_process() (or
 * the timeout, or kthread_stop/park); elsewhere: sleep the timeout (one
 * jiffy for MAX_SCHEDULE_TIMEOUT).  Returns the jiffies left (0 when the
 * time ran out). */
long schedule_timeout(long timeout);
#define schedule_timeout_interruptible(t) schedule_timeout(t)
#define schedule_timeout_uninterruptible(t) schedule_timeout(t)
#define schedule_timeout_killable(t) schedule_timeout(t)
#define schedule_timeout_idle(t) schedule_timeout(t)
#define schedule() ((void)schedule_timeout(MAX_SCHEDULE_TIMEOUT))
#define yield() sched_yield_in_kernel()
#define signal_pending(task) ((void)(task), 0)
#define fatal_signal_pending(task) ((void)(task), 0)

/* ---- scoped locking (cleanup.h): guard(name)(args) holds until the end
 * of the enclosing scope, scoped_guard(name, args) { } for a block ---- */
typedef struct {
	void *lock;
	unsigned long flags;
} wl_guard_flags_t;
#define DEFINE_LOCK_GUARD_0(_name, _lock, _unlock)                       \
	typedef struct {                                                 \
		int unused;                                              \
	} class_##_name##_t;                                             \
	static inline void class_##_name##_destructor(class_##_name##_t *p) \
	{                                                                \
		(void)p;                                                 \
		_unlock;                                                 \
	}                                                                \
	static inline class_##_name##_t class_##_name##_constructor(void) \
	{                                                                \
		class_##_name##_t t = { 0 };                             \
		_lock;                                                   \
		return t;                                                \
	}
DEFINE_GUARD(mutex, struct mutex *, mutex_lock(_T), mutex_unlock(_T))
DEFINE_GUARD(spinlock, spinlock_t *, spin_lock(_T), spin_unlock(_T))
DEFINE_GUARD(spinlock_bh, spinlock_t *, spin_lock_bh(_T), spin_unlock_bh(_T))
DEFINE_GUARD(spinlock_irq, spinlock_t *, spin_lock_irq(_T), spin_unlock_irq(_T))
DEFINE_GUARD(read_lock_bh, rwlock_t *, read_lock_bh(_T), read_unlock_bh(_T))
DEFINE_GUARD(write_lock_bh, rwlock_t *, write_lock_bh(_T), write_unlock_bh(_T))
DEFINE_GUARD(rwsem_read, struct rw_semaphore *, down_read(_T), up_read(_T))
DEFINE_GUARD(rwsem_write, struct rw_semaphore *, down_write(_T), up_write(_T))
static inline void class_spinlock_irqsave_destructor(wl_guard_flags_t *p)
{
	if (p->lock)
		spin_unlock_irqrestore((spinlock_t *)p->lock, p->flags);
}
static inline wl_guard_flags_t class_spinlock_irqsave_constructor(spinlock_t *l)
{
	wl_guard_flags_t t = { .lock = l, .flags = 0 };

	spin_lock_irqsave(l, t.flags);
	return t;
}
typedef wl_guard_flags_t class_spinlock_irqsave_t;
DEFINE_LOCK_GUARD_0(preempt, preempt_disable(), preempt_enable())
DEFINE_LOCK_GUARD_0(irq, local_irq_disable(), local_irq_enable())

#endif /* WL_SPINLOCK_H */
