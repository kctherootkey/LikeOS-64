/* LikeOS wireless compat layer -- time: jiffies, ktime, delays, polling
 * loops and timer_list (jiffies.h, ktime.h, timekeeping.h, delay.h,
 * iopoll.h, timer.h).
 *
 * A jiffy is one millisecond here (HZ = 1000): `jiffies' is the
 * monotonic clock in milliseconds.  This is the unit the LikeOS work
 * queue, completion and wait_event timeouts already take (their
 * msecs_to_jiffies is the identity), so a driver's
 * queue_delayed_work(wq, w, HZ / 10) or wait_event_timeout(wq, c, HZ)
 * means what it says.  It is independent of the scheduler tick, whose
 * rate is calibrated at boot.
 *
 * timer_list timers run on the network timer wheel (kernel/net/
 * net_timer.c): callbacks in softirq context (a kernel thread with
 * interrupts on), one at a time, with the tick's resolution (a few ms).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_JIFFIES_H
#define WL_JIFFIES_H

#include <wl/types.h>
#include <wl/atomic.h>
#include <wl/spinlock.h>

/* ---- jiffies ---- */
#define HZ 1000
#define USER_HZ 100
/* The count starts five minutes before its 32-bit wrap, as the drivers
 * know it: a time stamp of 0 (a field never set) is then always far in
 * the past -- iwlwifi's "last 6 GHz passive scan" and its firmware debug
 * windows, the rate-limit states -- never "just now" in the first minutes
 * after boot. */
#define INITIAL_JIFFIES ((unsigned long)(unsigned int)(-300 * HZ))
#define MAX_JIFFY_OFFSET ((LONG_MAX >> 1) - 1)
static inline unsigned long wl_jiffies(void)
{
	return INITIAL_JIFFIES + (unsigned long)(hrtimer_now_ns() / 1000000ULL);
}
#define jiffies wl_jiffies()
#define jiffies_64 ((u64)wl_jiffies())
static inline u64 get_jiffies_64(void)
{
	return wl_jiffies();
}
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define time_before_eq(a, b) time_after_eq(b, a)
#define time_in_range(a, b, c) (time_after_eq(a, b) && time_before_eq(a, c))
#define time_in_range_open(a, b, c) (time_after_eq(a, b) && time_before(a, c))
#define time_after64(a, b) ((s64)((b) - (a)) < 0)
#define time_before64(a, b) time_after64(b, a)
#define time_after32(a, b) ((s32)((u32)(b) - (u32)(a)) < 0)
#define time_before32(a, b) time_after32(b, a)
#define time_after_eq64(a, b) ((s64)((a) - (b)) >= 0)
#define time_before_eq64(a, b) time_after_eq64(b, a)
#define time_is_before_jiffies(a) time_after(jiffies, a)
#define time_is_after_jiffies(a) time_before(jiffies, a)
#define time_is_before_eq_jiffies(a) time_after_eq(jiffies, a)
#define time_is_after_eq_jiffies(a) time_before_eq(jiffies, a)
#define time_is_before_jiffies64(a) time_after64(get_jiffies_64(), a)
#define time_is_after_jiffies64(a) time_before64(get_jiffies_64(), a)
/* msecs_to_jiffies / usecs_to_jiffies: the work queue header's. */
static inline unsigned int jiffies_to_msecs(unsigned long j)
{
	return (unsigned int)j;
}
static inline unsigned int jiffies_to_usecs(unsigned long j)
{
	return (unsigned int)(j * 1000UL);
}
static inline u64 jiffies_to_nsecs(unsigned long j)
{
	return (u64)j * 1000000ULL;
}
static inline unsigned long nsecs_to_jiffies(u64 n)
{
	return (unsigned long)(n / 1000000ULL);
}
static inline u64 nsecs_to_jiffies64(u64 n)
{
	return n / 1000000ULL;
}
#define secs_to_jiffies(s) ((unsigned long)(s) * HZ)
#define jiffies_to_secs(j) ((unsigned long)(j) / HZ)
#define jiffies_delta_to_msecs(d) jiffies_to_msecs(max((long)(d), 0L))
#define round_jiffies(j) (j)
#define round_jiffies_relative(j) (j)
#define round_jiffies_up(j) (j)
#define round_jiffies_up_relative(j) (j)
#define __round_jiffies_relative(j, cpu) (j)

