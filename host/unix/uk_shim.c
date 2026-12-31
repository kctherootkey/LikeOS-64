/* Kernel side of the local-socket harness (host/test-unix.sh): what
 * kernel/net/unix_socket.c (compiled unchanged) needs of the rest of the
 * kernel --
 *   - tasks: one per thread, parked by sched_schedule() until
 *     sched_wake_channel() names their channel (the scheduler's
 *     blocked/running hand-over: a wake between the sleeper's test and its
 *     sleep is not lost);
 *   - a small in-memory name space for the socket nodes (mknod, unlink,
 *     stat), plain files a test creates (h_vfs_add_file);
 *   - memory, user copies (plain copies: the "user" buffers are the
 *     harness's), descriptor entries (counted when released).
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/waitq.h>
#include <kernel/mm/memory.h>
#include <kernel/net/net.h>
#include <kernel/fs/vfs.h>
#include <kernel/uapi/status.h>
#include <kernel/uapi/stat.h>
#include <kernel/io/tty.h>
#include "uk.h"

volatile uint32_t g_smp_up_mode;
uint64_t g_direct_map_bytes;
__asm__(".globl __physmap_base, __vmalloc_base\n"
	".set __physmap_base, 0xFFFF880000000000\n"
	".set __vmalloc_base, 0xFFFFC90000000000");

void *kalloc(size_t size)
{
	return h_calloc(size ? size : 1);
}

void kfree(void *p)
{
	h_free(p);
}

/* As the kernel's: zeroed; a product that does not fit is refused here
 * (where the kernel warns) rather than handed out too small. */
void *kcalloc(size_t count, size_t size)
{
	if (size && count > (size_t)-1 / size)
		return NULL;
	return kalloc(count * size);
}

/* How much of [addr, addr + len) the process can reach.  The "user" buffers
 * are the harness's own memory, all of it reachable, except that nothing
 * maps the first page (a NULL buffer, which the copies refuse too); a range
 * running past the top of the user half ends there. */
uint64_t mm_prefault_user_range(uint64_t addr, uint64_t len, int for_write)
{
	const uint64_t top = 0x0000800000000000ULL;

	(void)for_write;
	if (!len)
		return 0;
	if (addr >= top)
		return len; /* a kernel buffer: not this check's to judge */
	if (addr < 4096)
		return 0;
	if (len > top - addr)
		len = top - addr;
	return len;
}

void mm_memset(void *d, int v, size_t n)
{
	__builtin_memset(d, v, n);
}

int copy_from_user(void *d, const void *s, size_t n)
{
	if (n && !s)
		return -EFAULT;
	if (n)
		__builtin_memcpy(d, s, n);
	return 0;
}

int copy_to_user(void *d, const void *s, size_t n)
{
	if (n && !d)
		return -EFAULT;
	if (n)
		__builtin_memcpy(d, s, n);
	return 0;
}

void smap_disable(void)
{
}

void smap_enable(void)
{
}

int kprintf(const char *fmt, ...)
{
	__builtin_va_list ap;
	int n;

	__builtin_va_start(ap, fmt);
	n = h_vprintf(fmt, ap);
	__builtin_va_end(ap);
	return n;
}

void tty_printf(tty_t *tty, const char *fmt, ...)
{
	(void)tty;
	(void)fmt;
}

void spin_report_stall(spinlock_t *lock)
{
	kprintf("spinlock %s stalled\n", lock->name ? lock->name : "?");
	h_abort();
}

void bug_report_atomic_sleep(const char *file, int line, const char *func)
{
	kprintf("sleeping function called from invalid context at %s:%d %s()\n",
		file, line, func);
	h_abort();
}

/* ---- descriptor entries ---- */
int uk_released_entries;

void fd_release_entry(struct vfs_file *entry)
{
	(void)entry;
	__atomic_add_fetch(&uk_released_entries, 1, __ATOMIC_RELAXED);
}

/* ---- tasks ---- */
static __thread task_t *t_task;

task_t *sched_current(void)
{
	if (!t_task) {
		static int next_id = 100;

		t_task = h_calloc(sizeof(task_t));
		t_task->id = (uint32_t)__atomic_add_fetch(&next_id, 1,
							  __ATOMIC_RELAXED);
		t_task->tgid = 100;
		t_task->state = TASK_RUNNING;
	}
	return t_task;
}

int signal_pending(struct task *task)
{
	(void)task;
	return 0;
}

uint32_t task_umask(task_t *t)
{
	(void)t;
	return 022;
}

