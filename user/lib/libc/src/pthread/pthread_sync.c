/*
 * LikeOS POSIX Threads - Synchronization Primitives
 *
 * Read-write locks, spinlocks, and barriers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <pthread.h>
#include <sched.h>
#include <errno.h>
#include "../syscalls/syscall.h"
#include "pthread_internal.h"


// ============================================================================
// READ-WRITE LOCKS
// ============================================================================

/*
 * RWLock state encoding:
 *   state > 0  : number of active readers
 *   state == 0 : unlocked
 *   state < 0  : write-locked
 *   RWLOCK_WAITERS is set in addition while a thread may be asleep on the
 *   state.
 *
 * The unlock that frees the lock takes the bit away together with the lock
 * and wakes the sleepers only if it was set: without waiters no lock and no
 * unlock enters the kernel.  It must not look at the lock afterwards; another
 * thread may already have destroyed it and given the memory back.
 *
 * Waiters are tracked separately and use futex for blocking.
 * We use a simple writer-preference policy to prevent writer starvation.
 */

#define RWLOCK_UNLOCKED 0
#define RWLOCK_WRITELOCKED ((int)0x80000000)
#define RWLOCK_WAITERS 0x40000000

// Atomic operations
static inline int __atomic_cas(volatile int *ptr, int old_val, int new_val)
{
	return __sync_val_compare_and_swap(ptr, old_val, new_val);
}

static inline int __atomic_add(volatile int *ptr, int val)
{
	return __sync_fetch_and_add(ptr, val);
}

static inline int __atomic_sub(volatile int *ptr, int val)
{
	return __sync_fetch_and_sub(ptr, val);
}

/* Announces a sleeper on the state, which was just read as *state.  False:
 * the state is a different one by now and has to be looked at again. */
static inline int rwlock_announce(pthread_rwlock_t *rwlock, int *state)
{
	int old = *state;

	*state = old | RWLOCK_WAITERS;
	return old == *state || __atomic_cas(&rwlock->state, old, *state) == old;
}

/* Wakes the readers which defer to a waiting writer, after the number of
 * those writers went down.  The lock is held here or still in use. */
static inline void rwlock_wake_readers(pthread_rwlock_t *rwlock)
{
	if (rwlock->waiters_readers)
		__pt_futex_wake(&rwlock->waiters_writers, 0x7FFFFFFF,
				rwlock->pshared);
}

// RWLock Attributes

int pthread_rwlockattr_init(pthread_rwlockattr_t *attr)
{
	if (!attr)
		return EINVAL;
	attr->pshared = PTHREAD_PROCESS_PRIVATE;
	return 0;
}

int pthread_rwlockattr_destroy(pthread_rwlockattr_t *attr)
{
	if (!attr)
		return EINVAL;
	return 0;
}

int pthread_rwlockattr_setpshared(pthread_rwlockattr_t *attr, int pshared)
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

int pthread_rwlockattr_getpshared(const pthread_rwlockattr_t *attr,
				  int *pshared)
{
	if (!attr || !pshared)
		return EINVAL;
	*pshared = attr->pshared;
	return 0;
}

// RWLock Operations

int pthread_rwlock_init(pthread_rwlock_t *rwlock,
			const pthread_rwlockattr_t *attr)
{
	if (!rwlock)
		return EINVAL;

	rwlock->state = RWLOCK_UNLOCKED;
	rwlock->waiters_readers = 0;
	rwlock->waiters_writers = 0;
	rwlock->writer_tid = 0;

	if (attr) {
		rwlock->pshared = attr->pshared;
	} else {
		rwlock->pshared = PTHREAD_PROCESS_PRIVATE;
	}

	return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	if (rwlock->state != RWLOCK_UNLOCKED) {
		return EBUSY;
	}

	return 0;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	while (1) {
		int state = rwlock->state;
		int writers = rwlock->waiters_writers;

		// Can acquire read lock if:
		// - Not write-locked
		// - No waiting writers (writer preference)
		if (state >= 0 && writers == 0) {
			if (__atomic_cas(&rwlock->state, state, state + 1) ==
			    state) {
				return 0;
			}
			continue; // CAS failed, retry
		}
		if (state < 0 && !rwlock_announce(rwlock, &state))
			continue;

		// Need to wait -- on the word the decision was actually made
		// on, which is not always the state.
		//
		// A futex only re-checks the address it is given, and that
		// check is the entire defence against sleeping on a condition
		// that stopped being true.  Waiting on the state while
		// deferring to a WAITING WRITER (state >= 0, writers != 0)
		// leaves that defence checking the wrong word: the writer can
		// take the lock and give it back before this thread reaches
		// futex_wait, which puts the state back to exactly the value
		// being waited for, so the check passes and the thread sleeps
		// on a FREE lock.  Only an unlock wakes it, and the unlock has
		// already happened -- with the other threads finished there is
		// no next one.  That is a permanent hang, and it is what the
		// rwlock exclusion test hit: every thread done but two, both
		// parked on an unheld lock.
		__atomic_add(&rwlock->waiters_readers, 1);

		if (state < 0)
			__pt_futex_wait(&rwlock->state, state, rwlock->pshared);
		else
			__pt_futex_wait(&rwlock->waiters_writers, writers,
					rwlock->pshared);

		__atomic_sub(&rwlock->waiters_readers, 1);
	}
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	int state = rwlock->state;

	// Can only acquire if not write-locked and no waiting writers
	if (state >= 0 && rwlock->waiters_writers == 0) {
		if (__atomic_cas(&rwlock->state, state, state + 1) == state) {
			return 0;
		}
	}

	return EBUSY;
}