/* ---- ktime ---- */
typedef s64 ktime_t;
#define NSEC_PER_USEC 1000L
#define NSEC_PER_MSEC 1000000L
#define NSEC_PER_SEC 1000000000L
#define USEC_PER_MSEC 1000L
#define USEC_PER_SEC 1000000L
#define MSEC_PER_SEC 1000L
#define KTIME_MAX ((s64)~((u64)1 << 63))
#define KTIME_SEC_MAX (KTIME_MAX / NSEC_PER_SEC)
static inline ktime_t ktime_get(void)
{
	return (ktime_t)hrtimer_now_ns();
}
#define ktime_get_boottime() ktime_get()
#define ktime_get_raw() ktime_get()
#define ktime_get_coarse() ktime_get()
#define ktime_get_coarse_boottime() ktime_get()
#define ktime_get_clocktai() ktime_get_real()
static inline ktime_t ktime_get_real(void)
{
	return (ktime_t)timer_get_realtime_ns();
}
static inline u64 ktime_get_ns(void)
{
	return hrtimer_now_ns();
}
#define ktime_get_boottime_ns() ktime_get_ns()
#define ktime_get_mono_fast_ns() ktime_get_ns()
#define ktime_get_boot_fast_ns() ktime_get_ns()
#define ktime_get_raw_ns() ktime_get_ns()
#define ktime_get_coarse_ns() ktime_get_ns()
#define ktime_get_coarse_boottime_ns() ktime_get_ns()
#define ktime_get_real_ns() ((u64)ktime_get_real())
#define local_clock() ktime_get_ns()
#define sched_clock() ktime_get_ns()
#define running_clock() ktime_get_ns()
static inline time64_t ktime_get_seconds(void)
{
	return (time64_t)(hrtimer_now_ns() / NSEC_PER_SEC);
}
#define ktime_get_boottime_seconds() ktime_get_seconds()
static inline time64_t ktime_get_real_seconds(void)
{
	return (time64_t)(timer_get_realtime_ns() / NSEC_PER_SEC);
}
static inline s64 ktime_to_ns(ktime_t k)
{
	return k;
}
static inline s64 ktime_to_us(ktime_t k)
{
	return k / NSEC_PER_USEC;
}
static inline s64 ktime_to_ms(ktime_t k)
{
	return k / NSEC_PER_MSEC;
}
static inline ktime_t ns_to_ktime(u64 ns)
{
	return (ktime_t)ns;
}
static inline ktime_t us_to_ktime(u64 us)
{
	return (ktime_t)(us * NSEC_PER_USEC);
}
static inline ktime_t ms_to_ktime(u64 ms)
{
	return (ktime_t)(ms * NSEC_PER_MSEC);
}
#define ktime_set(secs, nsecs) ((ktime_t)(secs) * NSEC_PER_SEC + (nsecs))
#define ktime_add(a, b) ((a) + (b))
#define ktime_sub(a, b) ((a) - (b))
#define ktime_add_ns(k, n) ((k) + (ktime_t)(n))
#define ktime_sub_ns(k, n) ((k) - (ktime_t)(n))
#define ktime_add_us(k, u) ((k) + (ktime_t)(u) * NSEC_PER_USEC)
#define ktime_sub_us(k, u) ((k) - (ktime_t)(u) * NSEC_PER_USEC)
#define ktime_add_ms(k, m) ((k) + (ktime_t)(m) * NSEC_PER_MSEC)
#define ktime_sub_ms(k, m) ((k) - (ktime_t)(m) * NSEC_PER_MSEC)
#define ktime_add_safe(a, b) ((a) + (b))
static inline int ktime_compare(ktime_t a, ktime_t b)
{
	return a < b ? -1 : (a > b ? 1 : 0);
}
#define ktime_after(a, b) ((a) > (b))
#define ktime_before(a, b) ((a) < (b))
#define ktime_us_delta(later, earlier) ktime_to_us((later) - (earlier))
#define ktime_ms_delta(later, earlier) ktime_to_ms((later) - (earlier))
#define ktime_divns(k, div) ((s64)(k) / (s64)(div))
#define ktime_to_timespec64(k) ns_to_timespec64(k)
static inline bool ktime_is_zero(ktime_t k)
{
	return k == 0;
}
struct timespec64 {
	time64_t tv_sec;
	long tv_nsec;
};
struct timeval_compat {
	time64_t tv_sec;
	long tv_usec;
};
static inline struct timespec64 ns_to_timespec64(s64 nsec)
{
	struct timespec64 ts = { .tv_sec = nsec / NSEC_PER_SEC,
				 .tv_nsec = nsec % NSEC_PER_SEC };

	if (ts.tv_nsec < 0) {
		ts.tv_sec--;
		ts.tv_nsec += NSEC_PER_SEC;
	}
	return ts;
}
static inline s64 timespec64_to_ns(const struct timespec64 *ts)
{
	return ts->tv_sec * NSEC_PER_SEC + ts->tv_nsec;
}
static inline void ktime_get_real_ts64(struct timespec64 *ts)
{
	*ts = ns_to_timespec64(ktime_get_real());
}
static inline void ktime_get_ts64(struct timespec64 *ts)
{
	*ts = ns_to_timespec64(ktime_get());
}
#define ktime_get_boottime_ts64(ts) ktime_get_ts64(ts)
#define ktime_get_raw_ts64(ts) ktime_get_ts64(ts)
#define ktime_get_coarse_real_ts64(ts) ktime_get_real_ts64(ts)
struct tm {
	int tm_sec, tm_min, tm_hour, tm_mday, tm_mon;
	long tm_year;
	int tm_wday, tm_yday;
};
void time64_to_tm(time64_t totalsecs, int offset, struct tm *result);

