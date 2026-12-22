/*
 * Copyright (C) 2026 The LikeOS Project
 */

#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include "syscall.h"
#include "../misc/vdso.h"
#include <string.h>
#include <sys/time.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

#define _NSIG_WORDS (sizeof(sigset_t))

// ============================================================================
// sigset manipulation functions
// ============================================================================

int sigemptyset(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}
	*set = 0;
	return 0;
}

int sigfillset(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}
	*set = ~0UL;
	return 0;
}

int sigaddset(sigset_t *set, int sig)
{
	if (!set || sig <= 0 || sig >= NSIG) {
		errno = EINVAL;
		return -1;
	}
	*set |= (1UL << (sig - 1));
	return 0;
}

int sigdelset(sigset_t *set, int sig)
{
	if (!set || sig <= 0 || sig >= NSIG) {
		errno = EINVAL;
		return -1;
	}
	*set &= ~(1UL << (sig - 1));
	return 0;
}

int sigismember(const sigset_t *set, int sig)
{
	if (!set || sig <= 0 || sig >= NSIG) {
		errno = EINVAL;
		return -1;
	}
	return ((*set) & (1UL << (sig - 1))) ? 1 : 0;
}

// ============================================================================
// Signal handlers
// ============================================================================

// The signal return trampoline: a handler that returns lands here, and
// rt_sigreturn restores the interrupted context.  It is libc's own, hidden,
// so libc.so's sigaction() binds to it directly: a program never has to
// provide or export it (one linked with a version script that keeps its own
// symbols local could not).
__asm__(".text\n"
	".globl __restore_rt\n"
	".hidden __restore_rt\n"
	".type __restore_rt, @function\n"
	"__restore_rt:\n"
	"\tmov $256, %rax\n" /* SYS_RT_SIGRETURN */
	"\tsyscall\n"
	"\thlt\n"
	".size __restore_rt, . - __restore_rt\n");
extern void __restore_rt(void) __attribute__((visibility("hidden")));

sighandler_t signal(int sig, sighandler_t handler)
{
	struct sigaction act, oldact;

	if (sig <= 0 || sig >= NSIG) {
		errno = EINVAL;
		return SIG_ERR;
	}

	memset(&act, 0, sizeof(act));
	act.sa_handler = handler;
	sigemptyset(&act.sa_mask);
	act.sa_flags =
		SA_RESTORER; // Do NOT set SA_RESTART - syscalls return EINTR
	act.sa_restorer = __restore_rt;

	if (sigaction(sig, &act, &oldact) < 0) {
		return SIG_ERR;
	}

	return oldact.sa_handler;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
	/* SIGKILL and SIGSTOP refuse only a new action; their current one
	 * can be read like any other signal's. */
	if (sig <= 0 || sig >= NSIG ||
	    (act && (sig == SIGKILL || sig == SIGSTOP))) {
		errno = EINVAL;
		return -1;
	}

	// If act is provided and doesn't have a restorer set, we must provide one
	// because the kernel can't execute code on the non-executable stack.
	// The kernel reads the flags as one 64-bit word whose upper half is
	// __sa_flags_hi; a caller that only set sa_flags (an int, as POSIX has
	// it) left that half undefined, so the record always goes through a
	// copy with it cleared.
	struct sigaction modified_act;
	const struct sigaction *act_to_use = NULL;

	if (act) {
		modified_act = *act;
		modified_act.__sa_flags_hi = 0;
		if (!(modified_act.sa_flags & SA_RESTORER)) {
			modified_act.sa_flags |= SA_RESTORER;
			modified_act.sa_restorer = __restore_rt;
		}
		act_to_use = &modified_act;
	}

	long ret = syscall4(SYS_RT_SIGACTION, sig, (long)act_to_use,
			    (long)oldact, _NSIG_WORDS);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	if (oldact)
		oldact->__sa_flags_hi = 0;
	return 0;
}

