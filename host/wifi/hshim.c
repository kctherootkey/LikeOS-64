/* Kernel-side host shims of the wireless compat layer harness (see
 * host/wifi/prelude.h): simulated CPUs and their preemption gates, the
 * physical page arena, completions, the fake-tick timer wheel, firmware
 * files, random numbers, the RCU platform hooks.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/ke/completion.h>
#include <kernel/ke/firmware.h>
#include <kernel/hal/pci.h>
#include <kernel/net/net_timer.h>

struct wl_host_percpu wl_host_percpu_area;

/* ---- simulated CPUs ---- */
static __thread int t_sim_cpu = -1;
__thread int t_gate_depth;
__thread int t_gate_cpu;
static volatile int g_next_cpu;
static volatile int g_gate[WL_HOST_CPUS];

int h_sim_cpu(void)
{
	if (t_sim_cpu < 0)
		t_sim_cpu = __atomic_fetch_add(&g_next_cpu, 1, __ATOMIC_RELAXED) %
			    WL_HOST_CPUS;
	return t_sim_cpu;
}

void h_set_sim_cpu(int cpu)
{
	if (t_gate_depth)
		test_bug("CPU change with the gate up", __FILE__, __LINE__,
			 __func__);
	t_sim_cpu = cpu % WL_HOST_CPUS;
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

int sched_need_resched(void)
{
	return 0;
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

	if (!t)
		return NULL;
	t->entry = entry;
	t->arg = arg;
	t->cpu = cpu;
	return sched_add_task(cpu_trampoline, t, stack, size);
}

/* RCU hooks (kernel/ke/rcu.c). */
unsigned int rcu_host_ncpus(void)
{
	return WL_HOST_CPUS;
}

int rcu_host_cpu_present(unsigned int cpu)
{
	return cpu < WL_HOST_CPUS;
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

/* ---- strings ---- */
char *kstrcpy(char *d, const char *s)
{
	char *r = d;

	while ((*d++ = *s++))
		;
	return r;
}

char *kstrncpy(char *d, const char *s, size_t n)
{
	size_t i = 0;

	for (; i < n && s[i]; i++)
		d[i] = s[i];
	for (; i < n; i++)
		d[i] = 0;
	return d;
}

/* ---- mutex additions ---- */
int mutex_lock_interruptible(struct mutex *m)
{
	mutex_lock(m);
	return 0;
}

void mutex_destroy(struct mutex *m)
{
	if (m->locked)
		test_bug("mutex_destroy of a held mutex", __FILE__, __LINE__,
			 m->name);
}

/* ---- completions ---- */
void init_completion(struct completion *x)
{
	x->done = 0;
}

void reinit_completion(struct completion *x)
{
	x->done = 0;
}

void complete(struct completion *x)
{
	uint32_t d = __atomic_load_n(&x->done, __ATOMIC_ACQUIRE);

	while (d != COMPLETION_DONE_ALL &&
	       !__atomic_compare_exchange_n(&x->done, &d, d + 1, 0,
					    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		;
	h_wq_wake();
}

void complete_all(struct completion *x)
{
	__atomic_store_n(&x->done, COMPLETION_DONE_ALL, __ATOMIC_RELEASE);
	h_wq_wake();
}

int try_wait_for_completion(struct completion *x)
{
	uint32_t d = __atomic_load_n(&x->done, __ATOMIC_ACQUIRE);

	for (;;) {
		if (d == 0)
			return 0;
		if (d == COMPLETION_DONE_ALL)
			return 1;
		if (__atomic_compare_exchange_n(&x->done, &d, d - 1, 0,
						__ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			return 1;
	}
}

int completion_done(struct completion *x)
{
	return __atomic_load_n(&x->done, __ATOMIC_ACQUIRE) != 0;
}

void wait_for_completion(struct completion *x)
{
	wait_event(x->wait, try_wait_for_completion(x));
}

long wait_for_completion_timeout(struct completion *x, long timeout_ms)
{
	return wait_event_timeout(x->wait, try_wait_for_completion(x),
				  timeout_ms);
}

int wait_for_completion_interruptible(struct completion *x)
{
	wait_for_completion(x);
	return 0;
}

long wait_for_completion_interruptible_timeout(struct completion *x,
					       long timeout_ms)
{
	return wait_for_completion_timeout(x, timeout_ms);
}

int wait_for_completion_killable(struct completion *x)
{
	wait_for_completion(x);
	return 0;
}

/* ---- physical memory arena ---- */
unsigned long wl_host_arena;
static unsigned char g_page_used[WL_HOST_PHYS_PAGES];
static spinlock_t g_page_lock = SPINLOCK_INIT("host_pages");
static size_t g_pages_in_use;

static void arena_init(void)
{
	if (!wl_host_arena) {
		unsigned long raw = (unsigned long)h_calloc(
			(unsigned long)WL_HOST_PHYS_PAGES + 1, PAGE_SIZE);

		if (!raw)
			h_abort();
		wl_host_arena = (raw + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	}
}

/* Tests of narrow DMA masks: the ordinary allocation then serves the
 * highest free run (as the kernel's next fit can, far above a 30-bit
 * device's reach); the mask-limited one always searches from the bottom. */
int wl_host_alloc_top_down;

static uint64_t arena_alloc(size_t n, size_t align, size_t limit_pages,
			    bool top_down)
{
	uint64_t flags, phys = 0;

	/* the alignment is of the physical address (page 0 of the arena is
	 * WL_HOST_PHYS_FIRST, itself aligned to 256 pages only) */
	size_t base = (size_t)(WL_HOST_PHYS_FIRST / PAGE_SIZE), first, last;

	arena_init();
	if (!n || !align || (align & (align - 1)) || n > limit_pages)
		return 0;
	first = (align - base % align) % align;
	if (first + n > limit_pages)
		return 0;
	last = ((limit_pages - n + base) & ~(align - 1)) - base;
	spin_lock_irqsave(&g_page_lock, &flags);
	for (size_t s = 0; first + s <= last; s += align) {
		size_t i = top_down ? last - s : first + s;
		size_t k = 0;

		while (k < n && !g_page_used[i + k])
			k++;
		if (k == n) {
			for (k = 0; k < n; k++)
				g_page_used[i + k] = 1;
			g_pages_in_use += n;
			phys = WL_HOST_PHYS_FIRST + i * PAGE_SIZE;
			break;
		}
	}
	spin_unlock_irqrestore(&g_page_lock, flags);
	return phys;
}

uint64_t mm_allocate_contiguous_pages_aligned(size_t n, size_t align)
{
	return arena_alloc(n, align, WL_HOST_PHYS_PAGES,
			   wl_host_alloc_top_down != 0);
}

uint64_t mm_allocate_contiguous_pages_below(size_t n, size_t align,
					    uint64_t max_phys)
{
	uint64_t top;

	if (max_phys < WL_HOST_PHYS_FIRST)
		return 0;
	top = (max_phys - WL_HOST_PHYS_FIRST + 1) / PAGE_SIZE;
	if (top > WL_HOST_PHYS_PAGES)
		top = WL_HOST_PHYS_PAGES;
	return arena_alloc(n, align, (size_t)top, false);
}

uint64_t mm_allocate_contiguous_pages(size_t n)
{
	return mm_allocate_contiguous_pages_aligned(n, 1);
}

void mm_free_contiguous_pages(uint64_t phys, size_t n)
{
	uint64_t flags;
	size_t first = (size_t)((phys - WL_HOST_PHYS_FIRST) / PAGE_SIZE);

	if (phys < WL_HOST_PHYS_FIRST || first + n > WL_HOST_PHYS_PAGES)
		test_bug("free of pages outside the arena", __FILE__, __LINE__,
			 __func__);
	spin_lock_irqsave(&g_page_lock, &flags);
	for (size_t k = 0; k < n; k++) {
		if (!g_page_used[first + k])
			test_bug("double free of a page", __FILE__, __LINE__,
				 __func__);
		g_page_used[first + k] = 0;
	}
	g_pages_in_use -= n;
	spin_unlock_irqrestore(&g_page_lock, flags);
}

size_t wl_host_pages_in_use(void)
{
	return g_pages_in_use;
}

uint64_t mm_get_physical_address(uint64_t vaddr)
{
	if (is_direct_map_addr(vaddr))
		return vaddr - PHYS_MAP_BASE;
	return 0; /* a host heap pointer: no physical address */
}

uint64_t mm_map_mmio_flags(uint64_t phys, size_t pages, int attr)
{
	(void)pages;
	(void)attr;
	return phys;
}

void mm_unmap_mmio(uint64_t virt, size_t pages)
{
	(void)virt;
	(void)pages;
}

/* ---- firmware files ---- */
struct fwfile {
	char name[96];
	unsigned char *data;
	size_t len;
};
#define NFW 16
static struct fwfile g_fw[NFW];
struct vfs_file {
	struct fwfile *f;
	long pos;
};

static struct fwfile *fw_find(const char *path)
{
	const char *pre = FIRMWARE_DIR "/";
	size_t pl = kstrlen(pre);

	if (kstrncmp(path, pre, pl))
		return NULL;
	for (int i = 0; i < NFW; i++)
		if (g_fw[i].data && !kstrcmp(g_fw[i].name, path + pl))
			return &g_fw[i];
	return NULL;
}

void wl_host_fw_set(const char *name, const void *data, size_t len)
{
	for (int i = 0; i < NFW; i++) {
		if (g_fw[i].data && !kstrcmp(g_fw[i].name, name)) {
			kfree(g_fw[i].data);
			g_fw[i].data = NULL;
		}
	}
	if (!data)
		return;
	for (int i = 0; i < NFW; i++) {
		if (!g_fw[i].data) {
			ksnprintf(g_fw[i].name, sizeof(g_fw[i].name), "%s", name);
			g_fw[i].data = kalloc(len ? len : 1);
			kmemcpy(g_fw[i].data, data, len);
			g_fw[i].len = len;
			return;
		}
	}
	h_abort();
}

int vfs_stat(const char *path, struct kstat *st)
{
	struct fwfile *f = fw_find(path);

	if (!f)
		return ST_NOT_FOUND;
	kmemset(st, 0, sizeof(*st));
	st->st_size = f->len;
	return ST_OK;
}

int vfs_open(const char *path, int flags, vfs_file_t **out)
{
	struct fwfile *f = fw_find(path);
	struct vfs_file *vf;

	(void)flags;
	if (!f)
		return ST_NOT_FOUND;
	vf = kalloc(sizeof(*vf));
	vf->f = f;
	vf->pos = 0;
	*out = vf;
	return ST_OK;
}

long vfs_read(vfs_file_t *vf, void *buf, long bytes)
{
	long left = (long)vf->f->len - vf->pos;

	if (bytes > left)
		bytes = left;
	/* small reads, as a filesystem may return */
	if (bytes > 4096)
		bytes = 4096;
	kmemcpy(buf, vf->f->data + vf->pos, (size_t)bytes);
	vf->pos += bytes;
	return bytes;
}

int vfs_close(vfs_file_t *vf)
{
	kfree(vf);
	return ST_OK;
}

/* ---- the timer wheel on a fake tick ---- */
static uint64_t g_tick = 1000;
static net_timer_t *g_timers;
static net_timer_t *volatile g_running;
static spinlock_t g_wheel_lock = SPINLOCK_INIT("host_wheel");

uint64_t timer_ticks(void)
{
	return __atomic_load_n(&g_tick, __ATOMIC_ACQUIRE);
}

uint64_t timer_ms_to_ticks(uint64_t ms)
{
	return (ms + 9) / 10; /* 100 Hz */
}

uint64_t timer_get_realtime_ns(void)
{
	return h_now_ns();
}

static void wheel_unlink_locked(net_timer_t *t)
{
	if (!t->pending)
		return;
	*t->pprev = t->next;
	if (t->next)
		t->next->pprev = t->pprev;
	t->next = NULL;
	t->pprev = NULL;
	__atomic_store_n(&t->pending, 0, __ATOMIC_RELEASE);
}

void net_timer_setup(net_timer_t *t, net_timer_fn_t fn)
{
	kmemset(t, 0, sizeof(*t));
	t->fn = fn;
}

int net_timer_mod(net_timer_t *t, uint64_t expires)
{
	uint64_t flags;
	int was;

	spin_lock_irqsave(&g_wheel_lock, &flags);
	was = t->pending;
	wheel_unlink_locked(t);
	t->expires = expires;
	t->next = g_timers;
	if (g_timers)
		g_timers->pprev = &t->next;
	t->pprev = &g_timers;
	g_timers = t;
	__atomic_store_n(&t->pending, 1, __ATOMIC_RELEASE);
	spin_unlock_irqrestore(&g_wheel_lock, flags);
	return was;
}

int net_timer_del(net_timer_t *t)
{
	uint64_t flags;
	int was;

	spin_lock_irqsave(&g_wheel_lock, &flags);
	was = t->pending;
	wheel_unlink_locked(t);
	spin_unlock_irqrestore(&g_wheel_lock, flags);
	return was;
}

int net_timer_del_sync(net_timer_t *t)
{
	int was = net_timer_del(t);

	while (g_running == t)
		h_yield();
	return was;
}

void wl_host_tick(uint64_t n)
{
	__atomic_fetch_add(&g_tick, n, __ATOMIC_ACQ_REL);
	for (;;) {
		net_timer_t *due = NULL;
		uint64_t flags;

		spin_lock_irqsave(&g_wheel_lock, &flags);
		for (net_timer_t *t = g_timers; t; t = t->next)
			if (t->expires <= g_tick) {
				due = t;
				break;
			}
		if (due) {
			wheel_unlink_locked(due);
			g_running = due;
		}
		spin_unlock_irqrestore(&g_wheel_lock, flags);
		if (!due)
			break;
		due->fn(due);
		g_running = NULL;
	}
}

/* ---- random ---- */
static uint64_t g_rand = 0x9E3779B97F4A7C15ULL;

uint64_t random_u64(void)
{
	uint64_t x = __atomic_load_n(&g_rand, __ATOMIC_RELAXED), n;

	do {
		n = x;
		n ^= n << 13;
		n ^= n >> 7;
		n ^= n << 17;
	} while (!__atomic_compare_exchange_n(&g_rand, &x, n, 0,
					      __ATOMIC_RELAXED,
					      __ATOMIC_RELAXED));
	return n;
}

uint32_t random_u32(void)
{
	return (uint32_t)(random_u64() >> 16);
}

int random_get_bytes(void *buf, size_t len, int blocking)
{
	unsigned char *b = buf;

	(void)blocking;
	for (size_t i = 0; i < len; i++)
		b[i] = (unsigned char)random_u32();
	return (int)len;
}

/* Asked for by kernel/io/pointer.c once it has a key; pointer_init() never
 * runs here, so a plain %p prints its placeholder. */
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len)
{
	(void)key;
	(void)data;
	(void)len;
	test_bug("siphash_2_4 without a key", __FILE__, __LINE__, __func__);
}

void random_add_entropy(const void *data, size_t len)
{
	(void)data;
	(void)len;
}

/* ---- /sys driver_error (kernel/fs/sysfs.c): nothing is shown here ---- */
int sysfs_pci_set_driver_error(const pci_device_t *dev, const char *driver,
			       int err, const char *text)
{
	(void)dev;
	(void)driver;
	(void)err;
	(void)text;
	return 0;
}

int sysfs_pci_clear_driver_error_prefix(const pci_device_t *dev,
					const char *driver, const char *text)
{
	(void)dev;
	(void)driver;
	(void)text;
	return 0;
}
