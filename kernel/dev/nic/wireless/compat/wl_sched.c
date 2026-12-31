/* LikeOS wireless compat layer -- bottom-half bookkeeping, tasklets,
 * kernel threads, reader/writer and counting semaphores, the old sleep
 * idiom, and work queues with formatted names (see wl/spinlock.h and
 * wl/workqueue.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

volatile int wl_bh_count[MAX_CPUS];

/* ==========================================================================
 * Work queues
 * ========================================================================== */

struct workqueue_struct *wl_alloc_workqueue(unsigned int flags, int max_active,
					   const char *fmt, ...)
{
	char name[32];
	va_list ap;

	va_start(ap, fmt);
	wl_vsnprintf(name, sizeof(name), fmt, ap);
	va_end(ap);
	if (max_active <= 0)
		max_active = 0; /* the LikeOS default */
	/* The LikeOS function copies the name. */
	return (alloc_workqueue)(name, flags, max_active);
}

/* ==========================================================================
 * Tasklets
 * ========================================================================== */

static struct workqueue_struct *wl_tasklet_wq;
static struct workqueue_struct *wl_tasklet_hi_wq;

static struct workqueue_struct *wl_tasklet_queue(const struct tasklet_struct *t)
{
	struct workqueue_struct *wq = t->hi ? wl_tasklet_hi_wq : wl_tasklet_wq;

	return wq ? wq : system_highpri_wq;
}

static void wl_tasklet_work(struct work_struct *w)
{
	struct tasklet_struct *t = container_of(w, struct tasklet_struct, work);

	if (atomic_read(&t->count)) {
		/* Disabled: leave it scheduled; tasklet_enable runs it.
		 * Note the deferral, then look again, so that an enable
		 * between the two is not lost (exactly one of us clears
		 * the DEFER bit and runs it). */
		set_bit(TASKLET_STATE_DEFER, &t->state);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (atomic_read(&t->count) ||
		    !test_and_clear_bit(TASKLET_STATE_DEFER, &t->state))
			return;
	}
	set_bit(TASKLET_STATE_RUN, &t->state);
	/* Cleared before the callback: a schedule from now on runs it
	 * again (the work item is not pending while it runs). */
	if (!test_and_clear_bit(TASKLET_STATE_SCHED, &t->state))
		WARN_ON_ONCE(1);
	if (t->use_callback)
		t->callback(t);
	else
		t->func(t->data);
	clear_bit_unlock(TASKLET_STATE_RUN, &t->state);
}

void tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long),
		  unsigned long data)
{
	t->state = 0;
	atomic_set(&t->count, 0);
	t->use_callback = 0;
	t->hi = 0;
	t->func = func;
	t->data = data;
	INIT_WORK(&t->work, wl_tasklet_work);
}

void tasklet_setup(struct tasklet_struct *t,
		   void (*callback)(struct tasklet_struct *))
{
	t->state = 0;
	atomic_set(&t->count, 0);
	t->use_callback = 1;
	t->hi = 0;
	t->callback = callback;
	t->data = 0;
	INIT_WORK(&t->work, wl_tasklet_work);
}

static void wl_tasklet_queue_it(struct tasklet_struct *t, bool hi)
{
	if (test_and_set_bit(TASKLET_STATE_SCHED, &t->state))
		return;
	/* A statically declared tasklet: the scheduler that won the bit
	 * initialises its work item. */
	if (t->work.magic != WORK_INIT_MAGIC)
		INIT_WORK(&t->work, wl_tasklet_work);
	if (hi)
		t->hi = 1;
	queue_work(wl_tasklet_queue(t), &t->work);
}

void tasklet_schedule(struct tasklet_struct *t)
{
	wl_tasklet_queue_it(t, 0);
}

void tasklet_hi_schedule(struct tasklet_struct *t)
{
	wl_tasklet_queue_it(t, 1);
}

void tasklet_unlock_wait(struct tasklet_struct *t)
{
	unsigned long spins = 0;

	while (test_bit_acquire(TASKLET_STATE_RUN, &t->state)) {
		cpu_relax();
		if (++spins > 1000000 && preemptible()) {
			msleep(1);
			spins = 0;
		}
	}
}

void tasklet_disable_nosync(struct tasklet_struct *t)
{
	atomic_inc(&t->count);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void tasklet_disable(struct tasklet_struct *t)
{
	tasklet_disable_nosync(t);
	tasklet_unlock_wait(t);
}

void tasklet_enable(struct tasklet_struct *t)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (atomic_dec_and_test(&t->count) &&
	    test_and_clear_bit(TASKLET_STATE_DEFER, &t->state))
		queue_work(wl_tasklet_queue(t), &t->work);
}