int pthread_rwlock_timedrdlock(pthread_rwlock_t *rwlock,
			       const struct timespec *abstime)
{
	if (!rwlock)
		return EINVAL;
	if (!abstime)
		return pthread_rwlock_rdlock(rwlock);

	while (1) {
		int state = rwlock->state;
		int writers = rwlock->waiters_writers;

		if (state >= 0 && writers == 0) {
			if (__atomic_cas(&rwlock->state, state, state + 1) ==
			    state) {
				return 0;
			}
			continue;
		}
		if (state < 0 && !rwlock_announce(rwlock, &state))
			continue;

		__atomic_add(&rwlock->waiters_readers, 1);

		/* Same choice of word as pthread_rwlock_rdlock, and for the
		 * same reason -- a deadline only bounds the damage, it does
		 * not make waiting on the wrong one correct. */
		int ret;
		if (state < 0)
			ret = __futex_wait_deadline(&rwlock->state, state,
						    abstime, CLOCK_REALTIME,
						    rwlock->pshared);
		else
			ret = __futex_wait_deadline(&rwlock->waiters_writers,
						    writers, abstime,
						    CLOCK_REALTIME,
						    rwlock->pshared);

		__atomic_sub(&rwlock->waiters_readers, 1);

		if (ret < 0 && (errno == ETIMEDOUT || errno == EINVAL)) {
			return errno;
		}
	}
}

int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	if (pthread_rwlock_trywrlock(rwlock) == 0)
		return 0;

	pid_t tid = __pthread_tid();

	// Indicate we're waiting to write (gives us priority over new readers)
	__atomic_add(&rwlock->waiters_writers, 1);

	while (1) {
		int state = rwlock->state;

		// Can acquire write lock only if completely unlocked
		if (state == RWLOCK_UNLOCKED) {
			if (__atomic_cas(&rwlock->state, RWLOCK_UNLOCKED,
					 RWLOCK_WRITELOCKED) ==
			    RWLOCK_UNLOCKED) {
				rwlock->writer_tid = tid;
				__atomic_sub(&rwlock->waiters_writers, 1);
				/* Readers defer to a waiting writer by
				 * sleeping on this count, so it cannot change
				 * silently.  The wake is not wasted work: the
				 * lock is write-held at this point, so a woken
				 * reader goes straight back to sleep -- on the
				 * state, where the unlock will find it. */
				rwlock_wake_readers(rwlock);
				return 0;
			}
			continue;
		}

		// Wait
		if (!rwlock_announce(rwlock, &state))
			continue;
		__pt_futex_wait(&rwlock->state, state, rwlock->pshared);
	}
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	if (__atomic_cas(&rwlock->state, RWLOCK_UNLOCKED, RWLOCK_WRITELOCKED) ==
	    RWLOCK_UNLOCKED) {
		rwlock->writer_tid = __pthread_tid();
		return 0;
	}

	return EBUSY;
}

int pthread_rwlock_timedwrlock(pthread_rwlock_t *rwlock,
			       const struct timespec *abstime)
{
	if (!rwlock)
		return EINVAL;
	if (!abstime)
		return pthread_rwlock_wrlock(rwlock);
	if (pthread_rwlock_trywrlock(rwlock) == 0)
		return 0;

	pid_t tid = __pthread_tid();

	__atomic_add(&rwlock->waiters_writers, 1);

	while (1) {
		int state = rwlock->state;

		if (state == RWLOCK_UNLOCKED) {
			if (__atomic_cas(&rwlock->state, RWLOCK_UNLOCKED,
					 RWLOCK_WRITELOCKED) ==
			    RWLOCK_UNLOCKED) {
				rwlock->writer_tid = tid;
				__atomic_sub(&rwlock->waiters_writers, 1);
				/* Readers defer to a waiting writer by
				 * sleeping on this count, so it cannot change
				 * silently.  The wake is not wasted work: the
				 * lock is write-held at this point, so a woken
				 * reader goes straight back to sleep -- on the
				 * state, where the unlock will find it. */
				rwlock_wake_readers(rwlock);
				return 0;
			}
			continue;
		}

		if (!rwlock_announce(rwlock, &state))
			continue;
		int ret = __futex_wait_deadline(&rwlock->state, state, abstime,
						CLOCK_REALTIME,
						rwlock->pshared);

		if (ret < 0 && (errno == ETIMEDOUT || errno == EINVAL)) {
			int err = errno;

			__atomic_sub(&rwlock->waiters_writers, 1);
			/* Giving up is also a change to the count readers are
			 * deferring to -- and here it can be the LAST writer,
			 * leaving readers asleep with nothing to release. */
			rwlock_wake_readers(rwlock);
			return err;
		}
	}
}

