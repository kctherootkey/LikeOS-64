// LikeOS -- time of day, clocks, sleeping and interval timers.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/hrtimer.h>
#include <kernel/ke/signal.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/posix_timers.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/timer.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>

typedef struct {
	long tv_sec;
	long tv_usec;
} k_timeval_t;

int64_t sys_time(uint64_t tloc)
{
	uint64_t sec = timer_get_epoch();
	if (tloc && validate_user_ptr(tloc, sizeof(uint64_t))) {
		copy_to_user((void *)tloc, &sec, sizeof(sec));
	}
	return (int64_t)sec;
}

int64_t sys_gettimeofday(uint64_t tv, uint64_t tz)
{
	(void)tz;
	if (!validate_user_ptr(tv, sizeof(k_timeval_t)))
		return -EFAULT;
	k_timeval_t kv;
	/* The wall clock: the monotonic clock plus its offset, both taken
	 * at once (timer_get_realtime_ns). */
	uint64_t rt_ns = timer_get_realtime_ns();

	kv.tv_sec = (long)(rt_ns / 1000000000ULL);
	kv.tv_usec = (long)((rt_ns % 1000000000ULL) / 1000ULL);

	if (copy_to_user((void *)tv, &kv, sizeof(kv)) < 0) {
		return -EFAULT;
	}
	return 0;
}

int64_t sys_settimeofday(uint64_t tv_ptr, uint64_t tz)
{
	(void)tz;
	/* Setting the wall-clock is a system-wide change: privileged only. */
	if (!capable())
		return -EPERM;
	if (!validate_user_ptr(tv_ptr, sizeof(k_timeval_t)))
		return -EFAULT;
	k_timeval_t kv;
	if (copy_from_user(&kv, (const void *)tv_ptr, sizeof(kv)) < 0)
		return -EFAULT;
	/* Set the wall-clock time (adjusts boot_epoch and writes CMOS RTC) */
	timer_set_time((uint64_t)kv.tv_sec);
	return 0;
}

// A CPU time (microseconds, see utime_us) -> seconds and microseconds.
void cputime_to_timeval(uint64_t us, int64_t *sec, int64_t *usec)
{
	*sec = (int64_t)(us / 1000000ULL);
	*usec = (int64_t)(us % 1000000ULL);
}

// Forward declaration for signal functions
extern ktimer_t timer_create_internal(task_t *task, clockid_t clockid,
				      struct k_sigevent *sevp);
extern int timer_settime_internal(ktimer_t timerid, int flags,
				  const struct k_itimerspec *new_value,
				  struct k_itimerspec *old_value);
extern int timer_gettime_internal(ktimer_t timerid,
				  struct k_itimerspec *curr_value);
extern int timer_getoverrun_internal(ktimer_t timerid);
extern int timer_delete_internal(ktimer_t timerid);

/* alarm(), setitimer() and getitimer() set and read the PROCESS's timers,
 * whichever thread calls: see signal_itimer_set(). */

// SYS_ALARM - set alarm clock
int64_t sys_alarm(uint64_t seconds)
{
	task_t *cur = sched_current();

	if (!cur)
		return -EFAULT;
	return (int64_t)signal_alarm(
		cur, seconds > 0xffffffffULL ? 0xffffffffu :
					       (unsigned int)seconds);
}

// SYS_SETITIMER - set interval timer
int64_t sys_setitimer(uint64_t which, uint64_t new_value_ptr,
		      uint64_t old_value_ptr)
{
	task_t *cur = sched_current();
	struct k_itimerval nv, old;
	int r;

	if (!cur)
		return -EFAULT;
	if (which != ITIMER_REAL && which != ITIMER_VIRTUAL &&
	    which != ITIMER_PROF)
		return -EINVAL;
	/* A null new value is read as a zero one: the timer is disarmed. */
	mm_memset(&nv, 0, sizeof(nv));
	if (new_value_ptr &&
	    copy_from_user(&nv, (void *)new_value_ptr, sizeof(nv)) != 0)
		return -EFAULT;
	r = signal_itimer_set(cur, (int)which, &nv,
			      old_value_ptr ? &old : NULL);
	if (r != 0)
		return r;
	if (old_value_ptr &&
	    copy_to_user((void *)old_value_ptr, &old, sizeof(old)) != 0)
		return -EFAULT;
	return 0;
}