/* ---- delays (the LikeOS ones: udelay, mdelay, msleep, usleep_range,
 * fsleep, msleep_interruptible) ---- */
static inline void ndelay(unsigned long ns)
{
	udelay((ns + 999) / 1000);
}
static inline void ssleep(unsigned int secs)
{
	msleep(secs * 1000);
}
#define usleep_range_state(min, max, state) usleep_range(min, max)
#define usleep_idle_range(min, max) usleep_range(min, max)
#define msleep_idle(ms) msleep(ms)

/* ---- polling loops (iopoll.h).  `cond' is evaluated after each read;
 * 0 when it became true, -ETIMEDOUT otherwise (with a last read after
 * the deadline, so a slow caller does not report a false timeout) ---- */
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us,           \
			  sleep_before_read, args...)                    \
	({                                                               \
		u64 __timeout_us = (timeout_us);                         \
		unsigned long __sleep_us = (sleep_us);                   \
		u64 __end = ktime_get_ns() + __timeout_us * 1000ULL;     \
		might_sleep_if((__sleep_us) != 0);                       \
		if (sleep_before_read && __sleep_us)                     \
			usleep_range((__sleep_us >> 2) + 1, __sleep_us); \
		for (;;) {                                               \
			(val) = op(args);                                \
			if (cond)                                        \
				break;                                   \
			if (__timeout_us && ktime_get_ns() > __end) {    \
				(val) = op(args);                        \
				break;                                   \
			}                                                \
			if (__sleep_us)                                  \
				usleep_range((__sleep_us >> 2) + 1, __sleep_us); \
			cpu_relax();                                     \
		}                                                        \
		(cond) ? 0 : -ETIMEDOUT;                                 \
	})
#define read_poll_timeout_atomic(op, val, cond, delay_us, timeout_us,    \
				 delay_before_read, args...)             \
	({                                                               \
		u64 __timeout_us = (timeout_us);                         \
		unsigned long __delay_us = (delay_us);                   \
		u64 __end = ktime_get_ns() + __timeout_us * 1000ULL;     \
		if (delay_before_read && __delay_us)                     \
			udelay(__delay_us);                              \
		for (;;) {                                               \
			(val) = op(args);                                \
			if (cond)                                        \
				break;                                   \
			if (__timeout_us && ktime_get_ns() > __end) {    \
				(val) = op(args);                        \
				break;                                   \
			}                                                \
			if (__delay_us)                                  \
				udelay(__delay_us);                      \
			cpu_relax();                                     \
		}                                                        \
		(cond) ? 0 : -ETIMEDOUT;                                 \
	})
#define readx_poll_timeout(op, addr, val, cond, sleep_us, timeout_us)    \
	read_poll_timeout(op, val, cond, sleep_us, timeout_us, 0, addr)
#define readx_poll_timeout_atomic(op, addr, val, cond, delay_us, timeout_us) \
	read_poll_timeout_atomic(op, val, cond, delay_us, timeout_us, 0, addr)
