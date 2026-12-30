/*
 * LikeOS POSIX Threads - Mutex Implementation
 *
 * Futex-based mutexes with support for:
 * - Normal mutexes (fast path via atomic CAS)
 * - Recursive mutexes (owner tracking + count)
 * - Error-checking mutexes (deadlock detection)
 * - Robust mutexes (automatic cleanup on owner death)
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <pthread.h>
#include <sched.h>
#include <errno.h>
#include "../syscalls/syscall.h"
#include "pthread_internal.h"


// ============================================================================
// MUTEX STATE ENCODING
// ============================================================================

// Mutex state values:
//   0 = unlocked
//   1 = locked, no waiters
//   2 = locked, waiters present (need to wake on unlock)
//
// A robust mutex keeps its owner's thread id in the word instead, with
// FUTEX_WAITERS beside it while threads may be asleep on it.  That is what the
// kernel looks for when a thread ends: in every robust mutex the thread still
// holds it replaces the id by FUTEX_OWNER_DIED and wakes one waiter.

#define MUTEX_UNLOCKED 0
#define MUTEX_LOCKED 1
#define MUTEX_CONTENDED 2

// Robust futex flags (must match kernel)
#define FUTEX_WAITERS 0x80000000u
#define FUTEX_OWNER_DIED 0x40000000u
#define FUTEX_TID_MASK 0x3FFFFFFFu

// What owner_tid holds in a robust mutex, whose owner is named by the word:
// 0 or the owner's id in the ordinary case, and otherwise that the data it
// protects was left by a dead owner and pthread_mutex_consistent() has not
// been called, or never will be.
#define OWNER_INCONSISTENT 0x7FFFFFFF
#define OWNER_NOTRECOVERABLE 0x7FFFFFFE

// ============================================================================
// INTERNAL HELPERS
// ============================================================================

// Atomic compare-and-swap
static inline int __atomic_cas(volatile int *ptr, int old_val, int new_val)
{
	return __sync_val_compare_and_swap(ptr, old_val, new_val);
}

// Atomic exchange
static inline int __atomic_xchg(volatile int *ptr, int new_val)
{
	return __sync_lock_test_and_set(ptr, new_val);
}

/* Does the mutex know its owner?  A normal one does not ask who locks and who
 * unlocks it, and an adaptive one is a normal one that spins. */
static inline int __knows_owner(const pthread_mutex_t *mutex)
{
	return mutex->type == PTHREAD_MUTEX_RECURSIVE ||
	       mutex->type == PTHREAD_MUTEX_ERRORCHECK;
}

/* How often an adaptive mutex looks again before it sleeps: a few hundred
 * nanoseconds, less than going to sleep and being woken costs. */
#define ADAPTIVE_SPINS 100

/* The lock word is taken: watch it for a moment.  Returns MUTEX_UNLOCKED with
 * the mutex locked, or what the word was at the end. */
static int __adaptive_spin(pthread_mutex_t *mutex)
{
	int old = MUTEX_LOCKED;

	for (int i = 0; i < ADAPTIVE_SPINS; i++) {
		__builtin_ia32_pause();
		old = __atomic_load_n(&mutex->state, __ATOMIC_RELAXED);
		/* Others sleep already: get in line behind them. */
		if (old == MUTEX_CONTENDED)
			return old;
		if (old == MUTEX_UNLOCKED) {
			old = __atomic_cas(&mutex->state, MUTEX_UNLOCKED,
					   MUTEX_LOCKED);
			if (old != MUTEX_LOCKED)
				return old;
		}
	}
	return old;
}

// Get current thread ID (cached in the TCB; see __pthread_tid)
static inline pid_t __gettid(void)
{
	return __pthread_tid();
}

// ============================================================================
// ROBUST MUTEXES
// ============================================================================

/* The kernel reads the list of a thread that has just ended, wherever it was:
 * what is stored here has to reach memory in the order written.  Only the
 * thread itself writes, so the compiler is all that could reorder it. */
#define robust_barrier() __asm__ volatile("" ::: "memory")

/* The calling thread's list of robust mutexes, made and announced to the
 * kernel the first time it is needed: most threads never lock one. */
static struct robust_list_head *robust_list(void)
{
	struct __pthread *tcb = __pthread_self();
	struct robust_list_head *head;

