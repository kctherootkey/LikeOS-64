/* Host test prelude for the wireless compat layer (host/test-wifi.sh).
 *
 * Force-included into every kernel-side unit of the harness, after the
 * kernel shim's prelude (host/kshim/prelude.h, threads, spinlocks, wait
 * queues, mutexes).  It adds what the compat layer needs beyond that:
 *
 *   - simulated CPUs: every thread runs on one of WL_HOST_CPUS simulated
 *     processors (round-robin when it first asks, or set by the test);
 *     the preemption gate (percpu_preempt_disable) takes that CPU's gate
 *     lock, so "no other thread runs on this CPU while the gate is up" --
 *     the property RCU grace periods rely on -- holds on the host too;
 *   - physical memory: an arena of WL_HOST_PHYS_PAGES pages stands for
 *     the direct map, with a page allocator (contiguous, aligned) for DMA
 *     memory and alloc_pages; physical address 0 is never handed out;
 *   - the network timer wheel on a fake tick the test advances;
 *   - completions, the rest of the wait_event family, the VFS calls the
 *     firmware loader makes (files are registered by the test).
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_PRELUDE_H
#define HOST_WIFI_PRELUDE_H

#define KSHIM_REAL_PCI
#include "../kshim/prelude.h"

#define WL_HOST 1
/* kernel/ke/rcu.c: grace-period threads on the simulated CPUs */
#define RCU_HOST_HOOKS 1
#ifndef WL_HOST_WITH_NET
#define WL_HOST_NO_NET 1
#endif
#define WL_HOST_CPUS 4

/* What the wireless code takes from bug.h, whose place the kernel shim has
 * taken. */
