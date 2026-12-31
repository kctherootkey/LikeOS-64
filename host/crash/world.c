/*
 * The memory of a kernel that crashes: see world.h.  Compiled with the
 * kernel's own headers, so that its structures are what the kernel takes them
 * for.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/fs/pseudofs.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/rwsem.h>
#define WORLD_KERNEL
#include "world.h"

_Static_assert(STACK_BYTES == KERNEL_STACK_SIZE, "world.h has another stack");

void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
size_t strlen(const char *);
void *malloc(size_t);
void *realloc(void *, size_t);
void free(void *);
int rand(void);
int mprotect(void *, size_t, int);

uint64_t kernel_root;
uint64_t percpu_of[CPUS], kstack_of[CPUS], entry_of[CPUS];
void *task_of[CPUS];
struct module modules[16];
unsigned int n_modules;

static uint64_t pool = POOL_PHYS;

static void *seen(uint64_t phys)
{
	return (void *)(PHYSMAP + phys);
}

uint64_t phys_pages(unsigned int n)
{
	uint64_t at = pool;

	pool += (uint64_t)n * PAGE_SIZE;
	if (pool > PHYS_BYTES)
		die("the test needs more memory than it gave itself");
	return at;
}

void phys_reset(uint64_t from)
{
	mprotect(seen(from), pool - from, 3);
	memset(seen(from), 0, pool - from);
	for (uint64_t at = from; at < pool; at += PAGE_SIZE)
		map_page(kernel_root, PHYSMAP + at,
			 at | P_PRESENT | P_WRITE | P_NX);
	pool = from;
}

static void *memory(uint64_t bytes)
{
	return seen(phys_pages((unsigned int)((bytes + PAGE_SIZE - 1) /
					      PAGE_SIZE)));
}

/* An allocation whose neighbours on both sides are not there. */
static void *guarded_memory(uint64_t bytes)
{
	uint64_t n = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
	uint8_t *at = memory((n + 2) * PAGE_SIZE);

	for (int end = 0; end < 2; end++) {
		uint8_t *guard = at + end * (n + 1) * PAGE_SIZE;

		*page_entry(kernel_root, (uint64_t)guard) = 0;
		mprotect(guard, PAGE_SIZE, 0);
	}
	return at + PAGE_SIZE;
}

/* The stacks of cpu_area.h with the pages below them that are not there. */
static uint64_t entry_area(uint32_t cpu)
{
	uint64_t at = (uint64_t)memory(2 * CPU_ENTRY_SIZE);

	at = (at + CPU_ENTRY_SIZE - 1) & ~(CPU_ENTRY_SIZE - 1ULL);
	for (int i = 0; i < CPU_ENTRY_ISTS; i++) {
		uint64_t stack = at + CPU_ENTRY_IST(i);

		*(uint64_t *)(stack + IST_STACK_START) = cpu + 1ULL;
		*page_entry(kernel_root, stack - PAGE_SIZE) = 0;
		mprotect((void *)(stack - PAGE_SIZE), PAGE_SIZE, 0);
	}
	return at;
}

static uint64_t *walk(uint64_t root, uint64_t va, int make)
{
	uint64_t *table = seen(root);

	for (int shift = 39; shift > 12; shift -= 9) {
		uint64_t *e = &table[(va >> shift) & 511];

		if (!(*e & P_PRESENT)) {
			if (!make)
				return NULL;
			*e = phys_pages(1) | P_PRESENT | P_WRITE | P_USER;
		}
		table = seen(*e & PTE_ADDR_MASK);
	}
	return &table[(va >> 12) & 511];
}

void map_page(uint64_t root, uint64_t va, uint64_t entry)
{
	*walk(root, va, 1) = entry;
}

uint64_t *page_entry(uint64_t root, uint64_t va)
{
	return walk(root, va, 0);
}

#define VAR(type, name) (*(type *)sym(name))

