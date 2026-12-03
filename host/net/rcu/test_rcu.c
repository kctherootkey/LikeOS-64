/* Host test of the kernel's read-copy-update (kernel/ke/rcu.c) with real
 * threads on simulated CPUs (host/net/rcu/prelude.h), under ASan/UBSan:
 *
 *   gp_readers        readers on every CPU read a published object
 *                     while a writer replaces it, waits for a grace
 *                     period, poisons and frees the old one -- no reader
 *                     ever sees the poison (or freed memory); the CPU
 *                     numbers have a hole (a processor that did not
 *                     start), so the last reader's CPU is numbered above
 *                     the count of CPUs online;
 *   callbacks_order   call_rcu / kfree_rcu callbacks run after a grace
 *                     period, oldest first, from any context (interrupts
 *                     off too); rcu_barrier waits for all of them;
 *   list_stress       the packet socket list's pattern: readers walk an
 *                     RCU list "delivering" to every running entry while
 *                     writers add entries (list_add_rcu) and remove them
 *                     (list_del_rcu, then synchronize_rcu + free, or
 *                     kfree_rcu) under a spinlock;
 *   poll_state        get_state / poll_state / cond_synchronize_rcu.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/ke/rcu.h>
#include <kernel/ke/rculist.h>
#include <kernel/ke/workqueue.h>

/* ---- simulated CPUs (prelude.h) ---- */
static __thread int t_sim_cpu = -1;
__thread int t_gate_depth;
__thread int t_gate_cpu;
static volatile int g_next_cpu;
static volatile int g_gate[RCU_HOST_CPUS];

/* The n-th CPU that exists (the numbers skip RCU_HOST_HOLE). */
static int sim_cpu_nth(int n)
{
	int cpu = n % RCU_HOST_ONLINE;

	return cpu >= RCU_HOST_HOLE ? cpu + 1 : cpu;
}

int h_sim_cpu(void)
{
	if (t_sim_cpu < 0)
		t_sim_cpu = sim_cpu_nth(
			__atomic_fetch_add(&g_next_cpu, 1, __ATOMIC_RELAXED));
	return t_sim_cpu;
}

void h_set_sim_cpu(int cpu)
{
	if (t_gate_depth)
		test_bug("CPU change with the gate up", __FILE__, __LINE__,
			 __func__);
	cpu %= RCU_HOST_CPUS;
	if (cpu == RCU_HOST_HOLE)
		test_bug("thread placed on the missing CPU", __FILE__, __LINE__,
			 __func__);
	t_sim_cpu = cpu;
}

void h_cpu_gate_lock(int cpu)
{
	unsigned long spins = 0;

	while (__atomic_exchange_n(&g_gate[cpu], 1, __ATOMIC_ACQUIRE)) {
		if (++spins > 400000000ul)
			test_bug("CPU gate stuck", __FILE__, __LINE__, __func__);
		h_yield();
	}
}

void h_cpu_gate_unlock(int cpu)
{
	__atomic_store_n(&g_gate[cpu], 0, __ATOMIC_RELEASE);
}

struct cpu_tramp {
	task_entry_t entry;
	void *arg;
	uint32_t cpu;
};

static void cpu_trampoline(void *p)
{
	struct cpu_tramp t = *(struct cpu_tramp *)p;

	kfree(p);
	h_set_sim_cpu((int)t.cpu);
	t.entry(t.arg);
}

task_t *sched_add_task_on_cpu(task_entry_t entry, void *arg, void *stack,
			      size_t size, uint32_t cpu)
{
	struct cpu_tramp *t = kalloc(sizeof(*t));

	(void)stack;
	(void)size;
	if (!t)
		return NULL;
	t->entry = entry;
	t->arg = arg;
	t->cpu = cpu;
	return sched_add_task(cpu_trampoline, t, NULL, 0);
}

/* the platform hooks of kernel/ke/rcu.c */
unsigned int rcu_host_ncpus(void)
{
	return RCU_HOST_CPUS;
}

int rcu_host_cpu_present(unsigned int cpu)
{
	return cpu < RCU_HOST_CPUS && cpu != RCU_HOST_HOLE;
}

int rcu_host_start_thread(void (*fn)(void *), void *arg, unsigned int cpu)
{
	return sched_add_task_on_cpu(fn, arg, NULL, 0, cpu) ? 0 : -1;
}

void rcu_host_qs_point(unsigned int cpu)
{
	h_cpu_gate_lock((int)cpu);
	h_cpu_gate_unlock((int)cpu);
}

/* ---- the tests ---- */
#define MAGIC 0x52435530u
#define DEAD 0xDEADDEADu

static volatile int g_stop, g_running;