int pthread_rwlock_unlock(pthread_rwlock_t *rwlock)
{
	if (!rwlock)
		return EINVAL;

	int pshared = rwlock->pshared;
	int state = rwlock->state;
	int left, seen;

	if (state < 0)
		rwlock->writer_tid = 0;

	while (1) {
		if (state == RWLOCK_UNLOCKED)
			return EPERM; // Not locked

		// The writer and the last reader free the lock, and the bit
		// goes with it; any other reader leaves it for the last one.
		if (state < 0 || (state & ~RWLOCK_WAITERS) == 1)
			left = RWLOCK_UNLOCKED;
		else
			left = state - 1;

		seen = __atomic_cas(&rwlock->state, state, left);
		if (seen == state)
			break;
		state = seen;
	}

	// Wake all waiters (both readers and writers can try to acquire)
	if (left == RWLOCK_UNLOCKED && (state & RWLOCK_WAITERS))
		__pt_futex_wake(&rwlock->state, 0x7FFFFFFF, pshared);

	return 0;
}

// ============================================================================
// SPINLOCKS
// ============================================================================

/*
 * Simple test-and-set spinlock with exponential backoff hint (pause).
 * State: 0 = unlocked, 1 = locked
 */

int pthread_spin_init(pthread_spinlock_t *lock, int pshared)
{
	if (!lock)
		return EINVAL;
	(void)pshared; // Spinlocks work the same either way
	*lock = 0;
	return 0;
}

int pthread_spin_destroy(pthread_spinlock_t *lock)
{
	if (!lock)
		return EINVAL;
	if (*lock != 0)
		return EBUSY;
	return 0;
}

int pthread_spin_lock(pthread_spinlock_t *lock)
{
	if (!lock)
		return EINVAL;

	while (__sync_lock_test_and_set(lock, 1)) {
		// Spin while locked
		while (*lock) {
			__asm__ volatile("pause" ::: "memory");
		}
	}

	return 0;
}

int pthread_spin_trylock(pthread_spinlock_t *lock)
{
	if (!lock)
		return EINVAL;

	if (__sync_lock_test_and_set(lock, 1) == 0) {
		return 0;
	}

	return EBUSY;
}

int pthread_spin_unlock(pthread_spinlock_t *lock)
{
	if (!lock)
		return EINVAL;

	__sync_lock_release(lock);
	return 0;
}

// ============================================================================
// BARRIERS
// ============================================================================

/*
 * Barrier implementation using a count and generation number.
 * 
 * Protocol:
 * - Each thread increments count
 * - When count reaches threshold:
 *   - Reset count to 0
 *   - Increment generation
 *   - Wake all waiters
 *   - Return PTHREAD_BARRIER_SERIAL_THREAD for one thread
 * - Other threads wait on generation to change
 */

int pthread_barrierattr_init(pthread_barrierattr_t *attr)
{
	if (!attr)
		return EINVAL;
	attr->pshared = PTHREAD_PROCESS_PRIVATE;
	return 0;
}

int pthread_barrierattr_destroy(pthread_barrierattr_t *attr)
{
	if (!attr)
		return EINVAL;
	return 0;
}

int pthread_barrierattr_setpshared(pthread_barrierattr_t *attr, int pshared)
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

int pthread_barrierattr_getpshared(const pthread_barrierattr_t *attr,
				   int *pshared)
{
	if (!attr || !pshared)
		return EINVAL;
	*pshared = attr->pshared;
	return 0;
}

int pthread_barrier_init(pthread_barrier_t *barrier,
			 const pthread_barrierattr_t *attr, unsigned int count)
{
	if (!barrier || count == 0)
		return EINVAL;

	barrier->count = 0;
	barrier->generation = 0;
	barrier->threshold = count;

	if (attr) {
		barrier->pshared = attr->pshared;
	} else {
		barrier->pshared = PTHREAD_PROCESS_PRIVATE;
	}

	return 0;
}

int pthread_barrier_destroy(pthread_barrier_t *barrier)
{
	if (!barrier)
		return EINVAL;

	// Check if there are waiting threads
	if (barrier->count != 0) {
		return EBUSY;
	}

	return 0;
}

int pthread_barrier_wait(pthread_barrier_t *barrier)
{
	if (!barrier)
		return EINVAL;

	unsigned int gen = barrier->generation;
	unsigned int new_count =
		(unsigned int)__atomic_add((volatile int *)&barrier->count, 1) + 1;

	if (new_count == barrier->threshold) {
		// We're the last thread - release all others
		barrier->count = 0;
		__sync_fetch_and_add(&barrier->generation, 1);

		// Wake all waiting threads
		__pt_futex_wake((volatile int *)&barrier->generation,
				0x7FFFFFFF, barrier->pshared);

		// This thread returns special value
		return PTHREAD_BARRIER_SERIAL_THREAD;
	}

	// Wait for generation to change
	while (barrier->generation == gen) {
		__pt_futex_wait((volatile int *)&barrier->generation, gen,
				barrier->pshared);
	}

	return 0;
}