	if (!tcb)
		return NULL;
	head = &tcb->robust_list;
	if (!head->list.next) {
		/* From the list entry inside a mutex to its lock word. */
		head->futex_offset =
			(long)__builtin_offsetof(pthread_mutex_t, state) -
			(long)__builtin_offsetof(pthread_mutex_t, robust_node);
		head->list_op_pending = NULL;
		head->list.next = &head->list;
		robust_barrier();
		set_robust_list(head, sizeof(*head));
	}
	return head;
}

/* A mutex is named here for as long as the thread may hold it without its
 * being on the list, or the other way round: the kernel looks at both.  It is
 * also how a wake that a dying thread owed is made good. */
static void robust_pending(struct robust_list_head *head,
			   pthread_mutex_t *mutex)
{
	robust_barrier();
	if (head)
		head->list_op_pending = mutex ? &mutex->robust_node : NULL;
	robust_barrier();
}

static void robust_list_add(struct robust_list_head *head,
			    pthread_mutex_t *mutex)
{
	if (!head)
		return;
	mutex->robust_node.next = head->list.next;
	robust_barrier();
	head->list.next = &mutex->robust_node;
}

/* The caller owns the mutex, so it is on the list -- but perhaps under
 * another address, if it was locked through another mapping of the memory it
 * lives in.  Its link is the same memory then, and no two entries of a list
 * have the same link. */
static void robust_list_remove(struct robust_list_head *head,
			       pthread_mutex_t *mutex)
{
	struct robust_list *prev, *next = mutex->robust_node.next;

	if (!head)
		return;
	for (prev = &head->list; prev->next && prev->next != &head->list;
	     prev = prev->next)
		if (prev->next->next == next) {
			prev->next = next;
			break;
		}
	robust_barrier();
	mutex->robust_node.next = NULL;
}

/* Give the lock word up and wake one waiter if there may be any. */
static void robust_release(pthread_mutex_t *mutex)
{
	unsigned int old = (unsigned int)__atomic_exchange_n(
		&mutex->state, MUTEX_UNLOCKED, __ATOMIC_SEQ_CST);

	if (old & FUTEX_WAITERS)
		futex_wake_shared(&mutex->state, 1);
}

/* Lock a robust mutex; `abstime' NULL waits as long as it takes, `try' not at
 * all.
 *
 * The waits and wakes are shared ones whatever the mutex's own attribute
 * says, because the wake the kernel does for a dead owner is. */