void world_init(uint64_t image, uint64_t image_bytes)
{
	task_t *last = NULL;

	kernel_root = phys_pages(1);
	for (uint64_t at = 0; at < PHYS_BYTES; at += PAGE_SIZE)
		map_page(kernel_root, PHYSMAP + at,
			 at | P_PRESENT | P_WRITE | P_NX);
	for (uint64_t at = 0; at < image_bytes; at += PAGE_SIZE)
		map_page(kernel_root, image + at,
			 (IMAGE_PHYS + at) | P_PRESENT | P_WRITE);

	for (int i = 0; i < CPUS; i++) {
		percpu_t *p = memory(sizeof(*p));
		task_t *t = memory(sizeof(*t));
		uint8_t *stack = guarded_memory(STACK_BYTES);

		percpu_of[i] = (uint64_t)p;
		task_of[i] = t;
		kstack_of[i] = (uint64_t)stack;
		p->self = p;
		p->stack_canary = 0x5AFE00 + (uint64_t)i;
		p->cpu_id = (uint32_t)i;
		p->apic_id = (uint32_t)i * 2;
		p->current_task = t;
		p->current_syscall_nr = -1;
		p->kernel_stack_top = (uint64_t)stack + STACK_BYTES;
		t->id = t->tgid = 40 + i;
		t->thread_group_next = t;
		t->state = TASK_RUNNING;
		t->on_cpu = (uint32_t)i;
		t->pml4 = seen(kernel_root);
		t->kthread_stack = (uint64_t)stack;
		t->kthread_stack_size = STACK_BYTES;
		memcpy(t->comm, "kworker", 8);
		t->next = last;
		last = t;
		((percpu_t **)sym("g_percpu_ptrs"))[i] = p;
		entry_of[i] = entry_area((uint32_t)i);
		/* struct cpu_area: percpu, entry, gdt */
		((uint64_t (*)[3])sym("cpu_areas"))[i][0] = (uint64_t)p;
		((uint64_t (*)[3])sym("cpu_areas"))[i][1] = entry_of[i];
	}
	VAR(task_t *, "g_task_list_head") = last;
	VAR(int, "g_cpus_online") = CPUS;
	VAR(int, "g_percpu_ready") = 1;
	VAR(int, "g_smp_initialized") = 1;
	VAR(uint32_t, "g_smp_up_mode") = 0;
	VAR(uint64_t, "g_direct_map_bytes") = PHYS_BYTES;
	VAR(uint64_t, "g_direct_map_limit") = PHYS_BYTES;
	memset((void *)sym("g_klog_buffer"), 0, 4096);
}

int preempt_count_of(int cpu)
{
	percpu_t *p = (percpu_t *)percpu_of[cpu];

	return p->preempt_count + p->interrupt_nesting;
}

void task_entry(int cpu, uint64_t function, uint64_t arg)
{
	task_t *t = task_of[cpu];

	t->entry = (task_entry_t)function;
	t->arg = (void *)arg;
}

void task_syscall(int cpu, int nr)
{
	((percpu_t *)percpu_of[cpu])->current_syscall_nr = nr;
}

void task_ids(int cpu, uint32_t uid, uint32_t euid, uint32_t gid,
	      uint32_t egid)
{
	cred_t *c = &((task_t *)task_of[cpu])->cred;

	c->uid = c->suid = uid;
	c->euid = euid;
	c->gid = c->sgid = gid;
	c->egid = egid;
}

void task_blocked(int cpu, uint64_t at)
{
	task_t *t = task_of[cpu];

	t->state = TASK_BLOCKED;
	t->wchan_rip = at;
}

/* ---- files a function writes ---- */

void file_of(uint64_t node, struct shown *f)
{
	struct pfs_node *n = (void *)node, *up[16];
	int depth = 0;
	size_t at = strlen(n->fs->mount);

	memset(f, 0, sizeof(*f));
	f->show = (uint64_t)n->show;
	f->store = (uint64_t)n->store;
	f->mode = n->mode;
	f->node = node;
	for (; n->parent && depth < 16; n = n->parent)
		up[depth++] = n;
	memcpy(f->path, n->fs->mount, at);
	while (depth-- && at < 60) {
		f->path[at++] = '/';
		memcpy(f->path + at, up[depth]->name, strlen(up[depth]->name));
		at += strlen(up[depth]->name);
	}
}

