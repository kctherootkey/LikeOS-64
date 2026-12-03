/* LikeOS wireless core -- rfkill: radio kill switches.
 *
 * A driver allocates a switch for its radio (rfkill_alloc), registers it
 * and reports the hardware switch (rfkill_set_hw_state_reason: a slider,
 * a hotkey handled by the platform, the firmware) and, where the hardware
 * keeps one, the soft state.  User space blocks and unblocks radios
 * through /dev/rfkill (rfkill_dev.c): each switch's soft state, or all
 * switches of a type at once; the switch's set_block() then acts (the
 * wireless core brings every interface of the wiphy down on a block).
 * A switch is blocked when either state is.
 *
 * The state of a switch is a set of bits under its spinlock, readable
 * from any context (rfkill_blocked() is called when an interface comes
 * up); changes are announced to /dev/rfkill readers from process context
 * under the core mutex: a hardware change from any context schedules the
 * switch's event work.  Switches of a type follow the type's last
 * user-requested soft state when they register (unless their driver set
 * a persistent state with rfkill_init_sw_state).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "rfkill_int.h"
#include "wl_sysfs.h"

#define RFKILL_BLOCK_HW BIT(0)
#define RFKILL_BLOCK_SW BIT(1)
#define RFKILL_BLOCK_SW_PREV BIT(2)
#define RFKILL_BLOCK_ANY (RFKILL_BLOCK_HW | RFKILL_BLOCK_SW)
#define RFKILL_BLOCK_SW_SETCALL BIT(31)

#define RFKILL_POLL_INTERVAL_MS 1000

struct rfkill {
	spinlock_t lock;
	enum rfkill_type type;
	unsigned long state;
	unsigned long hard_block_reasons;
	u32 idx;
	bool registered;
	bool persistent;
	bool polling_paused;
	const struct rfkill_ops *ops;
	void *data;
	struct list_head node;
	struct delayed_work poll_work;
	struct work_struct event_work;
	struct device *parent;
	char name[];
};

static struct mutex rfkill_global_mutex;
static LIST_HEAD(rfkill_list);
static u32 rfkill_no;
static bool rfkill_up;

static struct {
	bool cur, sav;
} rfkill_global_states[NUM_RFKILL_TYPES];

void rfkill_core_lock(void)
{
	mutex_lock(&rfkill_global_mutex);
}

void rfkill_core_unlock(void)
{
	mutex_unlock(&rfkill_global_mutex);
}

static void rfkill_fill_event(struct rfkill_ev *ev, struct rfkill *rfkill,
			      u8 op)
{
	unsigned long flags;

	ev->idx = rfkill->idx;
	ev->type = (u8)rfkill->type;
	ev->op = op;
	spin_lock_irqsave(&rfkill->lock, flags);
	ev->hard = !!(rfkill->state & RFKILL_BLOCK_HW);
	ev->soft = !!(rfkill->state & (RFKILL_BLOCK_SW | RFKILL_BLOCK_SW_PREV));
	ev->hard_block_reasons = (u8)rfkill->hard_block_reasons;
	spin_unlock_irqrestore(&rfkill->lock, flags);
}

/* core mutex held */
static void rfkill_send_events(struct rfkill *rfkill, u8 op)
{
	struct rfkill_ev ev;

	lockdep_assert_held(&rfkill_global_mutex);
	rfkill_fill_event(&ev, rfkill, op);
	rfkill_dev_post(&ev);
}

static void rfkill_event_work(struct work_struct *work)
{
	struct rfkill *rfkill = container_of(work, struct rfkill, event_work);

	mutex_lock(&rfkill_global_mutex);
	if (rfkill->registered)
		rfkill_send_events(rfkill, RFKILL_OP_CHANGE);
	mutex_unlock(&rfkill_global_mutex);
}