void tasklet_kill(struct tasklet_struct *t)
{
	might_sleep();
	if (t->work.magic == WORK_INIT_MAGIC) {
		/* Let a pending run happen (as the conventional kill does),
		 * then make sure nothing is pending or running. */
		flush_work(&t->work);
		cancel_work_sync(&t->work);
	}
	clear_bit(TASKLET_STATE_DEFER, &t->state);
	clear_bit(TASKLET_STATE_SCHED, &t->state);
	tasklet_unlock_wait(t);
}

int wl_sched_init(void)
{
	if (!wl_tasklet_wq)
		wl_tasklet_wq = (alloc_workqueue)("wl_tasklet", WQ_HIGHPRI,
						  WQ_MAX_ACTIVE);
	if (!wl_tasklet_hi_wq)
		wl_tasklet_hi_wq = (alloc_workqueue)("wl_tasklet_hi",
						     WQ_HIGHPRI, WQ_MAX_ACTIVE);
	return wl_tasklet_wq && wl_tasklet_hi_wq ? 0 : -ENOMEM;
}

/* ==========================================================================
 * Kernel threads
 * ========================================================================== */

/* 32 KB: driver threads (mt76's workers, the MHI and qrtr threads) run
 * receive and transmit paths that reach into the 802.11 and IP stacks,
 * and the hard interrupts that come in meanwhile (with the block softirq
 * at their exit) nest on the same stack: there is no separate interrupt
 * stack. */
#define WL_KTHREAD_STACK (32 * 1024)

static struct task_struct *wl_kthreads;
static spinlock_t wl_kthread_lock = SPINLOCK_INIT("wl_kthread");

struct task_struct *wl_current_kthread(void)
{
	task_t *me = sched_current();
	struct task_struct *k;
	unsigned long flags;

	spin_lock_irqsave(&wl_kthread_lock, flags);
	for (k = wl_kthreads; k; k = k->next)
		if (k->task == me)
			break;
	spin_unlock_irqrestore(&wl_kthread_lock, flags);
	return k;
}

static void wl_kthread_main(void *arg)
{
	struct task_struct *k = arg;

	/* Created stopped: run once woken (or leave when stopped first). */
	wait_event(k->wait, __atomic_load_n(&k->started, __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&k->should_stop,
						    __ATOMIC_ACQUIRE));
	/* Stopped before it was ever woken: the function never runs. */
	k->ret = __atomic_load_n(&k->started, __ATOMIC_ACQUIRE) ?
			 k->fn(k->data) :
			 -EINTR;
	__atomic_store_n(&k->exited, 1, __ATOMIC_RELEASE);
	complete_all(&k->done);
	/* Returning ends the task; kthread_stop reaps the stack. */
}

struct task_struct *wl_kthread_create(int (*fn)(void *data), void *data,
				      const char *fmt, ...)
{
	struct task_struct *k;
	unsigned long flags;
	va_list ap;
	size_t i;

	might_sleep();
	k = wl_kmalloc(sizeof(*k), GFP_KERNEL | __GFP_ZERO);
	if (!k)
		return ERR_PTR(-ENOMEM);
	k->fn = fn;
	k->data = data;
	va_start(ap, fmt);
	wl_vsnprintf(k->comm, sizeof(k->comm), fmt, ap);
	va_end(ap);
	wq_head_init(&k->wait, "kthread");
	init_completion(&k->done);
	init_completion(&k->park_done);
	k->stack = mm_alloc_guarded_kstack(WL_KTHREAD_STACK);
	if (!k->stack) {
		wl_kfree(k);
		return ERR_PTR(-ENOMEM);
	}
	/* In the registry before the thread can look itself up. */
	spin_lock_irqsave(&wl_kthread_lock, flags);
	k->next = wl_kthreads;
	wl_kthreads = k;
	spin_unlock_irqrestore(&wl_kthread_lock, flags);
	k->task = sched_add_task(wl_kthread_main, k, k->stack,
				 WL_KTHREAD_STACK);
	if (!k->task) {
		struct task_struct **pp;

		spin_lock_irqsave(&wl_kthread_lock, flags);
		for (pp = &wl_kthreads; *pp; pp = &(*pp)->next)
			if (*pp == k) {
				*pp = k->next;
				break;
			}
		spin_unlock_irqrestore(&wl_kthread_lock, flags);
		mm_free_guarded_kstack(k->stack, WL_KTHREAD_STACK);
		wl_kfree(k);
		return ERR_PTR(-ENOMEM);
	}
	k->pid = k->task->id;
	k->task_id = (u32)k->task->id;
	for (i = 0; k->comm[i] && i < sizeof(k->task->comm) - 1; i++)
		k->task->comm[i] = k->comm[i];
	k->task->comm[i] = 0;
	return k;
}