static unsigned int below(struct pfs_node *dir, struct shown *list,
			  unsigned int n, unsigned int room)
{
	for (struct pfs_node *c = dir->children; c; c = c->sibling) {
		if (c->type == PFS_FILE && c->show && n < room)
			file_of((uint64_t)c, &list[n++]);
		n = below(c, list, n, room);
	}
	return n;
}

unsigned int files_of(const char *fs, struct shown *list, unsigned int room)
{
	return below(&((struct pfs *)sym(fs))->root, list, 0, room);
}

/* ---- processes ---- */

uint32_t process_slots = 1024;
static uint32_t n_regions;
static mmap_region_t *slots;

void process_init(int cpu, const char *name, void *tty)
{
	task_t *t = task_of[cpu];
	uint64_t root = phys_pages(1);

	/* the kernel's part is the same in all */
	memcpy(seen(root), seen(kernel_root), PAGE_SIZE);
	t->pml4 = seen(root);
	t->privilege = TASK_USER;
	t->kernel_stack_base = (void *)kstack_of[cpu];
	t->kernel_stack_top = kstack_of[cpu] + STACK_BYTES;
	t->kthread_stack = 0;
	t->kthread_stack_size = 0;
	t->ctty = tty;
	memset(t->comm, 0, sizeof(t->comm));
	memcpy(t->comm, name, strlen(name));
	t->dumpable = 1;
	slots = guarded_memory(process_slots * sizeof(mmap_region_t));
	n_regions = 0;
	t->mmap_regions = slots;
	t->mmap_capacity = process_slots;
	t->mmap_lock.owner = (uint64_t)-1;
	((void (*)(task_t *))sym("mm_regions_reset"))(t);
}

static mmap_region_t *region(int cpu, uint64_t start, uint64_t bytes, int prot)
{
	task_t *t = task_of[cpu];
	/* (from both ends, so that the order is not that of the addresses) */
	uint32_t n = n_regions & 1 ? process_slots - n_regions / 2 - 1 :
				     n_regions / 2;
	mmap_region_t *r = &t->mmap_regions[n];

	n_regions++;
	memset(r, 0, sizeof(*r));
	r->start = start;
	r->length = bytes;
	r->prot = (uint64_t)prot;
	r->fd = -1;
	return r;
}

static void insert(int cpu, mmap_region_t *r)
{
	task_t *t = task_of[cpu];

	t->mmap_tree.claimed = (uint16_t)mm_region_ref(t, r);
	((void (*)(task_t *, mmap_region_t *))sym("mm_region_insert"))(t, r);
}