void sched_schedule(void)
{
	task_t *cur = sched_current();
	unsigned long long until = h_now_ms() + 30000;

	h_lock();
	while (__atomic_load_n(&cur->state, __ATOMIC_ACQUIRE) == TASK_BLOCKED) {
		if (h_now_ms() > until) {
			h_unlock();
			kprintf("task %u blocked for 30 s on %p\n",
				(unsigned)cur->id, cur->wait_channel);
			h_abort();
		}
		h_wait();
	}
	h_unlock();
}

/* Every task that parked on `ch' runs again.  The tasks are the threads
 * of this harness: they are found through the registry below. */
#define UK_MAX_TASKS 64
static task_t *uk_tasks[UK_MAX_TASKS];

void uk_register_task(void)
{
	task_t *t = sched_current();

	h_lock();
	for (int i = 0; i < UK_MAX_TASKS; i++)
		if (!uk_tasks[i] || uk_tasks[i] == t) {
			uk_tasks[i] = t;
			break;
		}
	h_unlock();
}

/* The kernel's wait-channel table: these wakes search by channel without it. */
void sched_wc_link(task_t *t)
{
	(void)t;
}

void sched_wake_channel(void *ch)
{
	h_lock();
	for (int i = 0; i < UK_MAX_TASKS; i++) {
		task_t *t = uk_tasks[i];
		task_state_t exp = TASK_BLOCKED;

		if (t && t->wait_channel == ch)
			__atomic_compare_exchange_n(&t->state, &exp,
						    TASK_RUNNING, 0,
						    __ATOMIC_ACQ_REL,
						    __ATOMIC_ACQUIRE);
	}
	h_broadcast();
	h_unlock();
}

void sched_yield_in_kernel(void)
{
	h_yield();
}

int uk_poll_notifies;

void poll_notify_wq(struct wait_queue_head *h)
{
	(void)h;
	__atomic_add_fetch(&uk_poll_notifies, 1, __ATOMIC_RELAXED);
	h_lock();
	h_broadcast();
	h_unlock();
}

/* ---- names ---- */
#define UK_NAMES 64
static struct {
	char path[UNIX_PATH_MAX + 1];
	uint32_t mode;
} uk_names[UK_NAMES];
static spinlock_t uk_names_lock = SPINLOCK_INIT("uk_names");

static int uk_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int uk_find(const char *p)
{
	for (int i = 0; i < UK_NAMES; i++)
		if (uk_names[i].path[0] && uk_streq(uk_names[i].path, p))
			return i;
	return -1;
}

static int uk_add(const char *p, uint32_t mode)
{
	uint64_t f;
	int r = ST_NOMEM;

	spin_lock_irqsave(&uk_names_lock, &f);
	if (uk_find(p) >= 0) {
		r = ST_EXISTS;
	} else {
		for (int i = 0; i < UK_NAMES; i++)
			if (!uk_names[i].path[0]) {
				int n = 0;

				while (p[n])
					n++;

				if (n > UNIX_PATH_MAX)
					n = UNIX_PATH_MAX;
				__builtin_memcpy(uk_names[i].path, p, n);
				uk_names[i].path[n] = 0;
				uk_names[i].mode = mode;
				r = ST_OK;
				break;
			}
	}
	spin_unlock_irqrestore(&uk_names_lock, f);
	return r;
}

int uk_vfs_add_file(const char *p)
{
	return uk_add(p, S_IFREG | 0644);
}

int vfs_mknod(const char *path, unsigned int mode, uint64_t dev)
{
	(void)dev;
	return uk_add(path, mode);
}

int vfs_unlink(const char *path)
{
	uint64_t f;
	int i, r = ST_NOT_FOUND;

	spin_lock_irqsave(&uk_names_lock, &f);
	i = uk_find(path);
	if (i >= 0) {
		uk_names[i].path[0] = 0;
		r = ST_OK;
	}
	spin_unlock_irqrestore(&uk_names_lock, f);
	return r;
}

int vfs_stat(const char *path, struct kstat *st)
{
	uint64_t f;
	int i;

	spin_lock_irqsave(&uk_names_lock, &f);
	i = uk_find(path);
	if (i >= 0) {
		__builtin_memset(st, 0, sizeof(*st));
		st->st_mode = uk_names[i].mode;
	}
	spin_unlock_irqrestore(&uk_names_lock, f);
	return i >= 0 ? ST_OK : ST_NOT_FOUND;
}

int vfs_permission(const char *path, int want)
{
	(void)path;
	(void)want;
	return ST_OK;
}

int vfs_permission_parent(const char *path, int want)
{
	(void)path;
	(void)want;
	return ST_OK;
}