int wake_up_process(struct task_struct *k)
{
	if (!k)
		return 0;
	__atomic_store_n(&k->started, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&k->woken, 1, __ATOMIC_RELEASE);
	wake_up(&k->wait);
	return 1;
}

bool kthread_should_stop(void)
{
	struct task_struct *k = wl_current_kthread();

	return k && __atomic_load_n(&k->should_stop, __ATOMIC_ACQUIRE);
}

bool kthread_should_park(void)
{
	struct task_struct *k = wl_current_kthread();

	return k && __atomic_load_n(&k->should_park, __ATOMIC_ACQUIRE);
}

void kthread_parkme(void)
{
	struct task_struct *k = wl_current_kthread();

	if (!k)
		return;
	/* Parked until unparked.  Every wake while the park request stands
	 * reports the thread parked again: a kthread_park() that follows a
	 * kthread_unpark() before this thread saw the unpark waits for a new
	 * report (it re-armed park_done), and the wake it sends must give it
	 * one, or both sides sleep for good (mt76_worker_disable() right
	 * after mt76_worker_enable() at every channel change). */
	for (;;) {
		if (!__atomic_load_n(&k->should_park, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&k->should_stop, __ATOMIC_ACQUIRE))
			break;
		__atomic_store_n(&k->parked, 1, __ATOMIC_RELEASE);
		complete(&k->park_done);
		wait_event(k->wait,
			   !__atomic_load_n(&k->should_park, __ATOMIC_ACQUIRE) ||
				   __atomic_load_n(&k->should_stop,
						   __ATOMIC_ACQUIRE) ||
				   __atomic_load_n(&k->woken, __ATOMIC_ACQUIRE));
		if (__atomic_load_n(&k->should_park, __ATOMIC_ACQUIRE))
			__atomic_store_n(&k->woken, 0, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&k->parked, 0, __ATOMIC_RELEASE);
}

int kthread_park(struct task_struct *k)
{
	might_sleep();
	if (!k || k->exited)
		return -ENOSYS;
	reinit_completion(&k->park_done);
	__atomic_store_n(&k->should_park, 1, __ATOMIC_RELEASE);
	wake_up_process(k);
	if (k != wl_current_kthread())
		wait_for_completion(&k->park_done);
	return 0;
}

void kthread_unpark(struct task_struct *k)
{
	if (!k)
		return;
	__atomic_store_n(&k->should_park, 0, __ATOMIC_RELEASE);
	wake_up(&k->wait);
}

int kthread_stop(struct task_struct *k)
{
	struct task_struct **pp;
	unsigned long flags;
	unsigned int waited = 0;
	int ret;

	might_sleep();
	if (IS_ERR_OR_NULL(k))
		return -EINVAL;
	__atomic_store_n(&k->should_stop, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&k->should_park, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&k->woken, 1, __ATOMIC_RELEASE);
	wake_up(&k->wait);
	wait_for_completion(&k->done);
	ret = k->ret;
	spin_lock_irqsave(&wl_kthread_lock, flags);
	for (pp = &wl_kthreads; *pp; pp = &(*pp)->next)
		if (*pp == k) {
			*pp = k->next;
			break;
		}
	spin_unlock_irqrestore(&wl_kthread_lock, flags);
	/* The task returned; its stack is free once the task is gone. */
	while (sched_find_task_by_id(k->task_id) != NULL && waited < 5000) {
		msleep(1);
		waited++;
	}
	if (waited < 5000)
		mm_free_guarded_kstack(k->stack, WL_KTHREAD_STACK);
	else
		kprintf("wifi: thread %s not reaped, stack kept\n", k->comm);
	wl_kfree(k);
	return ret;
}

long schedule_timeout(long timeout)
{
	struct task_struct *k = wl_current_kthread();
	long left;

	might_sleep();
	if (timeout < 0)
		timeout = 0;
	if (!k) {
		/* No waker can reach a thread that is not ours: sleep. */
		if (timeout == MAX_SCHEDULE_TIMEOUT)
			timeout = 1;
		if (timeout)
			msleep((unsigned int)min_t(long, timeout, 1000000));
		return 0;
	}
#define WL_KT_WAKE                                                       \
	(__atomic_load_n(&k->woken, __ATOMIC_ACQUIRE) ||                 \
	 __atomic_load_n(&k->should_stop, __ATOMIC_ACQUIRE) ||           \
	 __atomic_load_n(&k->should_park, __ATOMIC_ACQUIRE))
	if (timeout == MAX_SCHEDULE_TIMEOUT) {
		wait_event(k->wait, WL_KT_WAKE);
		left = MAX_SCHEDULE_TIMEOUT;
	} else {
		left = wait_event_timeout(k->wait, WL_KT_WAKE, timeout);
	}
#undef WL_KT_WAKE
	__atomic_store_n(&k->woken, 0, __ATOMIC_RELEASE);
	return left;
}

/* ==========================================================================
 * Reader/writer semaphores
 * ========================================================================== */

void wl_init_rwsem(struct rw_semaphore *s, const char *name)
{
	spinlock_init(&s->wait_lock, name);
	s->readers = 0;
	s->writer = 0;
	s->locked = 0;
	s->name = name;
	wq_head_init(&s->wait, name);
}

int down_read_trylock(struct rw_semaphore *s)
{
	unsigned long flags;
	int ok;

	spin_lock_irqsave(&s->wait_lock, flags);
	ok = !s->writer;
	if (ok) {
		s->readers++;
		s->locked = 1;
	}
	spin_unlock_irqrestore(&s->wait_lock, flags);
	return ok;
}

void down_read(struct rw_semaphore *s)
{
	might_sleep();
	wait_event(s->wait, down_read_trylock(s));
}

int down_read_interruptible(struct rw_semaphore *s)
{
	might_sleep();
	return wait_event_interruptible(s->wait, down_read_trylock(s));
}

void up_read(struct rw_semaphore *s)
{
	unsigned long flags;
	int last;

	spin_lock_irqsave(&s->wait_lock, flags);
	WARN_ON(s->readers <= 0);
	last = --s->readers == 0;
	if (last)
		s->locked = 0;
	spin_unlock_irqrestore(&s->wait_lock, flags);
	if (last)
		wake_up(&s->wait);
}

int down_write_trylock(struct rw_semaphore *s)
{
	unsigned long flags;
	int ok;

	spin_lock_irqsave(&s->wait_lock, flags);
	ok = !s->writer && !s->readers;
	if (ok) {
		s->writer = 1;
		s->locked = 1;
	}
	spin_unlock_irqrestore(&s->wait_lock, flags);
	return ok;
}

void down_write(struct rw_semaphore *s)
{
	might_sleep();
	wait_event(s->wait, down_write_trylock(s));
}

void up_write(struct rw_semaphore *s)
{
	unsigned long flags;

	spin_lock_irqsave(&s->wait_lock, flags);
	WARN_ON(!s->writer);
	s->writer = 0;
	s->locked = 0;
	spin_unlock_irqrestore(&s->wait_lock, flags);
	wake_up(&s->wait);
}

void downgrade_write(struct rw_semaphore *s)
{
	unsigned long flags;

	spin_lock_irqsave(&s->wait_lock, flags);
	WARN_ON(!s->writer);
	s->writer = 0;
	s->readers = 1;
	s->locked = 1;
	spin_unlock_irqrestore(&s->wait_lock, flags);
	wake_up(&s->wait);
}

/* ==========================================================================
 * Counting semaphores
 * ========================================================================== */

void sema_init(struct semaphore *sem, int val)
{
	spinlock_init(&sem->lock, "semaphore");
	sem->count = val;
	wq_head_init(&sem->wait, "semaphore");
}

int down_trylock(struct semaphore *sem)
{
	unsigned long flags;
	int busy;

	spin_lock_irqsave(&sem->lock, flags);
	busy = sem->count <= 0;
	if (!busy)
		sem->count--;
	spin_unlock_irqrestore(&sem->lock, flags);
	return busy;
}

void down(struct semaphore *sem)
{
	might_sleep();
	wait_event(sem->wait, !down_trylock(sem));
}

int down_interruptible(struct semaphore *sem)
{
	might_sleep();
	return wait_event_interruptible(sem->wait, !down_trylock(sem));
}

int down_killable(struct semaphore *sem)
{
	might_sleep();
	return (int)wait_event_killable(sem->wait, !down_trylock(sem));
}

int down_timeout(struct semaphore *sem, long jiffies_)
{
	might_sleep();
	return wait_event_timeout(sem->wait, !down_trylock(sem), jiffies_) ?
		       0 :
		       -ETIME;
}

void up(struct semaphore *sem)
{
	unsigned long flags;

	spin_lock_irqsave(&sem->lock, flags);
	sem->count++;
	spin_unlock_irqrestore(&sem->lock, flags);
	wake_up(&sem->wait);
}