#define readb_poll_timeout(addr, val, cond, s, t) readx_poll_timeout(readb, addr, val, cond, s, t)
#define readw_poll_timeout(addr, val, cond, s, t) readx_poll_timeout(readw, addr, val, cond, s, t)
#define readl_poll_timeout(addr, val, cond, s, t) readx_poll_timeout(readl, addr, val, cond, s, t)
#define readq_poll_timeout(addr, val, cond, s, t) readx_poll_timeout(readq, addr, val, cond, s, t)
#define readb_poll_timeout_atomic(addr, val, cond, d, t) readx_poll_timeout_atomic(readb, addr, val, cond, d, t)
#define readw_poll_timeout_atomic(addr, val, cond, d, t) readx_poll_timeout_atomic(readw, addr, val, cond, d, t)
#define readl_poll_timeout_atomic(addr, val, cond, d, t) readx_poll_timeout_atomic(readl, addr, val, cond, d, t)
#define readq_poll_timeout_atomic(addr, val, cond, d, t) readx_poll_timeout_atomic(readq, addr, val, cond, d, t)
#define readl_relaxed_poll_timeout(addr, val, cond, s, t) readl_poll_timeout(addr, val, cond, s, t)
#define readl_relaxed_poll_timeout_atomic(addr, val, cond, d, t) readl_poll_timeout_atomic(addr, val, cond, d, t)
#define poll_timeout_us(op, cond, sleep_us, timeout_us, sleep_before_op) \
	({                                                               \
		u64 __pt_end = ktime_get_ns() + (u64)(timeout_us) * 1000ULL; \
		unsigned long __pt_sleep = (sleep_us);                   \
		int __pt_ret;                                            \
		if ((sleep_before_op) && __pt_sleep)                     \
			usleep_range((__pt_sleep >> 2) + 1, __pt_sleep); \
		for (;;) {                                               \
			op;                                              \
			if (cond) {                                      \
				__pt_ret = 0;                            \
				break;                                   \
			}                                                \
			if (ktime_get_ns() > __pt_end) {                 \
				op;                                      \
				__pt_ret = (cond) ? 0 : -ETIMEDOUT;      \
				break;                                   \
			}                                                \
			if (__pt_sleep)                                  \
				usleep_range((__pt_sleep >> 2) + 1, __pt_sleep); \
			cpu_relax();                                     \
		}                                                        \
		__pt_ret;                                                \
	})

/* ---- timer_list (wl_timer.c) ---- */
struct timer_list {
	net_timer_t nt;
	unsigned long expires; /* jiffies */
	void (*function)(struct timer_list *t);
	u32 flags;
	volatile int shutdown; /* timer_shutdown*: never re-armed */
};
#define TIMER_DEFERRABLE 0x00080000u
#define TIMER_PINNED 0x00200000u
#define TIMER_IRQSAFE 0x00400000u
void wl_timer_setup(struct timer_list *t, void (*fn)(struct timer_list *),
		    unsigned int flags);
#define timer_setup(t, fn, flags) wl_timer_setup((t), (fn), (flags))
#define timer_setup_on_stack(t, fn, flags) wl_timer_setup((t), (fn), (flags))
#define destroy_timer_on_stack(t) do { (void)(t); } while (0)
#define __TIMER_INITIALIZER(_fn, _flags)                                 \
	{                                                                \
		.nt = { .fn = wl_timer_trampoline }, .function = (_fn),  \
		.flags = (_flags)                                        \
	}
#define DEFINE_TIMER(_name, _fn)                                         \
	struct timer_list _name = __TIMER_INITIALIZER(_fn, 0)
void wl_timer_trampoline(net_timer_t *nt);
/* Arm (or move) to fire at `expires' (jiffies).  1 when it was pending.
 * Any context. */
int mod_timer(struct timer_list *t, unsigned long expires);
int mod_timer_pending(struct timer_list *t, unsigned long expires);
int timer_reduce(struct timer_list *t, unsigned long expires);
void add_timer(struct timer_list *t);
#define add_timer_on(t, cpu) add_timer(t)
#define add_timer_global(t) add_timer(t)
/* Disarm; 1 when it was pending.  Any context. */
int timer_delete(struct timer_list *t);
/* Disarm and wait for a running callback.  Process context or softirq
 * context of another timer; never from the timer's own callback. */
int timer_delete_sync(struct timer_list *t);
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)
#define try_to_del_timer_sync(t) timer_delete(t)
/* Disarm for good: later mod_timer calls are ignored. */
int timer_shutdown(struct timer_list *t);
int timer_shutdown_sync(struct timer_list *t);
static inline int timer_pending(const struct timer_list *t)
{
	return net_timer_pending(&t->nt);
}
#define from_timer(var, callback_timer, timer_fieldname)                 \
	container_of(callback_timer, typeof(*var), timer_fieldname)
#define timer_container_of(var, callback_timer, timer_fieldname)         \
	container_of(callback_timer, typeof(*var), timer_fieldname)

/* hrtimer: the LikeOS hrtimer_t is a different object; drivers here use
 * timer_list.  hrtimer users are adapted in their port. */

#endif /* WL_JIFFIES_H */
