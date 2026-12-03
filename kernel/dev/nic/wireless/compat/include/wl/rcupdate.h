/* LikeOS wireless compat layer -- read-copy-update (rcupdate.h,
 * rculist.h, rcu_sync semantics of synchronize_net).
 *
 * The RCU of this layer is the kernel's (kernel/ke/rcu.h): one RCU in the
 * system, so the drivers' grace periods and the network core's are the
 * same.  This header keeps the conventional names on top of it:
 *
 * Read side: rcu_read_lock() raises the CPU's preemption gate (one
 * increment of a per-CPU counter, no atomic instruction, no barrier).  A
 * reader is therefore never switched away from and must not sleep, as
 * with the conventional non-preemptible RCU.  Every other gated section
 * -- spin_lock*, local_bh_disable, interrupts off -- is a reader too.
 *
 * Grace period: synchronize_rcu() asks a kernel thread pinned to each
 * CPU (rcu_gp/N) to run and waits until every one of them has; call_rcu()
 * callbacks are batched and run in process context after a grace period;
 * rcu_barrier() waits until every callback queued before it has run.  See
 * kernel/ke/rcu.c.  The hash-list (hlist) forms live here: the kernel has
 * no hlist of its own.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_RCUPDATE_H
#define WL_RCUPDATE_H

#include <wl/types.h>
#include <wl/atomic.h>
#include <wl/list.h>
#include <wl/spinlock.h>
#include <kernel/ke/rcu.h>
#include <kernel/ke/rculist.h>

#define callback_head rcu_head

/* ---- read side (the kernel's rcu_read_lock/unlock) ---- */
#undef rcu_read_lock_bh
#undef rcu_read_unlock_bh
#undef rcu_read_lock_sched
#undef rcu_read_unlock_sched
#define rcu_read_lock_bh() local_bh_disable()
#define rcu_read_unlock_bh() local_bh_enable()
#define rcu_read_lock_sched() wl_gate_up()
#define rcu_read_unlock_sched() wl_gate_down()
#define rcu_read_lock_sched_notrace() wl_gate_up()
#define rcu_read_unlock_sched_notrace() wl_gate_down()
#define rcu_read_lock_bh_held() rcu_read_lock_held()
#define rcu_read_lock_sched_held() rcu_read_lock_held()
#define rcu_read_lock_any_held() rcu_read_lock_held()
#define rcu_is_watching() 1
#define RCU_LOCKDEP_WARN(c, s) do { (void)(c); } while (0)
#define rcu_lockdep_assert(c, s) do { (void)(c); } while (0)
#define rcu_sleep_check() do { } while (0)
DEFINE_LOCK_GUARD_0(rcu, rcu_read_lock(), rcu_read_unlock())

/* ---- pointers: single loads/stores of the conventional forms (the
 * kernel's are atomic builtins, which want scalar lvalues; these accept
 * every form the drivers use) ---- */
#undef rcu_dereference
#undef rcu_dereference_bh
#undef rcu_dereference_sched
#undef rcu_dereference_raw
#undef rcu_dereference_protected
#undef rcu_dereference_check
#undef rcu_access_pointer
#undef rcu_assign_pointer
#undef RCU_INIT_POINTER
#undef RCU_INITIALIZER
#undef rcu_replace_pointer
#define rcu_dereference_raw(p) READ_ONCE(p)
#define rcu_dereference_rtnl(p) READ_ONCE(p)
#define rcu_dereference(p) READ_ONCE(p)
#define rcu_dereference_bh(p) READ_ONCE(p)
#define rcu_dereference_sched(p) READ_ONCE(p)
/* The condition is type-checked, never evaluated (no lock checking here);
 * the names in it count as used, as conventionally. */
#define rcu_dereference_check(p, c) ((void)(0 && (c)), READ_ONCE(p))
#define rcu_dereference_bh_check(p, c) ((void)(0 && (c)), READ_ONCE(p))
#define rcu_dereference_sched_check(p, c) ((void)(0 && (c)), READ_ONCE(p))
#define rcu_dereference_protected(p, c) ((void)(0 && (c)), (p))
#define rcu_dereference_raw_check(p) READ_ONCE(p)
#define srcu_dereference(p, sp) READ_ONCE(p)
#define rcu_access_pointer(p) READ_ONCE(p)
#define rcu_assign_pointer(p, v)                                         \
	do {                                                             \
		__typeof__(p) __rcu_v = (v);                             \
		__atomic_store_n(&(p), __rcu_v, __ATOMIC_RELEASE);       \
	} while (0)