// SYS_GETITIMER - get interval timer
int64_t sys_getitimer(uint64_t which, uint64_t curr_value_ptr)
{
	task_t *cur = sched_current();
	struct k_itimerval v;
	int r;

	if (!cur)
		return -EFAULT;
	if (which != ITIMER_REAL && which != ITIMER_VIRTUAL &&
	    which != ITIMER_PROF)
		return -EINVAL;
	r = signal_itimer_get(cur, (int)which, &v);
	if (r != 0)
		return r;
	if (copy_to_user((void *)curr_value_ptr, &v, sizeof(v)) != 0)
		return -EFAULT;
	return 0;
}

// SYS_TIMER_CREATE - create POSIX timer
int64_t sys_timer_create(uint64_t clockid, uint64_t sevp_ptr,
			 uint64_t timerid_ptr)
{
	task_t *cur = sched_current();
	if (!cur)
		return -EFAULT;

	struct k_sigevent sevp;
	if (sevp_ptr) {
		if (copy_from_user(&sevp, (void *)sevp_ptr,
				   sizeof(struct k_sigevent)) != 0) {
			return -EFAULT;
		}
	} else {
		// Default
		mm_memset(&sevp, 0, sizeof(sevp));
		sevp.sigev_notify = SIGEV_SIGNAL;
		sevp.sigev_signo = SIGALRM;
	}

	switch (sevp.sigev_notify) {
	case SIGEV_SIGNAL:
	case SIGEV_THREAD: /* (the library's; a signal, for the kernel) */
	case SIGEV_THREAD_ID:
		if (sevp.sigev_signo <= 0 || sevp.sigev_signo >= NSIG)
			return -EINVAL;
		break;
	case SIGEV_NONE:
		break;
	default:
		return -EINVAL;
	}

	/* SIGEV_THREAD_ID: the signal goes to one thread, which has to be a
	 * thread of this process. */
	if (sevp.sigev_notify == SIGEV_THREAD_ID) {
		uint32_t mytg = cur->tgid ? cur->tgid : cur->id;
		uint32_t tg = 0;
		task_t *t;
		uint64_t fl;

		if (sevp.sigev_signo <= 0 || sevp.sigev_signo >= NSIG ||
		    sevp.sigev_tid <= 0)
			return -EINVAL;
		spin_lock_irqsave(&g_task_list_lock, &fl);
		t = sched_find_task_by_id_locked((uint32_t)sevp.sigev_tid);
		if (t && !t->reaped && !t->condemned)
			tg = t->tgid ? t->tgid : t->id;
		spin_unlock_irqrestore(&g_task_list_lock, fl);
		if (tg != mytg)
			return -EINVAL;
	}

	ktimer_t tid;
	int r = posix_timer_create(cur, (clockid_t)clockid,
				   sevp_ptr ? &sevp : NULL, &tid);
	if (r < 0)
		return r;

	if (copy_to_user((void *)timerid_ptr, &tid, sizeof(ktimer_t)) != 0) {
		posix_timer_delete(cur, tid);
		return -EFAULT;
	}

	return 0;
}

// SYS_TIMER_SETTIME - set POSIX timer
int64_t sys_timer_settime(uint64_t timerid, uint64_t flags,
			  uint64_t new_value_ptr, uint64_t old_value_ptr)
{
	struct k_itimerspec new_value, old_value;

	if (copy_from_user(&new_value, (void *)new_value_ptr,
			   sizeof(struct k_itimerspec)) != 0) {
		return -EFAULT;
	}

	int ret = posix_timer_settime(sched_current(), (ktimer_t)timerid,
				      (int)flags, &new_value,
				      old_value_ptr ? &old_value : NULL);
	if (ret < 0) {
		return ret;
	}

	if (old_value_ptr) {
		if (copy_to_user((void *)old_value_ptr, &old_value,
				 sizeof(struct k_itimerspec)) != 0) {
			return -EFAULT;
		}
	}

	return 0;
}

// SYS_TIMER_GETTIME - get POSIX timer
int64_t sys_timer_gettime(uint64_t timerid, uint64_t curr_value_ptr)
{
	struct k_itimerspec curr_value;

	int ret = posix_timer_gettime(sched_current(), (ktimer_t)timerid,
				      &curr_value);
	if (ret < 0) {
		return ret;
	}

	if (copy_to_user((void *)curr_value_ptr, &curr_value,
			 sizeof(struct k_itimerspec)) != 0) {
		return -EFAULT;
	}

	return 0;
}

