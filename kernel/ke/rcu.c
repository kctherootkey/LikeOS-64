// LikeOS kernel - read-copy-update (see kernel/ke/rcu.h)
//
// Grace periods.  One kernel thread per CPU, pinned to it ("rcu_gp/N"),
// sleeps until a grace period asks for it.  synchronize_rcu() numbers a
// new grace period, posts the number to every CPU's thread and waits until
// each has acknowledged it.  A thread can only run on its CPU when that
// CPU is in no read-side section (readers hold the CPU's preemption gate
// and do not sleep; interrupt handlers and holders of interrupts-off locks
// are readers too), and both the context switch and the hand-shake are
// full barriers.  So once every CPU acknowledged:
//   - every reader that was running when the grace period started has left
//     its section;
//   - every reader that starts later sees the stores that preceded the call
//     (the caller's update is ordered before the request by a full barrier,
//     the request before the acknowledging thread's switch-in, and that
//     before any later reader on the CPU).
// Concurrent callers share grace periods: a caller whose call began before
// a grace period started may return when that one completes.
//
// Callbacks (call_rcu, kfree_rcu) are pushed lock-free onto a pending list
// and run in batches by an ordered work item: take the whole list, wait
// for one grace period, run the batch in process context, oldest first.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/rcu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/waitq.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/workqueue.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h> // ENOMEM

/* The size of every other kernel thread's stack: the thread itself needs
 * little, but interrupts taken while it runs nest on it, with the block
 * softirq run at their exit. */
#define RCU_THREAD_STACK (16 * 1024)

struct rcu_cpu {
	struct wait_queue_head wait;
	volatile uint64_t req; // the grace period asked for
	volatile uint64_t done; // the one acknowledged
	task_t *task;
	void *stack;
	unsigned int cpu;
	int present; // this CPU number has a processor (and a thread)
} __attribute__((aligned(64)));

static struct rcu_cpu rcu_cpus[MAX_CPUS];
static unsigned int rcu_ncpus; // CPU numbers below this may be present
static volatile int rcu_ready;
static DEFINE_MUTEX(rcu_gp_mutex);
static DECLARE_WAIT_QUEUE_HEAD(rcu_gp_wait);
static volatile uint64_t rcu_gp_started; // grace periods begun
static volatile uint64_t rcu_gp_completed; // grace periods completed

// Callbacks.
static struct rcu_head *volatile rcu_pending;
static volatile uint64_t rcu_cb_queued, rcu_cb_done;
static DECLARE_WAIT_QUEUE_HEAD(rcu_barrier_wait);
static struct workqueue_struct *rcu_wq;
static struct work_struct rcu_cb_work;

/* Offsets below this in rcu_head.func are kfree_rcu entries: the object
 * starts that many bytes before the head. */
#define RCU_KFREE_LIMIT 4096

// ---- platform ----
//
// CPU numbers are not dense: an application processor that did not start
// leaves its number unused and the ones after it keep theirs (smp.c), so
// the number of CPUs online is not the highest number plus one.  A grace
// period waits for every number that has a processor behind it.
#ifdef RCU_HOST_HOOKS
/* Host harnesses: simulated CPUs (the size of their number space and which
 * numbers have one), their threads, and the quiescent point (passing
 * through the simulated CPU's gate). */
unsigned int rcu_host_ncpus(void);
int rcu_host_cpu_present(unsigned int cpu);
int rcu_host_start_thread(void (*fn)(void *), void *arg, unsigned int cpu);
void rcu_host_qs_point(unsigned int cpu);
static unsigned int rcu_platform_cpu_ids(void)
{
	return rcu_host_ncpus();
}
static int rcu_platform_cpu_present(unsigned int cpu)
{
	return rcu_host_cpu_present(cpu);
}
#else
static unsigned int rcu_platform_cpu_ids(void)
{
	return MAX_CPUS;
}
/* Called after the application processors were started: every CPU that
 * runs has its per-CPU area by then. */
