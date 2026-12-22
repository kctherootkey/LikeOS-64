/*
 * The vDSO, kernel side: the image's pages, the vvar page the time is
 * published in, and their place in every process.
 *
 * Both are ordinary pages, allocated once at boot and never freed, mapped
 * into each address space as pages the address space does not own (the
 * same entries a device mapping uses): a fork shares them, an unmap or an
 * exit only drops the entries.  The records describing them may never be
 * made writable.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/ke/vdso.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/percpu.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/bug.h>

extern const uint8_t vdso_image_start[];
extern const uint8_t vdso_image_end[];

/* The image may hold at most this many pages. */
#define VDSO_MAX_PAGES 8

_Static_assert(VDSO_SYS_GETTIMEOFDAY == SYS_GETTIMEOFDAY, "vDSO syscall");
_Static_assert(VDSO_SYS_TIME == SYS_TIME, "vDSO syscall");
_Static_assert(VDSO_SYS_CLOCK_GETTIME == SYS_CLOCK_GETTIME, "vDSO syscall");
_Static_assert(VDSO_SYS_CLOCK_GETRES == SYS_CLOCK_GETRES, "vDSO syscall");
_Static_assert(VDSO_SYS_GETCPU == SYS_GETCPU, "vDSO syscall");
_Static_assert(sizeof(struct vdso_data) <= 4096, "vvar page");

static uint64_t g_vvar_phys;
static struct vdso_data *g_vvar;
static uint64_t g_image_phys[VDSO_MAX_PAGES];
static unsigned g_image_pages;
static int g_vdso_ready;
/* Stands for the image in the region records (their device object). */
static int g_vdso_obj;

#define MSR_TSC_AUX 0xC0000103

/* Which instruction reads IA32_TSC_AUX here: VDSO_CPU_*. */
static uint32_t vdso_cpu_mode(void)
{
	uint32_t a, b, c, d;

	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(0), "c"(0));
	if (a >= 7) {
		__asm__ volatile("cpuid"
				 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
				 : "a"(7), "c"(0));
		if (c & (1U << 22))
			return VDSO_CPU_RDPID;
	}
	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(0x80000000U), "c"(0));
	if (a >= 0x80000001U) {
		__asm__ volatile("cpuid"
				 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
				 : "a"(0x80000001U), "c"(0));
		if (d & (1U << 27))
			return VDSO_CPU_RDTSCP;
	}
	return VDSO_CPU_SYSCALL;
}

void vdso_cpu_init(uint32_t cpu_id)
{
	if (vdso_cpu_mode() == VDSO_CPU_SYSCALL)
		return; /* no such register to program */
	__asm__ volatile("wrmsr"
			 :
			 : "c"(MSR_TSC_AUX), "a"(cpu_id), "d"(0));
}

void vdso_init(void)
{
	uint64_t len = (uint64_t)(vdso_image_end - vdso_image_start);
	unsigned n = (unsigned)((len + PAGE_SIZE - 1) / PAGE_SIZE);

	if (g_vdso_ready)
		return;
	if (!len || n > VDSO_MAX_PAGES) {
		WARN_ON_ONCE(1); /* image missing or larger than its window */
		return;
	}
	g_vvar_phys = mm_allocate_physical_page();
	if (!g_vvar_phys)
		return;
	mm_memset(phys_to_virt(g_vvar_phys), 0, PAGE_SIZE);
	for (unsigned i = 0; i < n; i++) {
		uint64_t p = mm_allocate_physical_page();
		uint64_t off = (uint64_t)i * PAGE_SIZE;
		uint64_t cnt = len - off < PAGE_SIZE ? len - off : PAGE_SIZE;
		uint8_t *dst;

		if (!p) {
			/* Kept for good either way: nothing maps them yet. */
			WARN_ON_ONCE(1);
			return;
		}
		dst = (uint8_t *)phys_to_virt(p);
		mm_memset(dst, 0, PAGE_SIZE);
		mm_memcpy(dst, vdso_image_start + off, cnt);
		g_image_phys[i] = p;
	}
	g_image_pages = n;
	g_vvar = (struct vdso_data *)phys_to_virt(g_vvar_phys);
	/* Every query takes the system call until the clock is published. */
	g_vvar->t.fallback = 1;
	g_vvar->t.cpu_mode = vdso_cpu_mode();
	__atomic_store_n(&g_vdso_ready, 1, __ATOMIC_RELEASE);
	timer_vvar_refresh();
}

bool vdso_available(void)
{
	return __atomic_load_n(&g_vdso_ready, __ATOMIC_ACQUIRE) != 0;
}

void vdso_publish_time(const struct vdso_time *t)
{
	uint32_t mode;

	if (!vdso_available())
		return;
	mode = g_vvar->t.cpu_mode;
	vdso_write_begin(g_vvar);
	g_vvar->t = *t;
	g_vvar->t.cpu_mode = mode;
	vdso_write_end(g_vvar);
}

/* The page behind index `index' of the vDSO's records: 0 is the vvar
 * page, the image's pages follow. */
static uint64_t vdso_fault_page(void *obj, uint64_t index)
{
	(void)obj;
	if (index == 0)
		return g_vvar_phys;
	if (index - 1 < g_image_pages)
		return g_image_phys[index - 1];
	return 0;
}

const char *vdso_region_name(const void *dev_obj, uint64_t start)
{
	if (dev_obj != &g_vdso_obj)
		return NULL;
	if (start == VDSO_VVAR_VA)
		return "[vvar]";
	return "[vdso]";
}

/* One record of the vDSO's: `len' bytes at `va', from page `first' of
 * the series vdso_fault_page() numbers. */
static int vdso_add_region(task_t *t, uint64_t va, uint64_t len, uint64_t prot,
			   uint64_t first)
{
	if (task_register_lazy_region(t, va, len, prot, NULL, 0) != 0)
		return -1;
	for (uint32_t i = 0; i < t->mmap_capacity; i++) {
		mmap_region_t *r = &t->mmap_regions[i];

		if (!r->in_use || r->start != va || r->length != len ||
		    !r->lazy || r->file)
			continue;
		r->flags = MAP_PRIVATE;
		r->offset = first * PAGE_SIZE;
		r->device = true;
		r->device_phys = 0;
		r->dev_obj = &g_vdso_obj;
		r->dev_get = NULL;
		r->dev_put = NULL;
		r->dev_dirty = NULL;
		r->dev_fault = vdso_fault_page;
		r->dev_pte_extra = 0;
		r->no_write = true;
		return 0;
	}
	WARN_ON_ONCE(1); /* the record just made is not there */
	return -1;
}

int vdso_map(task_t *t)
{
	if (!t || !vdso_available())
		return -1;
	if (vdso_add_region(t, VDSO_VVAR_VA, PAGE_SIZE, PROT_READ, 0) != 0)
		return -1;
	return vdso_add_region(t, VDSO_IMAGE_VA,
			       (uint64_t)g_image_pages * PAGE_SIZE,
			       PROT_READ | PROT_EXEC, 1);
}