void rfkill_core_snapshot(void (*fn)(void *ctx, const struct rfkill_ev *ev),
			  void *ctx)
{
	struct rfkill *rfkill;

	lockdep_assert_held(&rfkill_global_mutex);
	list_for_each_entry(rfkill, &rfkill_list, node) {
		struct rfkill_ev ev;

		rfkill_fill_event(&ev, rfkill, RFKILL_OP_ADD);
		fn(ctx, &ev);
	}
}

/* A user's soft block or unblock (core mutex held). */
static void rfkill_set_block(struct rfkill *rfkill, bool blocked)
{
	unsigned long flags;
	bool prev, curr;
	int err;

	lockdep_assert_held(&rfkill_global_mutex);
	/* the hardware may have changed under us */
	if (rfkill->ops->query)
		rfkill->ops->query(rfkill, rfkill->data);
	spin_lock_irqsave(&rfkill->lock, flags);
	prev = rfkill->state & RFKILL_BLOCK_SW;
	if (prev)
		rfkill->state |= RFKILL_BLOCK_SW_PREV;
	else
		rfkill->state &= ~RFKILL_BLOCK_SW_PREV;
	if (blocked)
		rfkill->state |= RFKILL_BLOCK_SW;
	else
		rfkill->state &= ~RFKILL_BLOCK_SW;
	rfkill->state |= RFKILL_BLOCK_SW_SETCALL;
	spin_unlock_irqrestore(&rfkill->lock, flags);

	err = rfkill->ops->set_block(rfkill->data, blocked);

	spin_lock_irqsave(&rfkill->lock, flags);
	if (err) {
		/* back to what it was (rfkill_set_sw_state may have moved
		 * _PREV meanwhile) */
		if (rfkill->state & RFKILL_BLOCK_SW_PREV)
			rfkill->state |= RFKILL_BLOCK_SW;
		else
			rfkill->state &= ~RFKILL_BLOCK_SW;
	}
	rfkill->state &= ~RFKILL_BLOCK_SW_SETCALL;
	rfkill->state &= ~RFKILL_BLOCK_SW_PREV;
	curr = rfkill->state & RFKILL_BLOCK_SW;
	spin_unlock_irqrestore(&rfkill->lock, flags);
	if (prev != curr && rfkill->registered)
		rfkill_send_events(rfkill, RFKILL_OP_CHANGE);
}

int rfkill_core_user_change(uint8_t op, uint32_t idx, uint8_t type,
			    uint8_t soft)
{
	struct rfkill *rfkill;
	int ret;

	if (type >= NUM_RFKILL_TYPES)
		return -EINVAL;
	mutex_lock(&rfkill_global_mutex);
	switch (op) {
	case RFKILL_OP_CHANGE_ALL:
		if (type == RFKILL_TYPE_ALL) {
			for (int i = 0; i < NUM_RFKILL_TYPES; i++)
				rfkill_global_states[i].cur = soft;
		} else {
			rfkill_global_states[type].cur = soft;
		}
		list_for_each_entry(rfkill, &rfkill_list, node)
			if (rfkill->type == type || type == RFKILL_TYPE_ALL)
				rfkill_set_block(rfkill, soft);
		ret = 0;
		break;
	case RFKILL_OP_CHANGE:
		list_for_each_entry(rfkill, &rfkill_list, node)
			if (rfkill->idx == idx &&
			    (rfkill->type == type || type == RFKILL_TYPE_ALL))
				rfkill_set_block(rfkill, soft);
		ret = 0;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&rfkill_global_mutex);
	return ret;
}

/* ---- the driver interface ---- */

bool rfkill_set_hw_state_reason(struct rfkill *rfkill, bool blocked,
				enum rfkill_hard_block_reasons reason)
{
	unsigned long flags;
	bool ret, prev;