struct ehdr {
	uint8_t ident[16];
	uint16_t type, machine;
	uint32_t version;
	uint64_t entry, phoff, shoff;
	uint32_t flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct phdr {
	uint32_t type, flags;
	uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

static int after_call(const uint8_t *p)
{
	int mod, rm, len;

	if (p[-5] == 0xe8)
		return 1;
	for (int n = 2; n <= 7; n++) {
		if (p[-n] != 0xff || (p[1 - n] >> 3 & 7) != 2)
			continue;
		mod = p[1 - n] >> 6;
		rm = p[1 - n] & 7;
		len = 2 + (mod == 1 ? 1 : mod == 2 ? 4 : 0);
		if (mod != 3 && rm == 4)
			len += 1 + (mod == 0 && n > 2 && (p[2 - n] & 7) == 5 ?
					    4 :
					    0);
		else if (mod == 0 && rm == 5)
			len += 4;
		if (len == n)
			return 1;
	}
	return 0;
}

struct module *process_load(int cpu, const char *path, const char *file,
			    uint64_t bias, unsigned int present)
{
	struct module *m = &modules[n_modules++];
	uint64_t size, root = process_root(cpu);
	uint8_t *data = slurp(file, &size);
	const struct ehdr *h = (void *)data;
	const struct phdr *p = (void *)(data + h->phoff);
	vfs_file_t *f = memory(sizeof(*f));
	unsigned int room = 0;
	int first = 1;

	f->refcount = 1;
	f->at_path = (char *)memory(strlen(path) + 1);
	memcpy(f->at_path, path, strlen(path) + 1);
	m->path = path;
	m->file = file;
	m->bias = bias;
	m->start = ~0ULL;
	for (int i = 0; i < h->phnum; i++) {
		uint64_t from, end, mem;
		mmap_region_t *r;
		int prot;

		if (p[i].type != 1)
			continue;
		from = bias + (p[i].vaddr & ~0xFFFULL);
		end = PAGE_ALIGN(bias + p[i].vaddr + p[i].filesz);
		mem = PAGE_ALIGN(bias + p[i].vaddr + p[i].memsz);
		prot = (p[i].flags & 4 ? PROT_READ : 0) |
		       (p[i].flags & 2 ? PROT_WRITE : 0) |
		       (p[i].flags & 1 ? PROT_EXEC : 0);
		if (from < m->start)
			m->start = from;
		m->end = mem;
		if (end == from) { /* nothing in the file */
			insert(cpu, region(cpu, from, mem - from, prot));
			continue;
		}
		r = region(cpu, from, end - from, prot);
		r->file = f;
		r->lazy = 1;
		r->offset = p[i].offset & ~0xFFFULL;
		insert(cpu, r);
		if (mem > end)
			insert(cpu, region(cpu, end, mem - end, prot));
		for (uint64_t at = from; at < end; at += PAGE_SIZE) {
			uint64_t off = r->offset + (at - from);
			uint64_t n = off + PAGE_SIZE > size ? size - off :
							      PAGE_SIZE;
			uint64_t phys;

			if (!first && (unsigned int)rand() % 100 >= present)
				continue;
			first = 0;
			phys = phys_pages(1);
			memcpy(seen(phys), data + off, n);
			map_page(root, at,
				 phys | P_PRESENT | P_USER |
					 (prot & PROT_WRITE ? P_WRITE : 0) |
					 (prot & PROT_EXEC ? 0 : P_NX));
		}
		if (!(p[i].flags & 1))
			continue;
		for (uint64_t at = p[i].offset + 7;
		     at < p[i].offset + p[i].filesz; at++) {
			uint64_t here = at - p[i].offset + p[i].vaddr;
			uint64_t to = here + (uint64_t)*(int32_t *)(data + at - 4);

			if (!after_call(data + at) ||
			    (data[at - 5] == 0xe8 &&
			     (to < p[i].vaddr ||
			      to >= p[i].vaddr + p[i].filesz)))
				continue;
			if (m->n_calls == room) {
				room = room ? 2 * room : 1024;
				m->calls = realloc(m->calls, room * 8);
			}
			m->calls[m->n_calls++] = here;
		}
	}
	free(data);
	return m;
}

void process_vdso(int cpu, uint64_t at)
{
	uint64_t image = sym("vdso_image_start"),
		 bytes = PAGE_ALIGN(sym("vdso_image_end") - image);

	for (int i = 0; i < 2; i++) {
		mmap_region_t *r = region(cpu, at + (i ? PAGE_SIZE : 0),
					  i ? bytes : PAGE_SIZE,
					  i ? PROT_READ | PROT_EXEC :
					      PROT_READ);

		r->offset = i ? PAGE_SIZE : 0;
		r->device = 1;
		r->dev_obj = (void *)sym("g_vdso_obj");
		insert(cpu, r);
	}
	for (uint64_t n = 0; n < bytes; n += PAGE_SIZE)
		map_page(process_root(cpu), at + PAGE_SIZE + n,
			 (image - slide - 0xFFFFFFFF80000000ULL + IMAGE_PHYS +
			  n) | P_PRESENT |
				 P_USER);
}

void process_memory(int cpu, uint64_t start, uint64_t bytes, int what)
{
	task_t *t = task_of[cpu];

	insert(cpu, region(cpu, start, bytes, PROT_READ | PROT_WRITE));
	if (what == 1) {
		t->image.start_stack = start + bytes - 64;
	} else if (what == 2) {
		t->brk_start = start;
		t->brk = start + bytes;
	}
	for (uint64_t at = 0; at < bytes; at += PAGE_SIZE)
		map_page(process_root(cpu), start + at,
			 phys_pages(1) | P_PRESENT | P_USER | P_WRITE | P_NX);
}

void process_many(int cpu, uint64_t start, uint32_t n, int code)
{
	static char *const names[2] = { "/lib/libone.so", "/lib/libtwo.so" };
	vfs_file_t *f[2];

	for (int i = 0; i < 2; i++) {
		f[i] = memory(sizeof(*f[i]) + 32);
		f[i]->at_path = (char *)(f[i] + 1);
		memcpy(f[i]->at_path, names[i], strlen(names[i]));
	}
	for (uint32_t i = 0; i < n; i++) {
		mmap_region_t *r = region(cpu, start + i * PAGE_SIZE,
					  PAGE_SIZE,
					  PROT_READ | (code ? PROT_EXEC : 0));

		r->file = f[i & 1];
		insert(cpu, r);
	}
}

void process_private(int cpu)
{
	((task_t *)task_of[cpu])->dumpable = 0;
}

uint64_t process_root(int cpu)
{
	return (uint64_t)((task_t *)task_of[cpu])->pml4 - PHYSMAP;
}

void process_write(int cpu, uint64_t va, const void *from, uint64_t n)
{
	const uint8_t *p = from;

	while (n--) {
		uint64_t *e = page_entry(process_root(cpu), va);

		if (!e || !(*e & P_PRESENT))
			die("nothing to write to at %llx",
			    (unsigned long long)va);
		*((uint8_t *)seen(*e & PTE_ADDR_MASK) + (va & 0xFFF)) = *p++;
		va++;
	}
}

void process_lock(int cpu, int writer)
{
	task_t *t = task_of[cpu];

	t->mmap_lock.writer = writer;
	t->mmap_lock.owner = writer ? 77 : (uint64_t)-1;
	/* and the spinlock in it is somebody's who does not let go */
	t->mmap_lock.lock.locked = (uint32_t)writer;
}

void process_thread(int of, int cpu)
{
	task_t *t = task_of[cpu], *leader = task_of[of];

	t->tgid = leader->tgid;
	t->pml4 = leader->pml4;
	t->privilege = TASK_USER;
	t->group_leader = leader;
	t->ctty = leader->ctty;
	t->kernel_stack_base = (void *)kstack_of[cpu];
	t->kernel_stack_top = kstack_of[cpu] + STACK_BYTES;
	t->kthread_stack = 0;
	t->kthread_stack_size = 0;
	memcpy(t->comm, leader->comm, sizeof(t->comm));
}

void break_task_list(void)
{
	((task_t *)task_of[CPUS - 2])->next = (void *)0xdead4ead00000000ULL;
}

void break_tables(int cpu, uint64_t va)
{
	uint64_t *table = seen(process_root(cpu));

	map_page(process_root(cpu), va, 0);
	for (int shift = 39; shift > 21; shift -= 9)
		table = seen(table[(va >> shift) & 511] & PTE_ADDR_MASK);
	table[(va >> 21) & 511] = 0xFFFFFFFFFF000ULL | P_PRESENT | P_USER;
}

void break_regions(int cpu, uint64_t random)
{
	task_t *t = task_of[cpu];
	mmap_region_t *r;

	r = &slots[random % (n_regions / 2)];
	switch (random >> 32 & 7) {
	case 0:
		r->file = (void *)(random | 1);
		break;
	case 1:
		if ((uint64_t)r->file - PHYSMAP < PHYS_BYTES - PAGE_SIZE)
			((vfs_file_t *)r->file)->at_path = (char *)random;
		break;
	case 2:
		r->t_left = (uint16_t)(random >> 40);
		break;
	case 3:
		r->t_right = r->t_left;
		r->t_left = (uint16_t)(random % process_slots);
		break;
	case 4:
		r->length = random;
		break;
	case 5:
		r->start ^= random & ~0xFFFULL;
		break;
	case 6:
		t->mmap_tree.root = (uint16_t)(random >> 40);
		break;
	default:
		t->mmap_regions = (void *)random;
		break;
	}
}