#define RCU_INIT_POINTER(p, v) WRITE_ONCE(p, v)
#define RCU_INITIALIZER(v) (v)
#define RCU_POINTER_INITIALIZER(p, v) .p = (v)
#define rcu_replace_pointer(rcu_ptr, ptr, c)                             \
	({                                                               \
		__typeof__(ptr) __tmp = (rcu_ptr);                       \
		(void)(0 && (c));                                        \
		rcu_assign_pointer((rcu_ptr), (ptr));                    \
		__tmp;                                                   \
	})
#define rcu_pointer_handoff(p) (p)
#define unrcu_pointer(p) (p)

/* ---- update side (kernel/ke/rcu.c) ---- */
#define synchronize_rcu_expedited() synchronize_rcu()
#define synchronize_sched() synchronize_rcu()
#define synchronize_rcu_bh() synchronize_rcu()
#define call_rcu_hurry(h, f) call_rcu(h, f)
#define call_rcu_bh(h, f) call_rcu(h, f)
#define call_rcu_sched(h, f) call_rcu(h, f)
/* kfree_rcu(ptr, field) frees after a grace period through the rcu_head
 * `field' (wl_kmalloc memory is the kernel heap's: the kernel's kfree
 * frees it in the callback's process context). */
#undef kfree_rcu
#define __wl_kfree_rcu2(ptr, rhf)                                        \
	do {                                                             \
		__typeof__(ptr) ___p = (ptr);                            \
		if (___p)                                                \
			kfree_rcu_offset(&___p->rhf,                     \
					 offsetof(__typeof__(*___p), rhf)); \
	} while (0)
/* The one-argument form has no rcu_head to use: it waits in place. */
#define __wl_kfree_rcu1(ptr)                                             \
	do {                                                             \
		void *___q = (void *)(ptr);                              \
		if (___q) {                                              \
			synchronize_rcu();                               \
			wl_kfree(___q);                                  \
		}                                                        \
	} while (0)
#define __wl_kfree_rcu_sel(_1, _2, NAME, ...) NAME
#define kfree_rcu(...)                                                   \
	__wl_kfree_rcu_sel(__VA_ARGS__, __wl_kfree_rcu2, __wl_kfree_rcu1)(__VA_ARGS__)
#define kvfree_rcu(...) kfree_rcu(__VA_ARGS__)
#define kfree_rcu_mightsleep(ptr) __wl_kfree_rcu1(ptr)
#define kvfree_rcu_mightsleep(ptr) __wl_kfree_rcu1(ptr)
#define rcu_barrier_bh() rcu_barrier()
#define rcu_barrier_sched() rcu_barrier()
#define destroy_rcu_head(h) do { (void)(h); } while (0)
#define init_rcu_head_on_stack(h) init_rcu_head(h)
#define destroy_rcu_head_on_stack(h) do { (void)(h); } while (0)

/* The kernel starts its RCU at boot (rcu_init); the compat layer's own
 * start (wl_late_init, the host tests) finds it running or starts it. */
#define wl_rcu_init() rcu_init()
/* Grace periods completed (statistics, tests). */
#define wl_rcu_gp_count() rcu_gp_count()

/* ---- RCU lists (the list_head forms are the kernel's,
 * kernel/ke/rculist.h) ---- */
#define list_tail_rcu(head) (*((struct list_head **)(&(head)->prev)))
static inline void list_del_init_rcu(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	WRITE_ONCE(entry->prev->next, entry->next);
	INIT_LIST_HEAD(entry);
}
static inline void list_splice_init_rcu(struct list_head *list,
					struct list_head *head,
					void (*sync)(void))
{
	struct list_head *first = list->next, *last = list->prev,
			 *at = head->next;

	if (list_empty(list))
		return;
	INIT_LIST_HEAD(list);
	sync();
	last->next = at;
	rcu_assign_pointer(list_next_rcu(head), first);
	first->prev = head;
	at->prev = last;
}
#define list_first_entry_rcu(ptr, type, member) list_entry_rcu((ptr)->next, type, member)
#define list_next_or_null_rcu(head, ptr, type, member)                   \
	({                                                               \
		struct list_head *__head = (head);                       \
		struct list_head *__ptr = (ptr);                         \
		struct list_head *__next = READ_ONCE(__ptr->next);       \
		likely(__next != __head) ? list_entry_rcu(__next, type, member) : NULL; \
	})
#define list_for_each_entry_srcu(pos, head, member, c)                   \
	list_for_each_entry_rcu(pos, head, member)
#define list_for_each_entry_lockless(pos, head, member)                  \
	list_for_each_entry_rcu(pos, head, member)