static void wait_running(int n)
{
	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) < n)
		h_yield();
}

static void stop_and_wait(void)
{
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) > 0)
		h_yield();
	g_stop = 0;
}

/* gp_readers */
struct obj {
	volatile uint32_t magic;
	uint32_t gen;
	uint32_t data[16];
	struct rcu_head rcu;
};
static struct obj *g_obj;
static volatile unsigned long g_reads;

static void reader(void *arg)
{
	h_set_sim_cpu((int)(unsigned long)arg);
	__atomic_fetch_add(&g_running, 1, __ATOMIC_ACQ_REL);
	while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
		struct obj *o;
		uint32_t sum = 0;

		rcu_read_lock();
		o = rcu_dereference(g_obj);
		if (o) {
			T_ASSERT(o->magic == MAGIC);
			for (int i = 0; i < 16; i++)
				sum += o->data[i];
			T_ASSERT(sum == o->gen * 16);
			T_ASSERT(o->magic == MAGIC);
		}
		rcu_read_unlock();
		__atomic_fetch_add(&g_reads, 1, __ATOMIC_RELAXED);
		if ((g_reads & 63) == 0)
			h_yield();
	}
	__atomic_fetch_sub(&g_running, 1, __ATOMIC_ACQ_REL);
}

static struct obj *obj_new(uint32_t gen)
{
	struct obj *o = kalloc(sizeof(*o));

	T_ASSERT(o);
	o->gen = gen;
	for (int i = 0; i < 16; i++)
		o->data[i] = gen;
	o->magic = MAGIC;
	return o;
}

static void obj_poison_free(struct obj *o)
{
	o->magic = DEAD;
	for (int i = 0; i < 16; i++)
		o->data[i] = 0xFFFFFFFFu;
	kfree(o);
}

static void t_gp_readers(void)
{
	unsigned long gp0 = rcu_gp_count();

	rcu_assign_pointer(g_obj, obj_new(0));
	/* One reader on every CPU, the last one numbered above the count of
	 * CPUs online (the hole below it). */
	for (int i = 0; i < RCU_HOST_ONLINE; i++)
		sched_add_task(reader, (void *)(unsigned long)sim_cpu_nth(i),
			       NULL, 0);
	wait_running(RCU_HOST_ONLINE);
	for (uint32_t i = 1; i <= 400; i++) {
		struct obj *old = rcu_replace_pointer(g_obj, obj_new(i), 1);

		synchronize_rcu();
		obj_poison_free(old);
	}
	stop_and_wait();
	T_ASSERT(rcu_gp_count() > gp0);
	T_ASSERT(g_reads > 1000);
	obj_poison_free(rcu_replace_pointer(g_obj, NULL, 1));
}

/* callbacks_order */
struct cbe {
	struct rcu_head rcu;
	uint32_t seq;
};
static volatile uint32_t g_cb_next, g_cb_bad;

static void cb_fn(struct rcu_head *h)
{
	struct cbe *e = (struct cbe *)h;

	if (e->seq != g_cb_next)
		g_cb_bad++;
	g_cb_next = e->seq + 1;
	kfree(e);
}

static void t_callbacks_order(void)
{
	uint32_t n = 3000;

	g_cb_next = 0;
	g_cb_bad = 0;
	for (uint32_t i = 0; i < n; i++) {
		struct cbe *e = kalloc(sizeof(*e));

		T_ASSERT(e);
		e->seq = i;
		if (i % 3 == 0) {
			/* from "interrupt" context */
			uint64_t f = local_irq_save();

			call_rcu(&e->rcu, cb_fn);
			local_irq_restore(f);
		} else {
			call_rcu(&e->rcu, cb_fn);
		}
		if (i % 500 == 0)
			h_yield();
	}
	rcu_barrier();
	T_EQ(g_cb_next, n);
	T_EQ(g_cb_bad, 0);
	/* kfree_rcu frees after a grace period (ASan checks the free) */
	for (int i = 0; i < 100; i++) {
		struct obj *o = obj_new(1);

		kfree_rcu(o, rcu);
	}
	rcu_barrier();
}

/* list_stress: the packet socket list */
struct psock {
	struct list_head node;
	struct rcu_head rcu;
	volatile uint32_t magic;
	volatile int running;
	volatile unsigned long delivered;
};
static LIST_HEAD(g_socks);
static spinlock_t g_socks_lock = SPINLOCK_INIT("socks");
static volatile int g_live, g_nsocks;
static volatile unsigned long g_walks;

static void psock_free_cb(struct rcu_head *h)
{
	struct psock *ps = (struct psock *)((uint8_t *)h -
					    __builtin_offsetof(struct psock, rcu));

	ps->magic = DEAD;
	kfree(ps);
	__atomic_fetch_sub(&g_live, 1, __ATOMIC_ACQ_REL);
}

