/* Host test of the Qualcomm buses (host/test-wifi.sh ath1x): a recording
 * interrupt table in place of the compat layer's interrupt functions (the
 * MHI controller asks for its vectors at registration; a test raises one
 * with a1xt_irq_raise()).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include "ath1x_test.h"

/* ---- the interrupt table ---- */
#define A1X_MAX_ACTIONS 64

static struct a1x_irq_action {
	int irq;
	irq_handler_fn_t handler, thread_fn;
	void *dev_id;
	int disabled;
	bool used;
} g_actions[A1X_MAX_ACTIONS];

int wl_request_threaded_irq(int irq, irq_handler_fn_t handler,
			    irq_handler_fn_t thread_fn, unsigned long flags,
			    const char *name, void *dev_id)
{
	(void)flags;
	(void)name;
	for (int i = 0; i < A1X_MAX_ACTIONS; i++) {
		if (g_actions[i].used)
			continue;
		g_actions[i] = (struct a1x_irq_action){ .irq = irq,
			.handler = handler, .thread_fn = thread_fn,
			.dev_id = dev_id, .used = true };
		return 0;
	}
	return -ENOSPC;
}

const char *wl_free_irq(int irq, void *dev_id)
{
	for (int i = 0; i < A1X_MAX_ACTIONS; i++)
		if (g_actions[i].used && g_actions[i].irq == irq &&
		    g_actions[i].dev_id == dev_id) {
			g_actions[i].used = false;
			return "a1x";
		}
	T_ASSERT(0);
	return NULL;
}

static void a1x_irq_adjust(int irq, int d)
{
	for (int i = 0; i < A1X_MAX_ACTIONS; i++)
		if (g_actions[i].used && g_actions[i].irq == irq)
			g_actions[i].disabled += d;
}

void wl_disable_irq(int irq)
{
	a1x_irq_adjust(irq, 1);
}

void wl_disable_irq_nosync(int irq)
{
	a1x_irq_adjust(irq, 1);
}

void wl_enable_irq(int irq)
{
	a1x_irq_adjust(irq, -1);
}

int a1xt_irq_count(int irq)
{
	int n = 0;

	for (int i = 0; i < A1X_MAX_ACTIONS; i++)
		n += g_actions[i].used && g_actions[i].irq == irq;
	return n;
}

int a1xt_irq_raise(int irq)
{
	int handled = 0;

	for (int i = 0; i < A1X_MAX_ACTIONS; i++) {
		struct a1x_irq_action *a = &g_actions[i];
		irqreturn_t r = IRQ_NONE;

		if (!a->used || a->irq != irq || a->disabled > 0)
			continue;
		if (a->handler)
			r = a->handler(irq, a->dev_id);
		if ((r == IRQ_WAKE_THREAD || !a->handler) && a->thread_fn)
			r = a->thread_fn(irq, a->dev_id);
		handled += r != IRQ_NONE;
	}
	return handled;
}