// SYS_TIMER_GETOVERRUN - get timer overrun count
int64_t sys_timer_getoverrun(uint64_t timerid)
{
	return posix_timer_getoverrun(sched_current(), (ktimer_t)timerid);
}

// SYS_TIMER_DELETE - delete POSIX timer
int64_t sys_timer_delete(uint64_t timerid)
{
	return posix_timer_delete(sched_current(), (ktimer_t)timerid);
}

/* Sleep on the high-resolution timer queue until an absolute monotonic
 * deadline; on a signal, write what was left to *rem_ptr (relative) and
 * report EINTR.  Shared by nanosleep and clock_nanosleep. */
static int64_t sleep_until_ns(uint64_t abs_ns, uint64_t rem_ptr)
{
	uint64_t remaining = 0;
	int rc = hrtimer_sleep_until(abs_ns, &remaining);

	if (rc == -EINTR && rem_ptr) {
		struct k_timespec rem;

		rem.tv_sec = remaining / 1000000000ULL;
		rem.tv_nsec = remaining % 1000000000ULL;
		if (copy_to_user((void *)rem_ptr, &rem, sizeof(rem)) != 0)
			return -EFAULT;
	}
	return rc;
}

static int timespec_valid(const struct k_timespec *ts)
{
	return ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000L;
}