	if (!rfkill)
		return blocked;
	if (WARN(reason & ~(RFKILL_HARD_BLOCK_SIGNAL |
			    RFKILL_HARD_BLOCK_NOT_OWNER),
		 "hw_state reason not supported: 0x%x", reason))
		return rfkill_blocked(rfkill);
	spin_lock_irqsave(&rfkill->lock, flags);
	prev = !!(rfkill->hard_block_reasons & reason);
	if (blocked) {
		rfkill->state |= RFKILL_BLOCK_HW;
		rfkill->hard_block_reasons |= reason;
	} else {
		rfkill->hard_block_reasons &= ~reason;
		if (!rfkill->hard_block_reasons)
			rfkill->state &= ~RFKILL_BLOCK_HW;
	}
	ret = !!(rfkill->state & RFKILL_BLOCK_ANY);
	spin_unlock_irqrestore(&rfkill->lock, flags);
	if (rfkill->registered && prev != blocked)
		schedule_work(&rfkill->event_work);
	return ret;
}

static void __rfkill_set_sw_state(struct rfkill *rfkill, bool blocked)
{
	u32 bit = RFKILL_BLOCK_SW;

	/* if in a ops->set_block right now, use other bit */
	if (rfkill->state & RFKILL_BLOCK_SW_SETCALL)
		bit = RFKILL_BLOCK_SW_PREV;
	if (blocked)
		rfkill->state |= bit;
	else
		rfkill->state &= ~bit;
}

bool rfkill_set_sw_state(struct rfkill *rfkill, bool blocked)
{
	unsigned long flags;
	bool prev, hwblock;

	if (!rfkill)
		return blocked;
	spin_lock_irqsave(&rfkill->lock, flags);
	prev = !!(rfkill->state & RFKILL_BLOCK_SW);
	__rfkill_set_sw_state(rfkill, blocked);
	hwblock = !!(rfkill->state & RFKILL_BLOCK_HW);
	blocked = blocked || hwblock;
	spin_unlock_irqrestore(&rfkill->lock, flags);
	if (!rfkill->registered)
		return blocked;
	if (prev != blocked && !hwblock)
		schedule_work(&rfkill->event_work);
	return blocked;
}

void rfkill_init_sw_state(struct rfkill *rfkill, bool blocked)
{
	unsigned long flags;

	if (WARN_ON(!rfkill) || WARN_ON(rfkill->registered))
		return;
	spin_lock_irqsave(&rfkill->lock, flags);
	__rfkill_set_sw_state(rfkill, blocked);
	rfkill->persistent = true;
	spin_unlock_irqrestore(&rfkill->lock, flags);
}

void rfkill_set_states(struct rfkill *rfkill, bool sw, bool hw)
{
	unsigned long flags;
	bool swprev, hwprev;

	if (!rfkill)
		return;
	spin_lock_irqsave(&rfkill->lock, flags);
	/* No need to care about prev/setblock ... this is for uevent only
	 * and that will get triggered by rfkill_set_block anyway. */
	swprev = !!(rfkill->state & RFKILL_BLOCK_SW);
	hwprev = !!(rfkill->state & RFKILL_BLOCK_HW);
	__rfkill_set_sw_state(rfkill, sw);
	if (hw) {
		rfkill->state |= RFKILL_BLOCK_HW;
		rfkill->hard_block_reasons |= RFKILL_HARD_BLOCK_SIGNAL;
	} else {
		rfkill->state &= ~RFKILL_BLOCK_HW;
		rfkill->hard_block_reasons = 0;
	}
	spin_unlock_irqrestore(&rfkill->lock, flags);
	if (!rfkill->registered) {
		rfkill->persistent = true;
	} else if (swprev != sw || hwprev != hw) {
		schedule_work(&rfkill->event_work);
	}
}

bool rfkill_blocked(struct rfkill *rfkill)
{
	unsigned long flags;
	u32 state;

	if (!rfkill)
		return false;
	spin_lock_irqsave(&rfkill->lock, flags);
	state = (u32)rfkill->state;
	spin_unlock_irqrestore(&rfkill->lock, flags);
	return !!(state & RFKILL_BLOCK_ANY);
}

