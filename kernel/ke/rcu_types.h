// LikeOS kernel - the RCU callback record, on its own
//
// struct rcu_head is embedded in objects freed after a grace period
// (kernel/ke/rcu.h).  Kept apart from the rest of the RCU interface so that a
// header the RCU interface itself depends on (kernel/ke/sched.h) can embed one
// without including it.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_RCU_TYPES_H
#define KERNEL_KE_RCU_TYPES_H

struct rcu_head {
	struct rcu_head *next;
	void (*func)(struct rcu_head *head);
};

#endif // KERNEL_KE_RCU_TYPES_H