static int robust_lock(pthread_mutex_t *mutex, const struct timespec *abstime,
		       int try)
{
	unsigned int tid = (unsigned int)__gettid();
	struct robust_list_head *head;
	unsigned int old, waiters = 0;
	int ret = 0;

	old = (unsigned int)__atomic_load_n(&mutex->state, __ATOMIC_RELAXED);
	if ((old & (FUTEX_TID_MASK | FUTEX_OWNER_DIED)) == tid) {
		if (mutex->type == PTHREAD_MUTEX_RECURSIVE) {
			mutex->count++;
			return 0;
		}
		if (mutex->type == PTHREAD_MUTEX_ERRORCHECK && !try)
			return EDEADLK;
	}

	head = robust_list();
	robust_pending(head, mutex);
	for (;;) {
		old = (unsigned int)__atomic_load_n(&mutex->state,
						    __ATOMIC_RELAXED);
		if (!(old & FUTEX_TID_MASK) || (old & FUTEX_OWNER_DIED)) {
			/* Free, or its owner is gone.  A thread that slept
			 * here cannot know whether others still do, so it
			 * keeps the mark for them. */
			if (__atomic_compare_exchange_n(
				    &mutex->state, (int *)&old,
				    (int)(tid | (old & FUTEX_WAITERS) | waiters),
				    0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
				break;
			continue;
		}
		if (try) {
			ret = EBUSY;
			goto out;
		}
		if (!(old & FUTEX_WAITERS)) {
			if (!__atomic_compare_exchange_n(
				    &mutex->state, (int *)&old,
				    (int)(old | FUTEX_WAITERS), 0,
				    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
				continue;
			old |= FUTEX_WAITERS;
		}
		waiters = FUTEX_WAITERS;
		if (__futex_wait_deadline(&mutex->state, (int)old, abstime,
					  CLOCK_REALTIME, 1) < 0 &&
		    (errno == ETIMEDOUT || errno == EINVAL)) {
			ret = errno;
			goto out;
		}
	}

	if (mutex->owner_tid == OWNER_NOTRECOVERABLE) {
		/* Never to be used again; whoever else waits learns it the
		 * same way. */
		robust_release(mutex);
		ret = ENOTRECOVERABLE;
		goto out;
	}
	if (old & FUTEX_OWNER_DIED) {
		mutex->owner_tid = OWNER_INCONSISTENT;
		ret = EOWNERDEAD;
	} else {
		mutex->owner_tid = (int)tid;
	}
	mutex->count = 1;
	robust_list_add(head, mutex);
out:
	robust_pending(head, NULL);
	return ret;
}

static int robust_unlock(pthread_mutex_t *mutex)
{
	unsigned int word = (unsigned int)__atomic_load_n(&mutex->state,
							  __ATOMIC_RELAXED);
	struct robust_list_head *head;

	if ((word & FUTEX_TID_MASK) != (unsigned int)__gettid())
		return EPERM;
	if (mutex->type == PTHREAD_MUTEX_RECURSIVE && --mutex->count > 0)
		return 0;

	head = robust_list();
	robust_pending(head, mutex);
	robust_list_remove(head, mutex);
	/* Unlocked without pthread_mutex_consistent(): nobody has vouched for
	 * the data, and nobody can any more. */
	mutex->owner_tid = mutex->owner_tid == OWNER_INCONSISTENT ?
				   OWNER_NOTRECOVERABLE :
				   0;
	mutex->count = 0;
	robust_release(mutex);
	robust_pending(head, NULL);
	return 0;
}

// ============================================================================
// MUTEX ATTRIBUTES
// ============================================================================

int pthread_mutexattr_init(pthread_mutexattr_t *attr)
{
	if (!attr)
		return EINVAL;

	attr->type = PTHREAD_MUTEX_DEFAULT;
	attr->robust = PTHREAD_MUTEX_STALLED;
	attr->pshared = PTHREAD_PROCESS_PRIVATE;
	attr->protocol = PTHREAD_PRIO_NONE;
	attr->prioceiling = 0;

	return 0;
}

int pthread_mutexattr_destroy(pthread_mutexattr_t *attr)
{
	if (!attr)
		return EINVAL;
	return 0;
}

int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type)
{
	if (!attr)
		return EINVAL;
	if (type != PTHREAD_MUTEX_NORMAL && type != PTHREAD_MUTEX_RECURSIVE &&
	    type != PTHREAD_MUTEX_ERRORCHECK &&
	    type != PTHREAD_MUTEX_ADAPTIVE_NP) {
		return EINVAL;
	}
	attr->type = type;
	return 0;
}

int pthread_mutexattr_gettype(const pthread_mutexattr_t *attr, int *type)
{
	if (!attr || !type)
		return EINVAL;
	*type = attr->type;
	return 0;
}

int pthread_mutexattr_setrobust(pthread_mutexattr_t *attr, int robust)
{
	if (!attr)
		return EINVAL;
	if (robust != PTHREAD_MUTEX_STALLED && robust != PTHREAD_MUTEX_ROBUST) {
		return EINVAL;
	}
	attr->robust = robust;
	return 0;
}

int pthread_mutexattr_getrobust(const pthread_mutexattr_t *attr, int *robust)
{
	if (!attr || !robust)
		return EINVAL;
	*robust = attr->robust;
	return 0;
}

int pthread_mutexattr_setpshared(pthread_mutexattr_t *attr, int pshared)
{
	if (!attr)
		return EINVAL;
	if (pshared != PTHREAD_PROCESS_PRIVATE &&
	    pshared != PTHREAD_PROCESS_SHARED) {
		return EINVAL;
	}
	attr->pshared = pshared;
	return 0;
}

int pthread_mutexattr_getpshared(const pthread_mutexattr_t *attr, int *pshared)
{
	if (!attr || !pshared)
		return EINVAL;
	*pshared = attr->pshared;
	return 0;
}

int pthread_mutexattr_setprotocol(pthread_mutexattr_t *attr, int protocol)
{
	if (!attr)
		return EINVAL;
	if (protocol != PTHREAD_PRIO_NONE && protocol != PTHREAD_PRIO_INHERIT &&
	    protocol != PTHREAD_PRIO_PROTECT) {
		return EINVAL;
	}
	attr->protocol = protocol;
	return 0;
}

int pthread_mutexattr_getprotocol(const pthread_mutexattr_t *attr,
				  int *protocol)
{
	if (!attr || !protocol)
		return EINVAL;
	*protocol = attr->protocol;
	return 0;
}

int pthread_mutexattr_setprioceiling(pthread_mutexattr_t *attr, int prioceiling)
{
	if (!attr)
		return EINVAL;
	attr->prioceiling = prioceiling;
	return 0;
}

int pthread_mutexattr_getprioceiling(const pthread_mutexattr_t *attr,
				     int *prioceiling)
{
	if (!attr || !prioceiling)
		return EINVAL;
	*prioceiling = attr->prioceiling;
	return 0;
}

// ============================================================================
// MUTEX OPERATIONS
// ============================================================================

int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr)
{
	if (!mutex)
		return EINVAL;

	mutex->state = MUTEX_UNLOCKED;
	mutex->owner_tid = 0;
	mutex->count = 0;
	mutex->robust_node.next = NULL;

	if (attr) {
		mutex->type = attr->type;
		mutex->robust = attr->robust;
		mutex->pshared = attr->pshared;
	} else {
		mutex->type = PTHREAD_MUTEX_DEFAULT;
		mutex->robust = PTHREAD_MUTEX_STALLED;
		mutex->pshared = PTHREAD_PROCESS_PRIVATE;
	}

	return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
	if (!mutex)
		return EINVAL;

	if (mutex->robust == PTHREAD_MUTEX_ROBUST) {
		unsigned int word = (unsigned int)mutex->state;

		/* One whose owner died is held by nobody. */
		if ((word & FUTEX_TID_MASK) && !(word & FUTEX_OWNER_DIED))
			return EBUSY;
		return 0;
	}

	// Check if mutex is locked
	if (mutex->state != MUTEX_UNLOCKED) {
		return EBUSY;
	}

	return 0;
}

int pthread_mutex_lock(pthread_mutex_t *mutex)
{
	if (!mutex)
		return EINVAL;
	if (__builtin_expect(mutex->robust == PTHREAD_MUTEX_ROBUST, 0))
		return robust_lock(mutex, NULL, 0);

	pid_t tid = __gettid();

	// Handle recursive and error-checking mutexes
	if (__knows_owner(mutex)) {
		// Check if we already own it
		if (mutex->owner_tid == tid) {
			if (mutex->type == PTHREAD_MUTEX_RECURSIVE) {
				mutex->count++;
				return 0;
			} else {
				// ERRORCHECK: deadlock
				return EDEADLK;
			}
		}
	}

	// Fast path: try to acquire unlocked mutex
	int old = __atomic_cas(&mutex->state, MUTEX_UNLOCKED, MUTEX_LOCKED);
	if (old == MUTEX_UNLOCKED) {
		// Got the lock
		mutex->owner_tid = tid;
		mutex->count = 1;

		return 0;
	}

	if (mutex->type == PTHREAD_MUTEX_ADAPTIVE_NP && old == MUTEX_LOCKED)
		old = __adaptive_spin(mutex);

	// Slow path: need to wait
	// First, mark mutex as contended
	if (old == MUTEX_LOCKED) {
		old = __atomic_xchg(&mutex->state, MUTEX_CONTENDED);
	}

	// Loop until we acquire the lock
	while (old != MUTEX_UNLOCKED) {
		// Wait on futex
		__pt_futex_wait(&mutex->state, MUTEX_CONTENDED,
				mutex->pshared);

		// Try to acquire, setting contended since others might be waiting
		old = __atomic_xchg(&mutex->state, MUTEX_CONTENDED);
	}

	// Got the lock
	mutex->owner_tid = tid;
	mutex->count = 1;

	return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *mutex)
{
	if (!mutex)
		return EINVAL;
	if (__builtin_expect(mutex->robust == PTHREAD_MUTEX_ROBUST, 0))
		return robust_lock(mutex, NULL, 1);

	pid_t tid = __gettid();

	// Handle recursive mutex
	if (mutex->type == PTHREAD_MUTEX_RECURSIVE && mutex->owner_tid == tid) {
		mutex->count++;
		return 0;
	}

	// Handle error-checking mutex (self-deadlock)
	if (mutex->type == PTHREAD_MUTEX_ERRORCHECK &&
	    mutex->owner_tid == tid) {
		return EBUSY; // POSIX says EBUSY for trylock on self-owned mutex
	}

	// Try to acquire
	int old = __atomic_cas(&mutex->state, MUTEX_UNLOCKED, MUTEX_LOCKED);
	if (old != MUTEX_UNLOCKED) {
		return EBUSY;
	}

	mutex->owner_tid = tid;
	mutex->count = 1;

	return 0;
}

int pthread_mutex_timedlock(pthread_mutex_t *mutex,
			    const struct timespec *abstime)
{
	if (!mutex)
		return EINVAL;
	if (!abstime)
		return pthread_mutex_lock(mutex);
	if (__builtin_expect(mutex->robust == PTHREAD_MUTEX_ROBUST, 0))
		return robust_lock(mutex, abstime, 0);

	pid_t tid = __gettid();

	// Handle recursive
	if (mutex->type == PTHREAD_MUTEX_RECURSIVE && mutex->owner_tid == tid) {
		mutex->count++;
		return 0;
	}

	// Handle error-checking
	if (mutex->type == PTHREAD_MUTEX_ERRORCHECK &&
	    mutex->owner_tid == tid) {
		return EDEADLK;
	}

	// Fast path
	int old = __atomic_cas(&mutex->state, MUTEX_UNLOCKED, MUTEX_LOCKED);
	if (old == MUTEX_UNLOCKED) {
		mutex->owner_tid = tid;
		mutex->count = 1;
		return 0;
	}

	// Slow path with timeout
	if (old == MUTEX_LOCKED) {
		old = __atomic_xchg(&mutex->state, MUTEX_CONTENDED);
	}

	while (old != MUTEX_UNLOCKED) {
		/* The deadline is absolute and the futex timeout is relative;
		 * __futex_wait_deadline converts, and recomputes the remaining
		 * time on each pass so a spurious wake shortens the wait
		 * rather than restarting it.  EINTR is not reported to the
		 * caller -- POSIX does not list it for this function -- so the
		 * loop simply re-tests the lock word. */
		int ret = __futex_wait_deadline(&mutex->state, MUTEX_CONTENDED,
						abstime, CLOCK_REALTIME,
						mutex->pshared);
		if (ret < 0 && errno == ETIMEDOUT) {
			return ETIMEDOUT;
		}

		old = __atomic_xchg(&mutex->state, MUTEX_CONTENDED);
	}

	mutex->owner_tid = tid;
	mutex->count = 1;

	return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
	if (!mutex)
		return EINVAL;
	if (__builtin_expect(mutex->robust == PTHREAD_MUTEX_ROBUST, 0))
		return robust_unlock(mutex);

	pid_t tid = __gettid();

	// Ownership check for error-checking and recursive mutexes
	if (__knows_owner(mutex)) {
		if (mutex->owner_tid != tid) {
			return EPERM;
		}
	}

	// Handle recursive unlock
	if (mutex->type == PTHREAD_MUTEX_RECURSIVE) {
		if (--mutex->count > 0) {
			return 0; // Still owned, not fully unlocked
		}
	}

	// Clear owner
	mutex->owner_tid = 0;
	mutex->count = 0;

	// Unlock and wake waiters if needed
	int old = __atomic_xchg(&mutex->state, MUTEX_UNLOCKED);
	if (old == MUTEX_CONTENDED) {
		// There are waiters, wake one
		__pt_futex_wake(&mutex->state, 1, mutex->pshared);
	}

	return 0;
}

int pthread_mutex_consistent(pthread_mutex_t *mutex)
{
	if (!mutex)
		return EINVAL;

	if (mutex->robust != PTHREAD_MUTEX_ROBUST) {
		return EINVAL;
	}

	// Caller must have acquired the mutex with EOWNERDEAD, and still hold it
	if (((unsigned int)mutex->state & FUTEX_TID_MASK) !=
		    (unsigned int)__gettid() ||
	    mutex->owner_tid != OWNER_INCONSISTENT)
		return EINVAL; // Not in inconsistent state

	// The word keeps the owner's id, and with it the waiters' mark
	mutex->owner_tid = __gettid();

	return 0;
}