// ============================================================================
// Signal mask manipulation
// ============================================================================

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
	long ret = syscall4(SYS_RT_SIGPROCMASK, how, (long)set, (long)oldset,
			    _NSIG_WORDS);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int sigpending(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall2(SYS_RT_SIGPENDING, (long)set, _NSIG_WORDS);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int sigsuspend(const sigset_t *mask)
{
	if (!mask) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall2(SYS_RT_SIGSUSPEND, (long)mask, _NSIG_WORDS);
	// sigsuspend always returns -1 with errno = EINTR
	if (ret < 0) {
		errno = (int)(-ret);
	}
	return -1;
}

// ============================================================================
// Signal sending
// ============================================================================

int raise(int sig)
{
	// raise sends signal to current thread
	pid_t pid = getpid();
	return kill(pid, sig);
}

int kill(pid_t pid, int sig)
{
	long ret = syscall2(SYS_KILL, pid, sig);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int killpg(pid_t pgrp, int sig)
{
	// killpg(pgrp, sig) is equivalent to kill(-pgrp, sig)
	if (pgrp <= 0) {
		errno = EINVAL;
		return -1;
	}
	return kill(-pgrp, sig);
}

int sigqueue(pid_t pid, int sig, const sigval_t value)
{
	siginfo_t info;
	memset(&info, 0, sizeof(info));
	info.si_signo = sig;
	info.si_code = SI_QUEUE;
	info.si_pid = getpid();
	/* si_ptr, not a si_value member: siginfo_t carries the union the kernel
	 * defines, and the pointer arm is reached through the accessor both
	 * headers declare. */
	info.si_ptr = value.sival_ptr;

	long ret = syscall3(SYS_RT_SIGQUEUEINFO, pid, sig, (long)&info);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

// ============================================================================
// Signal waiting
// ============================================================================

int sigtimedwait(const sigset_t *set, siginfo_t *info,
		 const struct timespec *timeout)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall4(SYS_RT_SIGTIMEDWAIT, (long)set, (long)info,
			    (long)timeout, _NSIG_WORDS);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return (int)ret; // Returns signal number
}

int sigwaitinfo(const sigset_t *set, siginfo_t *info)
{
	return sigtimedwait(set, info, 0); // No timeout = wait indefinitely
}

// ============================================================================
// Alternate signal stack
// ============================================================================

int sigaltstack(const stack_t *ss, stack_t *old_ss)
{
	long ret = syscall2(SYS_SIGALTSTACK, (long)ss, (long)old_ss);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

// ============================================================================
// Timers
// ============================================================================

unsigned int alarm(unsigned int seconds)
{
	long ret = syscall1(SYS_ALARM, seconds);
	if (ret < 0) {
		return 0; // alarm doesn't set errno
	}
	return (unsigned int)ret;
}

int setitimer(int which, const struct itimerval *new_value,
	      struct itimerval *old_value)
{
	long ret = syscall3(SYS_SETITIMER, which, (long)new_value,
			    (long)old_value);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int getitimer(int which, struct itimerval *curr_value)
{
	long ret = syscall2(SYS_GETITIMER, which, (long)curr_value);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

// ============================================================================
// POSIX timers
// ============================================================================

/*
 * SIGEV_THREAD: the kernel only signals, so each such timer has a thread of
 * its own that waits for the timer's signal and calls the notification
 * function from there.  The kernel timer is a SIGEV_THREAD_ID one aimed at
 * that thread, which keeps the signal blocked and takes it with
 * sigwaitinfo(): no other thread of the program ever sees it.  timer_delete()
 * removes the kernel timer and tells the thread to finish.
 */
#define TIMER_THREAD_SIG SIGRTMAX

extern int futex_wait(volatile int *uaddr, int val,
		      const struct timespec *timeout);
extern int futex_wake(volatile int *uaddr, int count);

struct timer_thread {
	struct timer_thread *next;
	int kid; /* the kernel timer */
	volatile int tid; /* the thread's id once it runs; a futex word */
	volatile int quit;
	pthread_t thread;
	void (*fn)(sigval_t);
	sigval_t val;
};

static struct timer_thread *timer_threads;
static pthread_mutex_t timer_threads_lock = PTHREAD_MUTEX_INITIALIZER;

static void *timer_thread_main(void *arg)
{
	struct timer_thread *t = arg;
	sigset_t all, set;
	siginfo_t si;

	/* Started with every signal blocked already; this only makes sure. */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, NULL);
	sigemptyset(&set);
	sigaddset(&set, TIMER_THREAD_SIG);

	__atomic_store_n(&t->tid, (int)gettid(), __ATOMIC_RELEASE);
	futex_wake(&t->tid, 1);

	for (;;) {
		if (sigwaitinfo(&set, &si) < 0)
			continue;
		/* Once told to finish, only the stop signal itself ends the
		 * thread (a pthread_kill, SI_TKILL): until it has arrived the
		 * stopper may still be sending it, so the thread and its
		 * record must still be there.  Expiries still queued are
		 * dropped. */
		if (__atomic_load_n(&t->quit, __ATOMIC_ACQUIRE)) {
			if (si.si_code == SI_TKILL)
				break;
			continue;
		}
		if (si.si_code == SI_TIMER &&
		    si.si_timerid == __atomic_load_n(&t->kid,
						     __ATOMIC_ACQUIRE))
			t->fn(t->val);
	}
	free(t);
	return NULL;
}

/* Ask the thread to finish; it frees its record itself, once this signal
 * has reached it -- so the handle is read before `quit' is set, and the
 * record is not touched after. */
static void timer_thread_stop(struct timer_thread *t)
{
	pthread_t th = t->thread;

	__atomic_store_n(&t->quit, 1, __ATOMIC_RELEASE);
	pthread_kill(th, TIMER_THREAD_SIG);
}

static int timer_create_thread(clockid_t clockid, struct sigevent *sevp,
			       timer_t *timerid)
{
	struct timer_thread *t;
	struct sigevent ksev;
	sigset_t all, old;
	pthread_attr_t *attr;
	int rc, tid;
	long ret;

	if (!sevp->sigev_notify_function) {
		errno = EINVAL;
		return -1;
	}
	t = calloc(1, sizeof(*t));
	if (!t) {
		errno = EAGAIN;
		return -1;
	}
	t->kid = -1;
	t->fn = sevp->sigev_notify_function;
	t->val = sevp->sigev_value;

	/* The thread starts with every signal blocked, so none meant for the
	 * program lands on it before it has set itself up. */
	attr = (pthread_attr_t *)sevp->sigev_notify_attributes;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	rc = pthread_create(&t->thread, attr, timer_thread_main, t);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rc != 0) {
		free(t);
		errno = EAGAIN;
		return -1;
	}
	pthread_detach(t->thread);

	while ((tid = __atomic_load_n(&t->tid, __ATOMIC_ACQUIRE)) == 0)
		futex_wait(&t->tid, 0, NULL);

	memset(&ksev, 0, sizeof(ksev));
	ksev.sigev_notify = SIGEV_THREAD_ID;
	ksev.sigev_signo = TIMER_THREAD_SIG;
	ksev.sigev_value = sevp->sigev_value;
	ksev.sigev_notify_thread_id = tid;
	ret = syscall3(SYS_TIMER_CREATE, clockid, (long)&ksev, (long)timerid);
	if (ret < 0) {
		timer_thread_stop(t);
		errno = (int)(-ret);
		return -1;
	}
	__atomic_store_n(&t->kid, (int)*timerid, __ATOMIC_RELEASE);

	pthread_mutex_lock(&timer_threads_lock);
	t->next = timer_threads;
	timer_threads = t;
	pthread_mutex_unlock(&timer_threads_lock);
	return 0;
}

int timer_create(clockid_t clockid, struct sigevent *sevp, timer_t *timerid)
{
	if (!timerid) {
		errno = EINVAL;
		return -1;
	}
	if (sevp && sevp->sigev_notify == SIGEV_THREAD)
		return timer_create_thread(clockid, sevp, timerid);

	long ret =
		syscall3(SYS_TIMER_CREATE, clockid, (long)sevp, (long)timerid);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int timer_settime(timer_t timerid, int flags,
		  const struct itimerspec *new_value,
		  struct itimerspec *old_value)
{
	if (!new_value) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall4(SYS_TIMER_SETTIME, timerid, flags, (long)new_value,
			    (long)old_value);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int timer_gettime(timer_t timerid, struct itimerspec *curr_value)
{
	if (!curr_value) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall2(SYS_TIMER_GETTIME, timerid, (long)curr_value);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

int timer_getoverrun(timer_t timerid)
{
	long ret = syscall1(SYS_TIMER_GETOVERRUN, timerid);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return (int)ret;
}

int timer_delete(timer_t timerid)
{
	struct timer_thread **pp, *t = NULL;
	long ret = syscall1(SYS_TIMER_DELETE, timerid);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	/* A SIGEV_THREAD timer's thread goes with it.  Called from the
	 * notification function itself, the thread finishes once that
	 * returns. */
	pthread_mutex_lock(&timer_threads_lock);
	for (pp = &timer_threads; *pp; pp = &(*pp)->next) {
		if ((*pp)->kid == (int)timerid) {
			t = *pp;
			*pp = t->next;
			break;
		}
	}
	pthread_mutex_unlock(&timer_threads_lock);
	if (t)
		timer_thread_stop(t);
	return 0;
}

// ============================================================================
// Sleep functions
// ============================================================================

int pause(void)
{
	long ret = syscall0(SYS_PAUSE);
	// pause always returns -1 with errno = EINTR
	errno = (ret < 0) ? (int)(-ret) : EINTR;
	return -1;
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
	if (!req) {
		errno = EINVAL;
		return -1;
	}

	long ret = syscall2(SYS_NANOSLEEP, (long)req, (long)rem);
	if (ret < 0) {
		errno = (int)(-ret);
		return -1;
	}
	return 0;
}

/* Sleep for `seconds`, returning 0 if the full interval elapsed.  If a signal
 * interrupts the sleep, return the time REMAINING, rounded to whole seconds —
 * the caller uses that to decide whether to resume.  Interruption is a normal
 * outcome, not an error, so errno is left alone in that case.
 *
 * Deliberately does NOT retry: a sleep cut short by a signal must report that,
 * or a caller waiting on the signal can never observe it. */
unsigned int sleep(unsigned int seconds)
{
	struct timespec req, rem;
	req.tv_sec = (time_t)seconds;
	req.tv_nsec = 0;

	rem.tv_sec = 0;
	rem.tv_nsec = 0;
	if (nanosleep(&req, &rem) == 0)
		return 0; /* slept the whole interval */
	if (errno != EINTR)
		return seconds; /* nothing slept: all of it is left */
	/* Round the leftover to whole seconds, half up, so a caller looping on
	 * the result cannot spin forever on a sub-second remainder. */
	return (unsigned int)(rem.tv_sec + (rem.tv_nsec >= 500000000L ? 1 : 0));
}

/* Sleep for `usec` microseconds.  Returns 0 if the full interval elapsed, or -1
 * with errno set — errno == EINTR meaning a signal cut it short, in which case
 * NOTHING was necessarily slept.
 *
 * Returning 0 on EINTR (as this once did) is the dangerous shape: it reports
 * success to a caller that in fact did not sleep at all, so a pending signal
 * silently turns every usleep() in the process into a no-op.  Callers that must
 * sleep a full interval regardless of signals have to loop on nanosleep() with
 * the remainder themselves — that policy is theirs to choose, not ours. */
int usleep(unsigned int usec)
{
	struct timespec req;
	req.tv_sec = (time_t)(usec / 1000000u);
	req.tv_nsec = (long)(usec % 1000000u) * 1000L;

	return nanosleep(&req, NULL);
}

int clock_gettime(clockid_t clk_id, struct timespec *tp)
{
	vdso_clock_gettime_t v =
		(vdso_clock_gettime_t)__libc_vdso_sym(VDSO_CLOCK_GETTIME);
	long ret = v ? v(clk_id, tp) :
		       syscall2(SYS_CLOCK_GETTIME, (long)clk_id, (long)tp);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* The system clock keeps whole seconds and is set through settimeofday,
 * which also holds the privilege check. */
int clock_settime(clockid_t clk_id, const struct timespec *tp)
{
	struct timeval tv;

	if (clk_id != CLOCK_REALTIME) {
		errno = EINVAL;
		return -1;
	}
	if (!tp || tp->tv_nsec < 0 || tp->tv_nsec >= 1000000000L ||
	    tp->tv_sec < 0) {
		errno = EINVAL;
		return -1;
	}
	tv.tv_sec = tp->tv_sec;
	tv.tv_usec = tp->tv_nsec / 1000;
	return settimeofday(&tv, NULL);
}

/* CLOCK_PROCESS_CPUTIME_ID is the only process CPU clock clock_gettime()
 * can read, and it is always the caller's. */
int clock_getcpuclockid(pid_t pid, clockid_t *clock_id)
{
	if (pid != 0 && pid != getpid()) {
		int saved = errno;
		int r = (kill(pid, 0) == 0 || errno == EPERM) ? EPERM : ESRCH;
		errno = saved;
		return r;
	}
	*clock_id = CLOCK_PROCESS_CPUTIME_ID;
	return 0;
}

int clock_nanosleep(clockid_t clock_id, int flags, const struct timespec *req,
		    struct timespec *rem)
{
	long ret = syscall4(SYS_CLOCK_NANOSLEEP, (long)clock_id, (long)flags,
			    (long)req, (long)rem);
	/* POSIX: the error is the return value, errno is left alone. */
	return ret < 0 ? (int)-ret : 0;
}

int clock_getres(clockid_t clk_id, struct timespec *res)
{
	vdso_clock_getres_t v =
		(vdso_clock_getres_t)__libc_vdso_sym(VDSO_CLOCK_GETRES);
	long ret = v ? v(clk_id, res) :
		       syscall2(SYS_CLOCK_GETRES, (long)clk_id, (long)res);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return 0;
}

/* TIME_UTC is CLOCK_REALTIME, read through the vDSO like clock_gettime. */
int timespec_get(struct timespec *ts, int base)
{
	if (base != TIME_UTC || clock_gettime(CLOCK_REALTIME, ts) != 0)
		return 0;
	return base;
}

int timespec_getres(struct timespec *res, int base)
{
	struct timespec r;

	if (base != TIME_UTC || clock_getres(CLOCK_REALTIME, &r) != 0)
		return 0;
	if (res)
		*res = r;
	return base;
}

int sigwait(const sigset_t *set, int *sig)
{
	siginfo_t info;
	int r = sigwaitinfo(set, &info);
	if (r < 0)
		return errno;
	if (sig)
		*sig = r;
	return 0;
}