bool rfkill_soft_blocked(struct rfkill *rfkill)
{
	unsigned long flags;
	u32 state;

	if (!rfkill)
		return false;
	spin_lock_irqsave(&rfkill->lock, flags);
	state = (u32)rfkill->state;
	spin_unlock_irqrestore(&rfkill->lock, flags);
	return !!(state & RFKILL_BLOCK_SW);
}

static const char *const rfkill_types[NUM_RFKILL_TYPES] = {
	[RFKILL_TYPE_ALL] = "all",
	[RFKILL_TYPE_WLAN] = "wlan",
	[RFKILL_TYPE_BLUETOOTH] = "bluetooth",
	[RFKILL_TYPE_UWB] = "ultrawideband",
	[RFKILL_TYPE_WIMAX] = "wimax",
	[RFKILL_TYPE_WWAN] = "wwan",
	[RFKILL_TYPE_GPS] = "gps",
	[RFKILL_TYPE_FM] = "fm",
	[RFKILL_TYPE_NFC] = "nfc",
};

enum rfkill_type rfkill_find_type(const char *name)
{
	if (!name)
		return RFKILL_TYPE_ALL;
	for (int i = 1; i < NUM_RFKILL_TYPES; i++)
		if (rfkill_types[i] && !strcmp(name, rfkill_types[i]))
			return i;
	return RFKILL_TYPE_ALL;
}

static void rfkill_poll(struct work_struct *work)
{
	struct rfkill *rfkill = container_of(to_delayed_work(work),
					     struct rfkill, poll_work);

	/* Poll hardware state -- driver will use one of the
	 * rfkill_set{,_hw,_sw}_state functions and use its return value to
	 * update the current status. */
	rfkill->ops->poll(rfkill, rfkill->data);
	if (!rfkill->polling_paused)
		queue_delayed_work(system_power_efficient_wq, &rfkill->poll_work,
				   msecs_to_jiffies(RFKILL_POLL_INTERVAL_MS));
}

struct rfkill *rfkill_alloc(const char *name, struct device *parent,
			    const enum rfkill_type type,
			    const struct rfkill_ops *ops, void *ops_data)
{
	struct rfkill *rfkill;
	size_t len;

	if (WARN_ON(!ops))
		return NULL;
	if (WARN_ON(!ops->set_block))
		return NULL;
	if (WARN_ON(!name))
		return NULL;
	if (WARN_ON(type == RFKILL_TYPE_ALL || type >= NUM_RFKILL_TYPES))
		return NULL;
	len = strlen(name);
	if (len > 63)
		len = 63;
	rfkill = kzalloc(sizeof(*rfkill) + len + 1, GFP_KERNEL);
	if (!rfkill)
		return NULL;
	spin_lock_init(&rfkill->lock);
	INIT_LIST_HEAD(&rfkill->node);
	rfkill->type = type;
	memcpy(rfkill->name, name, len);
	rfkill->name[len] = 0;
	rfkill->ops = ops;
	rfkill->data = ops_data;
	rfkill->parent = parent;
	INIT_DELAYED_WORK(&rfkill->poll_work, rfkill_poll);
	INIT_WORK(&rfkill->event_work, rfkill_event_work);
	return rfkill;
}

int rfkill_register(struct rfkill *rfkill)
{
	bool soft;

	if (!rfkill)
		return -EINVAL;
	if (!rfkill_up)
		return -EAGAIN;
	mutex_lock(&rfkill_global_mutex);
	if (rfkill->registered) {
		mutex_unlock(&rfkill_global_mutex);
		return -EALREADY;
	}
	rfkill->idx = rfkill_no++;
	list_add_tail(&rfkill->node, &rfkill_list);
	rfkill->registered = true;
	if (rfkill->ops->poll && !rfkill->polling_paused)
		queue_delayed_work(system_power_efficient_wq, &rfkill->poll_work,
				   msecs_to_jiffies(RFKILL_POLL_INTERVAL_MS));
	rfkill_send_events(rfkill, RFKILL_OP_ADD);
	/* follow the type's state, unless the driver keeps its own */
	if (!rfkill->persistent) {
		soft = rfkill_global_states[rfkill->type].cur;
		if (soft)
			rfkill_set_block(rfkill, soft);
	}
	mutex_unlock(&rfkill_global_mutex);
	return 0;
}

