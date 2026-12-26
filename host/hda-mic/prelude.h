// The kernel's interrupt-disabling locks cannot run in a program: replaced
// by ones that only check that they balance.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef HOST_HDA_MIC_PRELUDE_H
#define HOST_HDA_MIC_PRELUDE_H

#define spin_lock_irqsave __kh_spin_lock_irqsave
#define spin_unlock_irqrestore __kh_spin_unlock_irqrestore
#define irqs_enabled __kh_irqs_enabled
#include <kernel/ke/sched.h>
#undef spin_lock_irqsave
#undef spin_unlock_irqrestore
#undef irqs_enabled

static inline void spin_lock_irqsave(spinlock_t *l, uint64_t *f)
{
	*f = 0;
	if (l->locked)
		__builtin_trap();
	l->locked = 1;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, uint64_t f)
{
	(void)f;
	if (!l->locked)
		__builtin_trap();
	l->locked = 0;
}

static inline int irqs_enabled(void)
{
	return 1;
}

#endif
