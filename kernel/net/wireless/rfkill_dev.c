/* LikeOS wireless core -- /dev/rfkill: the radio kill switch device.
 *
 * The interface every rfkill user space speaks (rfkill(8), the network
 * manager, the desktop's airplane mode):
 *   - open: the reader first gets an ADD event for every switch there is,
 *     then ADD/DEL/CHANGE events as they happen;
 *   - read: one event per call (struct rfkill_event, 8 bytes, or up to
 *     the extended struct rfkill_event_ext after RFKILL_IOCTL_MAX_SIZE),
 *     blocking unless O_NONBLOCK (-EAGAIN); poll() is readable while
 *     events are queued;
 *   - write: an event with op CHANGE (one switch, by index) or CHANGE_ALL
 *     (every switch of a type) sets the soft block; needs write
 *     permission on the node (0644 root, plus the console user);
 *   - ioctl RFKILL_IOCTL_NOINPUT (accepted), RFKILL_IOCTL_MAX_SIZE.
 *
 * Locking: the reader list changes and every event is queued under the
 * switch core's mutex (rfkill_int.h); each reader's queue has a spinlock
 * so read() takes events without the core mutex; nothing is copied to or
 * from user memory with a lock held.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/fs/device.h>
#include <kernel/fs/chrdev.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/waitq.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/list.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/net/net.h>
#include <kernel/uapi/ioctl.h>
#include "rfkill_int.h"

#define RFKILL_MAJOR 10
#define RFKILL_MINOR 242
#define RFKILL_QUEUE_MAX 1024 /* events kept per reader */

#define RFKILL_IOC_MAGIC 'R'
#define RFKILL_IOCTL_NOINPUT _IO(RFKILL_IOC_MAGIC, 1)
#define RFKILL_IOCTL_MAX_SIZE _IOW(RFKILL_IOC_MAGIC, 2, uint32_t)

struct rfkill_ev_node {
	struct rfkill_ev_node *next;
	struct rfkill_ev ev;
};

struct rfkill_reader {
	struct rfkill_reader *next; /* the reader list (core mutex) */
	spinlock_t lock; /* the queue */
	struct rfkill_ev_node *head, *tail;
	uint32_t count;
	uint32_t max_size;
	volatile int dropped;
	struct wait_queue_head wq;
};

static struct rfkill_reader *readers; /* core mutex */

static void reader_queue(struct rfkill_reader *r, const struct rfkill_ev *ev)
{
	struct rfkill_ev_node *n;
	uint64_t f;

	n = kalloc(sizeof(*n));
	if (!n) {
		r->dropped = 1;
		return;
	}
	n->next = NULL;
	n->ev = *ev;
	spin_lock_irqsave(&r->lock, &f);
	if (r->count >= RFKILL_QUEUE_MAX) {
		spin_unlock_irqrestore(&r->lock, f);
		kfree(n);
		r->dropped = 1;
		return;
	}
	if (r->tail)
		r->tail->next = n;
	else
		r->head = n;
	r->tail = n;
	r->count++;
	spin_unlock_irqrestore(&r->lock, f);
	poll_notify_wq(&r->wq);
}

void rfkill_dev_post(const struct rfkill_ev *ev)
{
	for (struct rfkill_reader *r = readers; r; r = r->next)
		reader_queue(r, ev);
}

static void snapshot_cb(void *ctx, const struct rfkill_ev *ev)
{
	reader_queue((struct rfkill_reader *)ctx, ev);
}

static int rfkill_open(struct devfs_node *node, vfs_file_t *file, int flags,
		       struct task *cur)
{
	struct rfkill_reader *r;

	(void)node;
	(void)flags;
	(void)cur;
	r = kalloc(sizeof(*r));
	if (!r)
		return -ENOMEM;
	mm_memset(r, 0, sizeof(*r));
	spinlock_init(&r->lock, "rfkill-reader");
	wq_head_init(&r->wq, "rfkill");
	r->max_size = RFKILL_EV_SIZE_V1;
	/* every switch there is, then what happens (no gap: the core
	 * mutex holds events back meanwhile) */
	rfkill_core_lock();
	rfkill_core_snapshot(snapshot_cb, r);
	r->next = readers;
	readers = r;
	rfkill_core_unlock();
	device_file_set_priv(file, r);
	return 0;
}

static void rfkill_release(vfs_file_t *file)
{
	struct rfkill_reader *r = device_file_priv(file);
	struct rfkill_ev_node *n;

	if (!r)
		return;
	device_file_set_priv(file, NULL);
	rfkill_core_lock();
	for (struct rfkill_reader **pp = &readers; *pp; pp = &(*pp)->next) {
		if (*pp == r) {
			*pp = r->next;
			break;
		}
	}
	rfkill_core_unlock();
	while ((n = r->head)) {
		r->head = n->next;
		kfree(n);
	}
	kfree(r);
}