#define list_for_each_entry_from_rcu(pos, head, member)                  \
	for (; &(pos)->member != (head);                                 \
	     pos = list_entry_rcu(pos->member.next, typeof(*(pos)), member))

#define hlist_first_rcu(head) (*((struct hlist_node **)(&(head)->first)))
#define hlist_next_rcu(node) (*((struct hlist_node **)(&(node)->next)))
#define hlist_pprev_rcu(node) (*((struct hlist_node **)((node)->pprev)))
static inline void hlist_del_rcu(struct hlist_node *n)
{
	__hlist_del(n);
	WRITE_ONCE(n->pprev, LIST_POISON2);
}
static inline void hlist_del_init_rcu(struct hlist_node *n)
{
	if (!hlist_unhashed(n)) {
		__hlist_del(n);
		WRITE_ONCE(n->pprev, NULL);
	}
}
static inline void hlist_add_head_rcu(struct hlist_node *n,
				      struct hlist_head *h)
{
	struct hlist_node *first = h->first;

	n->next = first;
	WRITE_ONCE(n->pprev, &h->first);
	rcu_assign_pointer(hlist_first_rcu(h), n);
	if (first)
		WRITE_ONCE(first->pprev, &n->next);
}
static inline void hlist_add_tail_rcu(struct hlist_node *n,
				      struct hlist_head *h)
{
	struct hlist_node *i, *last = NULL;

	for (i = h->first; i; i = i->next)
		last = i;
	if (last) {
		n->next = last->next;
		WRITE_ONCE(n->pprev, &last->next);
		rcu_assign_pointer(hlist_next_rcu(last), n);
	} else {
		hlist_add_head_rcu(n, h);
	}
}
static inline void hlist_add_before_rcu(struct hlist_node *n,
					struct hlist_node *next)
{
	WRITE_ONCE(n->pprev, next->pprev);
	n->next = next;
	rcu_assign_pointer(hlist_pprev_rcu(n), n);
	WRITE_ONCE(next->pprev, &n->next);
}
static inline void hlist_add_behind_rcu(struct hlist_node *n,
					struct hlist_node *prev)
{
	n->next = prev->next;
	WRITE_ONCE(n->pprev, &prev->next);
	rcu_assign_pointer(hlist_next_rcu(prev), n);
	if (n->next)
		WRITE_ONCE(n->next->pprev, &n->next);
}
static inline void hlist_replace_rcu(struct hlist_node *old,
				     struct hlist_node *new)
{
	struct hlist_node *next = old->next;

	new->next = next;
	WRITE_ONCE(new->pprev, old->pprev);
	rcu_assign_pointer(*(struct hlist_node **)new->pprev, new);
	if (next)
		WRITE_ONCE(new->next->pprev, &new->next);
	WRITE_ONCE(old->pprev, LIST_POISON2);
}
#define hlist_for_each_entry_rcu(pos, head, member, ...)                 \
	for (pos = hlist_entry_safe(READ_ONCE(hlist_first_rcu(head)),    \
				    typeof(*(pos)), member);             \
	     pos;                                                        \
	     pos = hlist_entry_safe(READ_ONCE(hlist_next_rcu(&(pos)->member)), \
				    typeof(*(pos)), member))
#define hlist_for_each_entry_rcu_bh(pos, head, member)                   \
	hlist_for_each_entry_rcu(pos, head, member)
#define hlist_for_each_entry_srcu(pos, head, member, c)                  \
	hlist_for_each_entry_rcu(pos, head, member)
#define hlist_for_each_entry_continue_rcu(pos, member)                   \
	for (pos = hlist_entry_safe(READ_ONCE(hlist_next_rcu(&(pos)->member)), \
				    typeof(*(pos)), member);             \
	     pos;                                                        \
	     pos = hlist_entry_safe(READ_ONCE(hlist_next_rcu(&(pos)->member)), \
				    typeof(*(pos)), member))
#define hash_for_each_rcu(name, bkt, obj, member)                        \
	for ((bkt) = 0, obj = NULL; obj == NULL && (bkt) < HASH_SIZE(name); \
	     (bkt)++)                                                    \
		hlist_for_each_entry_rcu(obj, &name[bkt], member)
#define hash_for_each_possible_rcu(name, obj, member, key, ...)          \
	hlist_for_each_entry_rcu(obj, &name[hash_min(key, HASH_BITS(name))], member)
#define hash_add_rcu(ht, node, key)                                      \
	hlist_add_head_rcu(node, &ht[hash_min(key, HASH_BITS(ht))])
#define hash_del_rcu(node) hlist_del_init_rcu(node)

#endif /* WL_RCUPDATE_H */
