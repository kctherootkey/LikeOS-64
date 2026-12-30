/*
 * What the kernel does with the robust mutexes of a thread that ends: its own
 * code (cut out of kernel/ke/futex.c by host/test-robust-list.sh), with lists
 * and lock words made here and the memory and wake calls it makes recorded.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FUTEX_WAITERS 0x80000000u
#define FUTEX_OWNER_DIED (1 << 30)
#define FUTEX_TID_MASK 0x3FFFFFFF

struct robust_list {
	struct robust_list *next;
};
struct robust_list_head {
	struct robust_list *list;
	long futex_offset;
	struct robust_list *list_op_pending;
};
typedef struct {
	int id;
	struct robust_list_head *robust_list;
} task_t;

/* The word lies before the link, as in the C library's mutex. */
struct lock {
	volatile uint32_t word;
	uint32_t rest;
	struct robust_list node;
};

#define ME 77
#define OTHER 78
static struct lock l[4], *absent, *readonly;
static struct lock *woken[16];
static int wakes, access_open, bad, checks;
static bool relink;

static void smap_disable(void) { access_open++; }
static void smap_enable(void) { access_open--; }

static bool validate_user_ptr(uint64_t p, uint64_t len)
{
	return p >= 4096 && p + len < 0x800000000000ULL;
}
static bool mm_user_addr_mapped(uint64_t p, uint64_t len)
{
	return !absent || p + len <= (uint64_t)absent ||
	       p >= (uint64_t)(absent + 1);
}
static bool mm_user_write_ready(uint64_t p, uint64_t len)
{
	if (access_open)
		bad++; /* it may sleep */
	return mm_user_addr_mapped(p, len) &&
	       (!readonly || p != (uint64_t)&readonly->word);
}
static int futex_wake_for_task(uint64_t p, int n, task_t *t)
{
	struct lock *k = (struct lock *)p;

	if (access_open || n != 1 || t->id != ME || wakes == 16)
		bad++;
	woken[wakes++] = k;
	/* The next owner takes it at once and links it into its own list. */
	if (relink) {
		k->word = OTHER;
		k->node.next = (struct robust_list *)0x10;
	}
	return 1;
}

#include "robust_list_kernel.h"

static struct robust_list_head head;
static task_t me = { ME, &head };

/* A list of the first n locks, all words zero. */
static void make(int n)
{
	memset(l, 0, sizeof(l));
	wakes = 0;
	relink = false;
	absent = readonly = NULL;
	head.list = (struct robust_list *)&head;
	head.futex_offset = (long)offsetof(struct lock, word) -
			    (long)offsetof(struct lock, node);
	head.list_op_pending = NULL;
	for (int i = n - 1; i >= 0; i--) {
		l[i].node.next = head.list;
		head.list = &l[i].node;
	}
	me.robust_list = &head;
}

static void check(const char *name, bool ok)
{
	checks++;
	if (!ok || access_open) {
		bad++;
		printf("FAIL %s\n", name);
	}
}

/* A thread that marks itself as waiting while the owner ends: the mark is in
 * the word afterwards, and the wake done, or the attempt fails. */
#define ROUNDS 20000
static pthread_barrier_t gate;
static int lost;
static void *waiter(void *arg)
{
	(void)arg;
	for (int i = 0; i < ROUNDS; i++) {
		uint32_t old = ME;

		pthread_barrier_wait(&gate);
		bool marked = __atomic_compare_exchange_n(
			&l[0].word, &old, ME | FUTEX_WAITERS, false,
			__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		pthread_barrier_wait(&gate);
		if (!(l[0].word & FUTEX_OWNER_DIED) ||
		    marked != !!(l[0].word & FUTEX_WAITERS) ||
		    marked != (wakes == 1))
			lost++;
		pthread_barrier_wait(&gate);
	}
	return NULL;
}

int main(void)
{
	pthread_t t;

	make(3);
	l[0].word = ME;
	l[1].word = ME | FUTEX_WAITERS;
	l[2].word = OTHER | FUTEX_WAITERS;
	exit_robust_list(&me);
	check("held, nobody waits", l[0].word == FUTEX_OWNER_DIED);
	check("held, waited for", l[1].word == (FUTEX_OWNER_DIED | FUTEX_WAITERS));
	check("held by another thread", l[2].word == (OTHER | FUTEX_WAITERS));
	check("one wake", wakes == 1 && woken[0] == &l[1]);

	make(3);
	l[0].word = l[1].word = l[2].word = ME | FUTEX_WAITERS;
	relink = true;
	exit_robust_list(&me);
	check("the next owner's link is not followed",
	      wakes == 3 && woken[2] == &l[2]);

	make(1);
	l[0].word = l[3].word = ME | FUTEX_WAITERS;
	head.list_op_pending = &l[3].node;
	exit_robust_list(&me);
	check("taken but not yet on the list",
	      l[3].word == (FUTEX_OWNER_DIED | FUTEX_WAITERS) && wakes == 2);

	make(2);
	l[0].word = ME | FUTEX_WAITERS;
	l[1].word = ME;
	head.list_op_pending = &l[0].node;
	exit_robust_list(&me);
	check("pending and on the list: once",
	      wakes == 1 && l[0].word == (FUTEX_OWNER_DIED | FUTEX_WAITERS) &&
		      l[1].word == FUTEX_OWNER_DIED);

	make(0);
	head.list_op_pending = &l[3].node;
	exit_robust_list(&me);
	check("given up but the wake still owed",
	      wakes == 1 && woken[0] == &l[3] && l[3].word == 0);

	make(1);
	exit_robust_list(&me);
	check("free on the list: no wake", wakes == 0 && l[0].word == 0);

	make(3);
	l[0].word = l[1].word = l[2].word = ME;
	readonly = &l[0];
	exit_robust_list(&me);
	check("one that cannot be written is left",
	      l[0].word == ME && l[1].word == FUTEX_OWNER_DIED &&
		      l[2].word == FUTEX_OWNER_DIED);

	make(3);
	l[0].word = l[1].word = l[2].word = ME;
	absent = &l[1];
	exit_robust_list(&me);
	check("the walk ends at memory that is gone",
	      l[0].word == FUTEX_OWNER_DIED && l[1].word == ME);

	make(3);
	l[0].word = l[2].word = ME;
	l[2].node.next = &l[0].node;
	exit_robust_list(&me);
	check("a list that never ends", l[2].word == FUTEX_OWNER_DIED);

	make(0);
	head.list = (struct robust_list *)8;
	exit_robust_list(&me);
	head.list = NULL;
	exit_robust_list(&me);
	head.futex_offset = 1;
	head.list = &l[0].node;
	exit_robust_list(&me);
	check("nonsense", wakes == 0);

	pthread_barrier_init(&gate, NULL, 2);
	pthread_create(&t, NULL, waiter, NULL);
	for (int i = 0; i < ROUNDS; i++) {
		make(1);
		l[0].word = ME;
		pthread_barrier_wait(&gate);
		exit_robust_list(&me);
		pthread_barrier_wait(&gate);
		pthread_barrier_wait(&gate);
	}
	pthread_join(t, NULL);
	check("a waiter's mark is never lost", lost == 0);

	printf("robust list: %d checks, %d wrong\n", checks, bad);
	return bad != 0;
}