static int rcu_platform_cpu_present(unsigned int cpu)
{
	return percpu_get(cpu) != NULL;
}
#endif

static void rcu_gp_thread(void *arg)
{
	struct rcu_cpu *c = arg;

	for (;;) {
		uint64_t r;

		wait_event(c->wait,
			   __atomic_load_n(&c->req, __ATOMIC_ACQUIRE) !=
				   __atomic_load_n(&c->done, __ATOMIC_RELAXED));
		r = __atomic_load_n(&c->req, __ATOMIC_ACQUIRE);
#ifdef RCU_HOST_HOOKS
		/* The host has no scheduler to make this a quiescent state:
		 * pass through the simulated CPU's gate instead. */
		rcu_host_qs_point(c->cpu);
#endif
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		__atomic_store_n(&c->done, r, __ATOMIC_RELEASE);
		wake_up(&rcu_gp_wait);
	}
}

static int rcu_all_done(uint64_t seq)
{
	for (unsigned int i = 0; i < rcu_ncpus; i++)
		if (rcu_cpus[i].present &&
		    __atomic_load_n(&rcu_cpus[i].done, __ATOMIC_ACQUIRE) < seq)
			return 0;
	return 1;
}

static void rcu_cb_work_fn(struct work_struct *w);

int rcu_init(void)
{
	unsigned int n;

	if (__atomic_load_n(&rcu_ready, __ATOMIC_ACQUIRE))
		return 0;
	n = rcu_platform_cpu_ids();
	if (n > MAX_CPUS)
		n = MAX_CPUS;
	rcu_wq = alloc_workqueue("rcu", WQ_ORDERED, 1);
	if (!rcu_wq)
		return -ENOMEM;
	INIT_WORK(&rcu_cb_work, rcu_cb_work_fn);
	for (unsigned int i = 0; i < n; i++) {
		struct rcu_cpu *c = &rcu_cpus[i];

		if (!rcu_platform_cpu_present(i))
			continue;
		wq_head_init(&c->wait, "rcu_gp");
		c->cpu = i;
		c->req = 0;
		c->done = 0;
#ifdef RCU_HOST_HOOKS
		if (rcu_host_start_thread(rcu_gp_thread, c, i))
			return -ENOMEM;
#else
		c->stack = mm_alloc_guarded_kstack(RCU_THREAD_STACK);
		if (!c->stack)
			return -ENOMEM;
		c->task = sched_add_task_on_cpu(rcu_gp_thread, c, c->stack,
						RCU_THREAD_STACK, i);
		if (!c->task) {
			mm_free_guarded_kstack(c->stack, RCU_THREAD_STACK);
			c->stack = NULL;
			return -ENOMEM;
		}
		ksnprintf(c->task->comm, sizeof(c->task->comm), "rcu_gp/%u", i);
#endif
		/* Count the CPU only once its thread exists: a grace period
		 * waits for exactly the threads that run. */
		c->present = 1;
		rcu_ncpus = i + 1;
	}
	__atomic_store_n(&rcu_ready, 1, __ATOMIC_RELEASE);
	/* Callbacks queued before the threads existed. */
	if (__atomic_load_n(&rcu_pending, __ATOMIC_ACQUIRE))
		queue_work(rcu_wq, &rcu_cb_work);
	return 0;
}

void synchronize_rcu(void)
{
	uint64_t snap, seq;

	might_sleep();
	if (!__atomic_load_n(&rcu_ready, __ATOMIC_ACQUIRE))
		return; // early boot: one CPU, nobody reads
	/* The caller's updates before anything that follows. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	snap = __atomic_load_n(&rcu_gp_started, __ATOMIC_ACQUIRE);
	mutex_lock(&rcu_gp_mutex);
	/* A grace period that began after this call and has completed
	 * covers it. */
	if (__atomic_load_n(&rcu_gp_completed, __ATOMIC_ACQUIRE) > snap) {
		mutex_unlock(&rcu_gp_mutex);
		return;
	}
	seq = __atomic_add_fetch(&rcu_gp_started, 1, __ATOMIC_SEQ_CST);
	for (unsigned int i = 0; i < rcu_ncpus; i++) {
		if (!rcu_cpus[i].present)
			continue;
		__atomic_store_n(&rcu_cpus[i].req, seq, __ATOMIC_RELEASE);
		wake_up(&rcu_cpus[i].wait);
	}
	wait_event(rcu_gp_wait, rcu_all_done(seq));
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	__atomic_store_n(&rcu_gp_completed, seq, __ATOMIC_RELEASE);
	mutex_unlock(&rcu_gp_mutex);
}