static void deliverer(void *arg)
{
	h_set_sim_cpu((int)(unsigned long)arg);
	__atomic_fetch_add(&g_running, 1, __ATOMIC_ACQ_REL);
	while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
		struct psock *ps;
		int n = 0;

		rcu_read_lock();
		list_for_each_entry_rcu(ps, &g_socks, node) {
			T_ASSERT(ps->magic == MAGIC);
			if (__atomic_load_n(&ps->running, __ATOMIC_ACQUIRE))
				__atomic_fetch_add(&ps->delivered, 1,
						   __ATOMIC_RELAXED);
			T_ASSERT(++n < 100000); // the walk ends
		}
		rcu_read_unlock();
		__atomic_fetch_add(&g_walks, 1, __ATOMIC_RELAXED);
		if ((g_walks & 31) == 0)
			h_yield();
	}
	__atomic_fetch_sub(&g_running, 1, __ATOMIC_ACQ_REL);
}

static struct psock *psock_take(unsigned long pick)
{
	struct psock *ps, *victim = NULL;
	uint64_t f;

	spin_lock_irqsave(&g_socks_lock, &f);
	list_for_each_entry(ps, &g_socks, node) {
		if (pick-- == 0) {
			victim = ps;
			break;
		}
	}
	if (victim) {
		victim->running = 0;
		list_del_rcu(&victim->node);
		g_nsocks--;
	}
	spin_unlock_irqrestore(&g_socks_lock, f);
	return victim;
}

static void writer(void *arg)
{
	unsigned long seed = (unsigned long)arg * 7919u + 17;

	__atomic_fetch_add(&g_running, 1, __ATOMIC_ACQ_REL);
	for (int it = 0; it < 600; it++) {
		struct psock *ps;
		uint64_t f;

		seed = seed * 6364136223846793005ul + 1442695040888963407ul;
		if (g_nsocks < 8 || (seed >> 33) % 3) {
			ps = kalloc(sizeof(*ps));
			T_ASSERT(ps);
			ps->magic = MAGIC;
			ps->running = 1;
			ps->delivered = 0;
			__atomic_fetch_add(&g_live, 1, __ATOMIC_ACQ_REL);
			spin_lock_irqsave(&g_socks_lock, &f);
			list_add_rcu(&ps->node, &g_socks);
			g_nsocks++;
			spin_unlock_irqrestore(&g_socks_lock, f);
		}
		ps = psock_take((seed >> 40) % 16);
		if (!ps)
			continue;
		if (seed & 1) {
			/* the release path: wait, then free */
			synchronize_rcu();
			ps->magic = DEAD;
			kfree(ps);
			__atomic_fetch_sub(&g_live, 1, __ATOMIC_ACQ_REL);
		} else {
			call_rcu(&ps->rcu, psock_free_cb);
		}
	}
	__atomic_fetch_sub(&g_running, 1, __ATOMIC_ACQ_REL);
}

static void t_list_stress(void)
{
	struct psock *ps;

	g_live = 0;
	g_nsocks = 0;
	for (int i = 0; i < RCU_HOST_ONLINE; i++)
		sched_add_task(deliverer, (void *)(unsigned long)sim_cpu_nth(i),
			       NULL, 0);
	wait_running(RCU_HOST_ONLINE);
	__atomic_fetch_add(&g_running, 0, __ATOMIC_ACQ_REL);
	{
		int base = g_running;

		sched_add_task(writer, (void *)1, NULL, 0);
		sched_add_task(writer, (void *)2, NULL, 0);
		wait_running(base + 2);
		while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) > base)
			h_yield();
	}
	stop_and_wait();
	T_ASSERT(g_walks > 100);
	while ((ps = psock_take(0)) != NULL)
		call_rcu(&ps->rcu, psock_free_cb);
	rcu_barrier();
	T_EQ(g_live, 0);
	T_ASSERT(list_empty(&g_socks));
}

static void t_poll_state(void)
{
	unsigned long c = get_state_synchronize_rcu();

	cond_synchronize_rcu(c);
	T_ASSERT(poll_state_synchronize_rcu(c));
	c = get_state_synchronize_rcu();
	synchronize_rcu();
	T_ASSERT(poll_state_synchronize_rcu(c));
}

int main(void);
int main(void)
{
	kshim_init_main();
	workqueue_init();
	T_EQ(rcu_init(), 0);
	test_case("gp_readers", t_gp_readers);
	test_case("callbacks_order", t_callbacks_order);
	test_case("list_stress", t_list_stress);
	test_case("poll_state", t_poll_state);
	test_summary_and_exit();
	return 0;
}
