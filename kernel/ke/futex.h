// LikeOS Futex (Fast Userspace Mutex) Subsystem
// ============================================================================
// Hash-bucket implementation for scalable futex operations
// ============================================================================
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_FUTEX_H_
#define _KERNEL_FUTEX_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h>

// Number of hash buckets for futex wait queues
#define FUTEX_HASH_BUCKETS 256

// Futex operation codes (the conventional numbering)
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_FD 2 // Deprecated
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAKE_OP 5
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10

// Futex flags
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256

/* The bitset a plain wait/wake carries: matches everything. */
#define FUTEX_BITSET_MATCH_ANY 0xFFFFFFFFu

/* FUTEX_WAKE_OP: val3 encodes  op(4) | cmp(4) | oparg(12) | cmparg(12). */
#define FUTEX_OP_SET 0
#define FUTEX_OP_ADD 1
#define FUTEX_OP_OR 2
#define FUTEX_OP_ANDN 3
#define FUTEX_OP_XOR 4
#define FUTEX_OP_OPARG_SHIFT 8
#define FUTEX_OP_CMP_EQ 0
#define FUTEX_OP_CMP_NE 1
#define FUTEX_OP_CMP_LT 2
#define FUTEX_OP_CMP_LE 3
#define FUTEX_OP_CMP_GT 4
#define FUTEX_OP_CMP_GE 5

// The word of a robust mutex: the owner's thread id, "threads may be asleep on
// it" and "its owner died holding it"
#define FUTEX_WAITERS 0x80000000u
#define FUTEX_OWNER_DIED (1 << 30)
#define FUTEX_TID_MASK 0x3FFFFFFF

// ============================================================================
// FUTEX API
// ============================================================================

// Initialize the futex hash table (called once during kernel init)
void futex_init(void);

// `shared' (the syscall's op without FUTEX_PRIVATE_FLAG) keys the word by
// the page frame it lives in, so a waiter and a waker in different
// processes mapping the same memory meet; a private futex is keyed by the
// process and the virtual address.

// Futex wait: block until futex value changes or timeout
// Returns: 0 on success, -EAGAIN if value changed, -ETIMEDOUT on timeout
int futex_wait(uint64_t uaddr, uint32_t expected_val, uint64_t timeout_ns,
	       bool shared);

// Futex wake: wake up to nr_wake waiters
// Returns: number of waiters woken
int futex_wake(uint64_t uaddr, int nr_wake, bool shared);

// Bitset variants: the sleeper carries `bitset', a wake names the bits it
// addresses, and only intersecting pairs meet.  A zero bitset is -EINVAL.
int futex_wait_bitset(uint64_t uaddr, uint32_t expected_val,
		      uint64_t timeout_ns, uint32_t bitset, bool shared);
int futex_wake_bitset(uint64_t uaddr, int nr_wake, uint32_t bitset,
		      bool shared);

// Like futex_wake but uses a specific task's PML4 for key computation.
// Use when performing futex operations on behalf of a task that may differ
// from sched_current() (e.g. cross-CPU SIGKILL in sched_mark_task_exited).
// Keys the word as shared: the thread-exit and robust-list wakes.
int futex_wake_for_task(uint64_t uaddr, int nr_wake, task_t *on_behalf_of);

// Futex requeue: wake some waiters and move others to a different futex
// Returns: total number of waiters processed (woken + requeued)
int futex_requeue(uint64_t uaddr, uint64_t uaddr2, int nr_wake, int nr_requeue,
		  bool shared);

// ============================================================================
// ROBUST FUTEX SUPPORT
// ============================================================================

// Robust futex list structures (the conventional ABI)
struct robust_list {
	struct robust_list *next;
};

struct robust_list_head {
	struct robust_list *list;
	long futex_offset;
	struct robust_list *list_op_pending;
};

// Process robust futex list on thread exit
// Marks owned futexes as FUTEX_OWNER_DIED and wakes waiters
void exit_robust_list(task_t *task);

// Remove all futex waiter entries belonging to a dying task.
// Must be called before the task is freed, to prevent stale entries
// in the futex hash table from consuming wake slots.
void futex_cleanup_task(task_t *task);

#endif // _KERNEL_FUTEX_H_