void rfkill_pause_polling(struct rfkill *rfkill)
{
	if (!rfkill || !rfkill->ops->poll)
		return;
	rfkill->polling_paused = true;
	cancel_delayed_work_sync(&rfkill->poll_work);
}

void rfkill_resume_polling(struct rfkill *rfkill)
{
	if (!rfkill || !rfkill->ops->poll)
		return;
	rfkill->polling_paused = false;
	if (rfkill->registered)
		queue_delayed_work(system_power_efficient_wq, &rfkill->poll_work, 0);
}

void rfkill_unregister(struct rfkill *rfkill)
{
	if (!rfkill)
		return;
	if (rfkill->ops->poll)
		cancel_delayed_work_sync(&rfkill->poll_work);
	cancel_work_sync(&rfkill->event_work);
	mutex_lock(&rfkill_global_mutex);
	if (rfkill->registered) {
		rfkill_send_events(rfkill, RFKILL_OP_DEL);
		list_del_init(&rfkill->node);
		rfkill->registered = false;
	}
	mutex_unlock(&rfkill_global_mutex);
}

void rfkill_destroy(struct rfkill *rfkill)
{
	if (!rfkill)
		return;
	WARN_ON(rfkill->registered);
	kfree(rfkill);
}

/* cfg80211's init calls this once, before any wiphy registers. */
void rfkill_core_init(void)
{
	if (rfkill_up)
		return;
	mutex_init(&rfkill_global_mutex);
	if (rfkill_dev_init())
		pr_warn("rfkill: /dev/rfkill not registered\n");
	rfkill_up = true;
}

/* ---- what /sys shows of the switches (wl_sysfs.h) ---- */

static void wl_sysfs_rfkill_fill(struct rfkill *rfkill,
				 struct wl_sysfs_rfkill *out)
{
	unsigned long flags;

	memset(out, 0, sizeof(*out));
	out->idx = rfkill->idx;
	strscpy(out->name, rfkill->name, sizeof(out->name));
	out->type = rfkill->type;
	out->persistent = rfkill->persistent;
	out->parent = rfkill->parent;
	spin_lock_irqsave(&rfkill->lock, flags);
	out->hard = !!(rfkill->state & RFKILL_BLOCK_HW);
	out->soft = !!(rfkill->state & (RFKILL_BLOCK_SW | RFKILL_BLOCK_SW_PREV));
	out->hard_block_reasons = (u32)rfkill->hard_block_reasons;
	spin_unlock_irqrestore(&rfkill->lock, flags);
}

int wl_sysfs_rfkill_next(uint32_t from, struct wl_sysfs_rfkill *out)
{
	struct rfkill *rfkill, *best = NULL;

	if (!rfkill_up)
		return -ENOENT;
	mutex_lock(&rfkill_global_mutex);
	list_for_each_entry(rfkill, &rfkill_list, node)
		if (rfkill->idx >= from && (!best || rfkill->idx < best->idx))
			best = rfkill;
	if (best)
		wl_sysfs_rfkill_fill(best, out);
	mutex_unlock(&rfkill_global_mutex);
	return best ? 0 : -ENOENT;
}

int wl_sysfs_rfkill_by_idx(uint32_t idx, struct wl_sysfs_rfkill *out)
{
	int r = wl_sysfs_rfkill_next(idx, out);

	return r == 0 && out->idx == idx ? 0 : -ENOENT;
}

int wl_sysfs_rfkill_set_soft(uint32_t idx, int blocked)
{
	struct wl_sysfs_rfkill info;

	if (wl_sysfs_rfkill_by_idx(idx, &info))
		return -ENOENT;
	return rfkill_core_user_change(RFKILL_EV_OP_CHANGE, idx, RFKILL_TYPE_ALL,
				       blocked ? 1 : 0);
}
