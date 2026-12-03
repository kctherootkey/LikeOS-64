/* Host test prelude for the RCU harness (host/test-net.sh rcu).
 *
 * Force-included into kernel/ke/rcu.c, kernel/ke/workqueue.c, the kernel
 * shim and the test (host/net/rcu/test_rcu.c), after the kernel shim's
 * prelude (host/kshim/prelude.h: threads, spinlocks, wait queues,
 * mutexes).  It adds simulated CPUs with their preemption gates, which is
 * what RCU's grace periods rest on:
 *
 *   - every thread runs on one of the simulated processors (CPU numbers
 *     below RCU_HOST_CPUS except RCU_HOST_HOLE; round-robin when it first
 *     asks, or set by the test);
 *   - the preemption gate (percpu_preempt_disable, the read side of
 *     rcu_read_lock) takes that CPU's gate lock, so no other thread "runs"
 *     on the CPU while a reader is inside its section;
 *   - RCU's grace-period threads are pinned to their CPU and pass through
 *     its gate (rcu_host_qs_point) to acknowledge a grace period.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_NET_RCU_PRELUDE_H
#define HOST_NET_RCU_PRELUDE_H

#include "../../kshim/prelude.h"

#define RCU_HOST_HOOKS 1
/* CPU numbers 0..RCU_HOST_CPUS-1, of which RCU_HOST_HOLE has no processor
 * (an application processor that did not start): the numbers are not
 * dense, and the highest one is above the count of CPUs online. */
#define RCU_HOST_CPUS 5
#define RCU_HOST_HOLE 2
#define RCU_HOST_ONLINE (RCU_HOST_CPUS - 1)

#define _KERNEL_PERCPU_H_
#define _KERNEL_INTERRUPT_H_
int h_sim_cpu(void);
void h_set_sim_cpu(int cpu);
void h_cpu_gate_lock(int cpu);
void h_cpu_gate_unlock(int cpu);
extern __thread int t_gate_depth;
extern __thread int t_gate_cpu;
static inline void percpu_preempt_disable(void)
{
	if (t_gate_depth++ == 0) {
		t_gate_cpu = h_sim_cpu();
		h_cpu_gate_lock(t_gate_cpu);
	}
}
static inline void percpu_preempt_enable(void)
{
	if (--t_gate_depth == 0)
		h_cpu_gate_unlock(t_gate_cpu);
	if (t_gate_depth < 0)
		test_bug("preempt gate underflow", __FILE__, __LINE__, __func__);
}
static inline int percpu_preempt_count(void)
{
	return t_gate_depth;
}
static inline uint32_t percpu_get_online_count(void)
{
	return RCU_HOST_ONLINE;
}
task_t *sched_add_task_on_cpu(task_entry_t entry, void *arg, void *stack,
			      size_t size, uint32_t cpu);

#endif /* HOST_NET_RCU_PRELUDE_H */