// SYS_NANOSLEEP - sleep with nanosecond precision
int64_t sys_nanosleep(uint64_t req_ptr, uint64_t rem_ptr)
{
	struct k_timespec req;

	if (copy_from_user(&req, (void *)req_ptr, sizeof(struct k_timespec)) !=
	    0)
		return -EFAULT;
	if (!timespec_valid(&req))
		return -EINVAL;

	uint64_t total_ns =
		(uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
	if (total_ns == 0)
		return 0;
	return sleep_until_ns(hrtimer_now_ns() + total_ns, rem_ptr);
}

/* SYS_CLOCK_NANOSLEEP - nanosleep against a named clock, optionally to an
 * absolute deadline (TIMER_ABSTIME).  An absolute sleep reports no
 * remaining time, as the deadline itself is the remaining time. */
int64_t sys_clock_nanosleep(uint64_t clk_id, uint64_t flags, uint64_t req_ptr,
			    uint64_t rem_ptr)
{
	struct k_timespec req;

	switch (clk_id) {
	case CLOCK_REALTIME:
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_BOOTTIME:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_MONOTONIC_COARSE:
		break;
	case CLOCK_PROCESS_CPUTIME:
	case CLOCK_THREAD_CPUTIME:
		return -EOPNOTSUPP;
	default:
		return -EINVAL;
	}
	if (copy_from_user(&req, (void *)req_ptr, sizeof(struct k_timespec)) !=
	    0)
		return -EFAULT;
	if (!timespec_valid(&req))
		return -EINVAL;

	uint64_t req_ns =
		(uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
	uint64_t abs_ns;

	if (flags & TIMER_ABSTIME) {
		/* Translate a REALTIME deadline into the monotonic clock the
		 * timers run on; the two differ by the boot epoch. */
		if (clk_id == CLOCK_REALTIME || clk_id == CLOCK_REALTIME_COARSE) {
			uint64_t off =
				timer_realtime_offset_ns(hrtimer_now_ns());
			abs_ns = req_ns > off ? req_ns - off : 0;
		} else {
			abs_ns = req_ns;
		}
		return sleep_until_ns(abs_ns, 0);
	}
	if (req_ns == 0)
		return 0;
	return sleep_until_ns(hrtimer_now_ns() + req_ns, rem_ptr);
}

// SYS_CLOCK_GETTIME - get time from specified clock
int64_t sys_clock_gettime(uint64_t clk_id, uint64_t tp_ptr)
{
	if (!validate_user_ptr(tp_ptr, sizeof(struct k_timespec))) {
		return -EFAULT;
	}

	struct k_timespec tp;
	uint64_t mono_ns = timer_get_precise_ns();

	uint64_t total_secs = mono_ns / 1000000000ULL;
	uint64_t frac_ns = mono_ns % 1000000000ULL;

	switch (clk_id) {
	case CLOCK_REALTIME:
	case CLOCK_REALTIME_COARSE: {
		uint64_t rt_ns = mono_ns + timer_realtime_offset_ns(mono_ns);

		tp.tv_sec = rt_ns / 1000000000ULL;
		tp.tv_nsec = rt_ns % 1000000000ULL;
		break;
	}
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_MONOTONIC_COARSE:
	case CLOCK_BOOTTIME:
		/* One clock behind all four names: nothing here slews or
		 * suspends, so RAW and BOOTTIME cannot differ from MONOTONIC,
		 * and the COARSE variants are simply not any coarser. */
		tp.tv_sec = total_secs;
		tp.tv_nsec = frac_ns;
		break;
	default:
		/* Per-thread CPU clocks for OTHER threads:
		 * pthread_getcpuclockid() encodes the target's tid as
		 * (CLOCK_TID_CPUTIME_BASE | tid).  The same tick accounting
		 * that answers CLOCK_THREAD_CPUTIME_ID for the caller answers
		 * it for any live thread; a dead or unknown tid is EINVAL,
		 * which is what POSIX says a dangling clockid earns.
		 *
		 * Dead starts when the thread enters its exit: exit_lock is
		 * taken first thing in sched_mark_task_exited, before the tid
		 * word is cleared and pthread_join() woken -- has_exited and
		 * TASK_ZOMBIE only follow much later, and the task stays in
		 * the list until the reaper frees it.  And only a thread of
		 * the caller's own process: another process's threads are
		 * not its to time.  Read under the list lock, which is what
		 * keeps the task from being freed meanwhile. */
		if (clk_id >= 0x40000000) {
			uint32_t tid = (uint32_t)(clk_id & 0x3FFFFFFF);
			task_t *cur = sched_current();
			uint64_t us = 0, fl;
			int ok;

			spin_lock_irqsave(&g_task_list_lock, &fl);
			task_t *t = sched_find_task_by_id_locked(tid);
			ok = t && cur &&
			     !__atomic_load_n(&t->exit_lock, __ATOMIC_ACQUIRE) &&
			     !t->has_exited && t->state != TASK_ZOMBIE &&
			     t->tgid == cur->tgid;
			if (ok)
				us = t->utime_us + t->stime_us;
			spin_unlock_irqrestore(&g_task_list_lock, fl);
			if (!ok)
				return -EINVAL;

			tp.tv_sec = us / 1000000ULL;
			tp.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
			break;
		}
		return -EINVAL;
	case 2: // CLOCK_PROCESS_CPUTIME_ID
	case 3: // CLOCK_THREAD_CPUTIME_ID
		// CPU time consumed, not time elapsed.  The tick handler
		// charges user and system time per task (a thread IS a task).
		//
		// THREAD is the calling thread's own.  PROCESS is the whole
		// process's: every thread, live or gone -- the figure
		// getrusage(RUSAGE_SELF) and the processor-time interval
		// timers run on, not the caller's share of it (a main thread
		// asleep while its threads work has used next to nothing).
		{
			task_t *cur = sched_current();
			uint64_t us = 0;

			if (cur && clk_id == CLOCK_PROCESS_CPUTIME_ID) {
				uint64_t u, st;

				task_proc_cputime(cur, &u, &st);
				us = u + st;
			} else if (cur) {
				us = cur->utime_us + cur->stime_us;
			}
			tp.tv_sec = (int64_t)(us / 1000000ULL);
			tp.tv_nsec = (int64_t)((us % 1000000ULL) * 1000ULL);
		}
		break;
	}

	if (copy_to_user((void *)tp_ptr, &tp, sizeof(tp)) != 0) {
		return -EFAULT;
	}

	return 0;
}

// SYS_CLOCK_GETRES - get clock resolution
int64_t sys_clock_getres(uint64_t clk_id, uint64_t res_ptr)
{
	if (clk_id > CLOCK_BOOTTIME && clk_id < 0x40000000) {
		return -EINVAL;
	}

	if (res_ptr) {
		if (!validate_user_ptr(res_ptr, sizeof(struct k_timespec))) {
			return -EFAULT;
		}

		struct k_timespec res;
		// Resolution = 1 tick in nanoseconds
		res.tv_sec = 0;
		res.tv_nsec = 1000000000 / timer_get_frequency();

		if (copy_to_user((void *)res_ptr, &res, sizeof(res)) != 0) {
			return -EFAULT;
		}
	}

	return 0;
}