unsigned long rcu_gp_count(void)
{
	return (unsigned long)__atomic_load_n(&rcu_gp_completed,
					      __ATOMIC_ACQUIRE);
}

unsigned long get_state_synchronize_rcu(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return (unsigned long)__atomic_load_n(&rcu_gp_started,
					      __ATOMIC_ACQUIRE);
}

int poll_state_synchronize_rcu(unsigned long cookie)
{
	return __atomic_load_n(&rcu_gp_completed, __ATOMIC_ACQUIRE) > cookie;
}

void cond_synchronize_rcu(unsigned long cookie)
{
	if (!poll_state_synchronize_rcu(cookie))
		synchronize_rcu();
}

// ---- callbacks ----

static void rcu_cb_work_fn(struct work_struct *w)
{
	(void)w;
	for (;;) {
		struct rcu_head *list = __atomic_exchange_n(&rcu_pending, NULL,
							    __ATOMIC_ACQUIRE);
		struct rcu_head *rev = NULL;
		uint64_t n = 0;

		if (!list)
			break;
		synchronize_rcu();
		/* Oldest first: the list was pushed newest at the front. */
		while (list) {
			struct rcu_head *next = list->next;

			list->next = rev;
			rev = list;
			list = next;
		}
		while (rev) {
			struct rcu_head *next = rev->next;
			unsigned long f = (unsigned long)rev->func;

			if (f < RCU_KFREE_LIMIT)
				kfree((uint8_t *)rev - f); // kfree_rcu
			else
				rev->func(rev);
			rev = next;
			n++;
		}
		__atomic_fetch_add(&rcu_cb_done, n, __ATOMIC_RELEASE);
		wake_up(&rcu_barrier_wait);
	}
}

static void rcu_enqueue(struct rcu_head *head)
{
	struct rcu_head *old = __atomic_load_n(&rcu_pending, __ATOMIC_RELAXED);

	__atomic_fetch_add(&rcu_cb_queued, 1, __ATOMIC_RELAXED);
	do {
		head->next = old;
	} while (!__atomic_compare_exchange_n(&rcu_pending, &old, head, 0,
					      __ATOMIC_RELEASE,
					      __ATOMIC_RELAXED));
	if (__atomic_load_n(&rcu_ready, __ATOMIC_ACQUIRE))
		queue_work(rcu_wq, &rcu_cb_work);
}

void call_rcu(struct rcu_head *head, rcu_callback_t func)
{
	if (WARN_ON_ONCE(!head || (unsigned long)func < RCU_KFREE_LIMIT))
		return;
	head->func = func;
	rcu_enqueue(head);
}

void kfree_rcu_offset(struct rcu_head *head, size_t offset)
{
	if (WARN_ON_ONCE(!head || offset >= RCU_KFREE_LIMIT))
		return; // leak rather than misinterpret
	head->func = (rcu_callback_t)(unsigned long)offset;
	rcu_enqueue(head);
}

void rcu_barrier(void)
{
	uint64_t target;

	might_sleep();
	target = __atomic_load_n(&rcu_cb_queued, __ATOMIC_ACQUIRE);
	if (!__atomic_load_n(&rcu_ready, __ATOMIC_ACQUIRE))
		return;
	queue_work(rcu_wq, &rcu_cb_work);
	wait_event(rcu_barrier_wait,
		   __atomic_load_n(&rcu_cb_done, __ATOMIC_ACQUIRE) >= target);
}
