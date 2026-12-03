// LikeOS kernel - lists walked under RCU (kernel/ke/rcu.h)
//
// The circular lists of kernel/ke/list.h, changed by writers under their
// own lock and walked by readers inside rcu_read_lock() with no lock:
//   * list_add_rcu / list_add_tail_rcu publish a new entry: its links are
//     set before it becomes reachable (release store), so a reader either
//     does not see it or sees it whole;
//   * list_del_rcu unlinks an entry and leaves its ->next alone: a reader
//     standing on it walks on to the rest of the list.  The entry may be
//     freed (or reused) only after a grace period (synchronize_rcu,
//     call_rcu, kfree_rcu);
//   * list_replace_rcu swaps an entry for a new one in place;
//   * list_for_each_entry_rcu walks under rcu_read_lock() (or in any other
//     read-side section: interrupts off, a spinlock held), and may also be
//     used by the writer with its lock held.
// Writers serialise among themselves (their lock); nothing here orders
// two writers.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_RCULIST_H
#define KERNEL_KE_RCULIST_H

#include <kernel/ke/list.h>
#include <kernel/ke/rcu.h>

/* What a removed entry's ->prev points at (never followed by a
 * reader; a writer that uses it is caught). */
#define RCULIST_PREV_POISON ((struct list_head *)0xdead000000000122UL)

#define list_next_rcu(list) (*((struct list_head **)(&(list)->next)))

static inline void __list_add_rcu(struct list_head *entry,
				  struct list_head *prev,
				  struct list_head *next)
{
	entry->next = next;
	entry->prev = prev;
	rcu_assign_pointer(list_next_rcu(prev), entry);
	next->prev = entry;
}

// Insert after `head' (a stack).
static inline void list_add_rcu(struct list_head *entry,
				struct list_head *head)
{
	__list_add_rcu(entry, head, head->next);
}

// Insert before `head' (a queue).
static inline void list_add_tail_rcu(struct list_head *entry,
				     struct list_head *head)
{
	__list_add_rcu(entry, head->prev, head);
}

// Unlink; ->next stays valid for a reader standing on the entry.
static inline void list_del_rcu(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	__atomic_store_n(&entry->prev->next, entry->next, __ATOMIC_RELAXED);
	entry->prev = RCULIST_PREV_POISON;
}

// Put `entry' in the place of `old' (which keeps its ->next for readers).
static inline void list_replace_rcu(struct list_head *old,
				    struct list_head *entry)
{
	entry->next = old->next;
	entry->prev = old->prev;
	rcu_assign_pointer(list_next_rcu(entry->prev), entry);
	entry->next->prev = entry;
	old->prev = RCULIST_PREV_POISON;
}

#define list_entry_rcu(ptr, type, member) \
	container_of(__atomic_load_n(&(ptr), __ATOMIC_CONSUME), type, member)

// The first entry, or NULL for an empty list.
#define list_first_or_null_rcu(ptr, type, member)                         \
	({                                                                \
		struct list_head *__lfr_head = (ptr);                     \
		struct list_head *__lfr_next =                            \
			__atomic_load_n(&__lfr_head->next, __ATOMIC_CONSUME); \
		__lfr_head != __lfr_next ?                                \
			container_of(__lfr_next, type, member) : NULL;    \
	})

/* Walk the entries; extra arguments (a lockdep condition elsewhere) are
 * accepted and ignored. */
#define list_for_each_entry_rcu(pos, head, member, ...)                   \
	for (pos = list_entry_rcu((head)->next, __typeof__(*(pos)), member); \
	     &(pos)->member != (head);                                    \
	     pos = list_entry_rcu((pos)->member.next, __typeof__(*(pos)), \
				  member))

#define list_for_each_entry_continue_rcu(pos, head, member)               \
	for (pos = list_entry_rcu((pos)->member.next, __typeof__(*(pos)), \
				  member);                                \
	     &(pos)->member != (head);                                    \
	     pos = list_entry_rcu((pos)->member.next, __typeof__(*(pos)), \
				  member))

#endif // KERNEL_KE_RCULIST_H