static int reader_ready(struct rfkill_reader *r)
{
	return __atomic_load_n(&r->count, __ATOMIC_ACQUIRE) != 0;
}

static long rfkill_read(vfs_file_t *file, void *buf, long bytes, int nonblock)
{
	struct rfkill_reader *r = device_file_priv(file);
	struct rfkill_ev_node *n;
	struct rfkill_ev ev;
	uint64_t f;
	long sz;

	if (!r)
		return -EBADF;
	if (bytes <= 0)
		return 0;
	for (;;) {
		spin_lock_irqsave(&r->lock, &f);
		n = r->head;
		if (n) {
			r->head = n->next;
			if (!r->head)
				r->tail = NULL;
			r->count--;
		}
		spin_unlock_irqrestore(&r->lock, f);
		if (n)
			break;
		if (nonblock)
			return -EAGAIN;
		if (__wait_event_core(r->wq, reader_ready(r), 0,
				      WQ_WAIT_INTERRUPTIBLE) < 0)
			return -ERESTARTSYS;
	}
	ev = n->ev;
	kfree(n);
	sz = (long)sizeof(ev);
	if (sz > bytes)
		sz = bytes;
	if (sz > (long)r->max_size)
		sz = (long)r->max_size;
	if (copy_to_user(buf, &ev, (size_t)sz) != 0)
		return -EFAULT;
	return sz;
}

static long rfkill_write(vfs_file_t *file, const void *buf, long bytes,
			 int nonblock)
{
	struct rfkill_reader *r = device_file_priv(file);
	struct rfkill_ev ev;
	long count = bytes;
	int ret;

	(void)nonblock;
	if (!r)
		return -EBADF;
	/* the "hard" byte is not needed, but accepted */
	if (count < RFKILL_EV_SIZE_V1 - 1)
		return -EINVAL;
	/* as much as we understand; the caller sees how much that was */
	if (count > (long)sizeof(ev))
		count = (long)sizeof(ev);
	if (count > (long)r->max_size)
		count = (long)r->max_size;
	mm_memset(&ev, 0, sizeof(ev));
	if (copy_from_user(&ev, buf, (size_t)count) != 0)
		return -EFAULT;
	ret = rfkill_core_user_change(ev.op, ev.idx, ev.type, ev.soft ? 1 : 0);
	return ret ? ret : count;
}

static short rfkill_poll(vfs_file_t *file, short events, struct poll_table *pt)
{
	struct rfkill_reader *r = device_file_priv(file);
	short mask = POLLOUT;

	(void)events;
	if (!r)
		return 0;
	poll_wait(pt, file, &r->wq);
	if (reader_ready(r))
		mask |= POLLIN;
	return mask;
}

static long rfkill_ioctl(vfs_file_t *file, unsigned long req, void *argp,
			 struct task *cur)
{
	struct rfkill_reader *r = device_file_priv(file);
	uint32_t size;

	(void)cur;
	if (!r)
		return -EBADF;
	switch (req) {
	case RFKILL_IOCTL_NOINPUT:
		/* there is no input handler to turn off */
		return 0;
	case RFKILL_IOCTL_MAX_SIZE:
		if (copy_from_user(&size, argp, sizeof(size)) != 0)
			return -EFAULT;
		if (size < RFKILL_EV_SIZE_V1 || size > 255)
			return -EINVAL;
		r->max_size = size;
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct device_ops rfkill_dev_ops = {
	.open = rfkill_open,
	.release = rfkill_release,
	.read = rfkill_read,
	.write = rfkill_write,
	.poll = rfkill_poll,
	.ioctl = rfkill_ioctl,
};

static struct devfs_node rfkill_node = {
	.path = "/dev/rfkill",
	.mode = 0644,
	.uid = 0,
	.gid = 0,
	.major = RFKILL_MAJOR,
	.minor = RFKILL_MINOR,
	.ops = &rfkill_dev_ops,
	/* the person at the machine may switch radios (airplane mode) */
	.uaccess = 1,
};

int rfkill_dev_init(void)
{
	int r;

	/* misc character major: registered by /dev/devevents already */
	(void)chrdev_register(RFKILL_MAJOR, "misc");
	r = device_register(&rfkill_node);
	if (r)
		kprintf("rfkill: /dev/rfkill not registered (%d)\n", r);
	return r;
}