#define WARN_ONCE(c, fmt, ...)                                            \
	({                                                                \
		static bool __once;                                       \
		int __wo = !!(c);                                         \
		if (unlikely(__wo && !__once)) {                          \
			__once = 1;                                       \
			WARN(1, fmt, ##__VA_ARGS__);                      \
		}                                                         \
		__wo;                                                     \
	})
#define WARN_TAINT(c, taint, fmt, ...) WARN(c, fmt, ##__VA_ARGS__)
#define WARN_TAINT_ONCE(c, taint, fmt, ...) WARN_ONCE(c, fmt, ##__VA_ARGS__)
#define BUILD_BUG_ON_ZERO(e) ((int)(sizeof(struct { int : (-!!(e)); })))
#define BUILD_BUG_ON_MSG(c, msg) _Static_assert(!(c), msg)
#define BUILD_BUG_ON_NOT_POWER_OF_2(n) \
	BUILD_BUG_ON((n) == 0 || (((n) & ((n) - 1)) != 0))
#define BUILD_BUG() BUILD_BUG_ON(1)
static inline void dump_stack(void)
{
	kprintf("Call Trace: (none here)\n");
}

/* errno values the kernel shim leaves out */
#define EACCES 13
#define EFBIG 27
#define ENOTTY 25
#define ETIME 62
#define ENOLINK 67
#define EBADMSG 74
#define EMSGSIZE 90
#define ENETDOWN 100
#define ENOBUFS 105
#define ENOTCONN 107
#define ECONNREFUSED 111
#define EHOSTUNREACH 113
#ifndef EHOSTDOWN
#define EHOSTDOWN 112
#endif
#define EINPROGRESS 115
#define ECANCELED 125
#ifndef ESPIPE
#define ESPIPE 29
#endif
#ifndef ESRCH
#define ESRCH 3
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef EILSEQ
#define EILSEQ 84
#endif
/* the clock of the time stamps the Intel driver correlates */
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif
#ifndef EADDRNOTAVAIL
#define EADDRNOTAVAIL 99
#endif
#ifndef ECONNRESET
#define ECONNRESET 104
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif

#ifdef WL_HOST_WITH_NET
/* what the network code takes from memory.h and console.h, which the
 * kernel shim keeps out (host/wifi/hnet.c) */
void mm_memset(void *dest, int val, size_t len);
void mm_memcpy(void *dest, const void *src, size_t len);
uint64_t mm_get_free_pages(void);
int kvsnprintf(char *buffer, size_t size, const char *format,
	       __builtin_va_list args);
struct mutex;
int mutex_held(const struct mutex *m);
#endif

static inline int refcount_inc_not_zero(refcount_t *r)
{
	int c = __atomic_load_n(&r->counter, __ATOMIC_RELAXED);

	do {
		if (c <= 0)
			return 0;
	} while (!__atomic_compare_exchange_n(&r->counter, &c, c + 1, 0,
					      __ATOMIC_ACQUIRE,
					      __ATOMIC_RELAXED));
	return 1;
}

typedef __builtin_va_list va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_end(ap) __builtin_va_end(ap)
#define va_arg(ap, type) __builtin_va_arg(ap, type)
#define va_copy(d, s) __builtin_va_copy(d, s)
char *kstrcpy(char *d, const char *s);
char *kstrncpy(char *d, const char *s, size_t n);

/* ---- simulated CPUs and the preemption gate ---- */
#define _KERNEL_PERCPU_H_
#define _KERNEL_INTERRUPT_H_
int h_sim_cpu(void);
void h_set_sim_cpu(int cpu);
void h_cpu_gate_lock(int cpu);
void h_cpu_gate_unlock(int cpu);
extern __thread int t_gate_depth;
extern __thread int t_gate_cpu;
static inline void percpu_preempt_disable(void)
{
	if (t_gate_depth++ == 0) {
		t_gate_cpu = h_sim_cpu();
		h_cpu_gate_lock(t_gate_cpu);
	}
}
static inline void percpu_preempt_enable(void)
{
	if (--t_gate_depth == 0)
		h_cpu_gate_unlock(t_gate_cpu);
	if (t_gate_depth < 0)
		test_bug("preempt gate underflow", __FILE__, __LINE__, __func__);
}
static inline int percpu_preempt_count(void)
{
	return t_gate_depth;
}
/* What preempt.h reads: the gate, and interrupts in progress above it. */
#define preempt_word()                                                   \
	((uint32_t)t_gate_depth |                                        \
	 (uint64_t)(uint32_t)this_cpu()->interrupt_nesting << 32)
/* The kernel's in_atomic(), might_sleep() and so on, on the interrupt flag
 * and the spinlock count of the thread. */
#undef might_sleep
#define irqs_disabled preempt_irqs_disabled
#include <kernel/ke/preempt.h>
#undef irqs_disabled
#undef debug_sleep_forbidden
#define debug_sleep_forbidden() (t_spins_held != 0)
static inline uint32_t this_cpu_id(void)
{
	return (uint32_t)h_sim_cpu();
}
struct wl_host_percpu {
	volatile int interrupt_nesting;
};
extern struct wl_host_percpu wl_host_percpu_area;
static inline struct wl_host_percpu *this_cpu(void)
{
	return &wl_host_percpu_area;
}
static inline uint32_t percpu_get_online_count(void)
{
	return WL_HOST_CPUS;
}
int sched_need_resched(void);
task_t *sched_add_task_on_cpu(task_entry_t entry, void *arg, void *stack,
			      size_t size, uint32_t cpu);

/* ---- the rest of the wait_event family (polling the global sequence) ---- */
#define WQ_WAIT_UNINTERRUPTIBLE 0
#define WQ_WAIT_INTERRUPTIBLE 1
#define WQ_WAIT_KILLABLE 2
struct wait_queue_entry;
unsigned long long h_now_ns(void);
/* 1 when the condition became true, 0 when the deadline passed. */
#define __wait_event_core(wq_head, condition, deadline_ns, mode)         \
	({                                                               \
		long __r;                                                \
		volatile unsigned long long __dlv = (deadline_ns);       \
		(void)(wq_head);                                         \
		(void)(mode);                                            \
		might_sleep();                                           \
		for (;;) {                                               \
			unsigned long __s = h_wq_seq();                  \
			if (condition) {                                 \
				__r = 1;                                 \
				break;                                   \
			}                                                \
			if (__dlv && h_now_ns() >= __dlv) {              \
				__r = (condition) ? 1 : 0;               \
				break;                                   \
			}                                                \
			if (__dlv)                                       \
				h_usleep(200);                           \
			else                                             \
				h_wq_wait(__s);                          \
		}                                                        \
		__r;                                                     \
	})
#define wait_event_timeout(wq_head, condition, timeout_ms)               \
	({                                                               \
		unsigned long long __dl = h_now_ns() +                   \
			(unsigned long long)(timeout_ms) * 1000000ULL;   \
		long __w = __wait_event_core(wq_head, condition, __dl, 0); \
		if (__w) {                                               \
			unsigned long long __n = h_now_ns();             \
			__w = __n >= __dl ? 1 : (long)((__dl - __n + 999999ULL) / 1000000ULL); \
		}                                                        \
		__w;                                                     \
	})
#define wait_event_interruptible_timeout(wq, c, t) wait_event_timeout(wq, c, t)
#define wait_event_killable(wq_head, condition)                          \
	({                                                               \
		wait_event(wq_head, condition);                          \
		0L;                                                      \
	})
#define wq_wake_poll(h, key) ((void)(h), (void)(key), h_wq_wake(), 0)

/* ---- completions (kernel/ke/completion.h types, host functions) ---- */
#define _KERNEL_KE_COMPLETION_HOST 1

/* ---- mutex additions ---- */
int mutex_lock_interruptible(struct mutex *m);
void mutex_destroy(struct mutex *m);

/* ---- physical memory ---- */
#define MEMORY_H
#define PAGE_SIZE 0x1000UL
#define KERNEL_OFFSET 0xFFFFFFFF80000000ULL
#ifndef WL_HOST_PHYS_PAGES /* (a harness may need more) */
#define WL_HOST_PHYS_PAGES 16384u /* 64 MB */
#endif
#define WL_HOST_PHYS_FIRST 0x100000ULL /* physical address of page 0 */
extern unsigned long wl_host_arena;
#define PHYS_MAP_BASE ((uint64_t)wl_host_arena - WL_HOST_PHYS_FIRST)
static inline void *phys_to_virt(uint64_t p)
{
	return (void *)(PHYS_MAP_BASE + p);
}
static inline uint64_t virt_to_phys(void *v)
{
	return (uint64_t)v - PHYS_MAP_BASE;
}
static inline bool is_phys_in_direct_map(uint64_t p)
{
	return p - WL_HOST_PHYS_FIRST < (uint64_t)WL_HOST_PHYS_PAGES * PAGE_SIZE;
}
static inline bool is_direct_map_addr(uint64_t a)
{
	return a >= wl_host_arena &&
	       a < wl_host_arena + (uint64_t)WL_HOST_PHYS_PAGES * PAGE_SIZE;
}
uint64_t mm_allocate_contiguous_pages(size_t n);
uint64_t mm_allocate_contiguous_pages_aligned(size_t n, size_t align);
uint64_t mm_allocate_contiguous_pages_below(size_t n, size_t align,
					    uint64_t max_phys);
/* tests: ordinary allocations from the top of the arena */
extern int wl_host_alloc_top_down;
void mm_free_contiguous_pages(uint64_t phys, size_t n);
uint64_t mm_get_physical_address(uint64_t vaddr);
#define MM_MMIO_UC 0
uint64_t mm_map_mmio_flags(uint64_t phys, size_t pages, int attr);
void mm_unmap_mmio(uint64_t virt, size_t pages);
void *krealloc(void *p, size_t n);
/* Pages the host allocator has handed out (leak checks). */
size_t wl_host_pages_in_use(void);

/* ---- the VFS calls of the firmware loader ---- */
#define LIKEOS_VFS_H
#include <kernel/uapi/status.h>
#include <kernel/uapi/stat.h>
typedef struct vfs_file vfs_file_t;
int vfs_stat(const char *path, struct kstat *st);
int vfs_open(const char *path, int flags, vfs_file_t **out);
long vfs_read(vfs_file_t *f, void *buf, long bytes);
int vfs_close(vfs_file_t *f);
/* Make /lib/firmware/<name> exist with this content (NULL: remove). */
void wl_host_fw_set(const char *name, const void *data, size_t len);

/* ---- the network timer wheel on a fake tick ---- */
uint64_t timer_ticks(void);
uint64_t timer_ms_to_ticks(uint64_t ms);
uint64_t timer_get_realtime_ns(void);
/* Advance the fake tick by n and run what became due (in this thread). */
void wl_host_tick(uint64_t n);

/* ---- random numbers ---- */
#define _KERNEL_RANDOM_H_
int random_get_bytes(void *buf, size_t len, int blocking);
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len);
uint32_t random_u32(void);
uint64_t random_u64(void);
void random_add_entropy(const void *data, size_t len);

#endif /* HOST_WIFI_PRELUDE_H */
