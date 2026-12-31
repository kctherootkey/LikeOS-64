/*
 * What the two halves of the crash test know of each other: cpu.c, which
 * plays the processor and the tests, and world.c, which knows the kernel's
 * structures and fills its memory.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef CRASH_WORLD_H
#define CRASH_WORLD_H

#ifndef WORLD_KERNEL
#include <stdint.h>
#endif

#define CPUS 3
/* Where physical memory is seen, and how much there is.  (An address a
 * process can have, linked in as __physmap_base.) */
#ifndef PHYSMAP
#define PHYSMAP 0x100000000000ULL
#endif
#define PHYS_BYTES (384ULL << 20)
#define IMAGE_PHYS (32ULL << 20)
#define POOL_PHYS (128ULL << 20)
#define STACK_BYTES (16 * 1024)

#define P_PRESENT 1ULL
#define P_WRITE 2ULL
#define P_USER 4ULL
#define P_NX (1ULL << 63)

/* ---- cpu.c ---- */
extern uint64_t slide; /* run-time address - link address */
/* The run-time address of a symbol of the kernel. */
uint64_t sym(const char *name);
void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
/* The bytes of a file, and how many. */
unsigned char *slurp(const char *path, uint64_t *size);

/* ---- world.c ---- */
/* Pages of physical memory, cleared; the address. */
uint64_t phys_pages(unsigned int n);
/* Gives back all that phys_pages() gave from there on. */
void phys_reset(uint64_t from);
void map_page(uint64_t root, uint64_t va, uint64_t entry);
/* The entry that maps an address, or NULL. */
uint64_t *page_entry(uint64_t root, uint64_t va);
/* The kernel's globals and one task and stack for each processor. */
void world_init(uint64_t image, uint64_t image_bytes);
extern uint64_t kernel_root;
extern uint64_t percpu_of[CPUS];
extern uint64_t kstack_of[CPUS]; /* lowest address */
extern uint64_t entry_of[CPUS]; /* cpu_area.h */
extern void *task_of[CPUS];
/* Where the two bits of the per-CPU data a test looks at are. */
int preempt_count_of(int cpu);
/* Gives the processor's task an entry function: a kernel thread. */
void task_entry(int cpu, uint64_t function, uint64_t arg);
void task_syscall(int cpu, int nr);
/* Whose the processor's task is: real and effective user and group. */
void task_ids(int cpu, uint32_t uid, uint32_t euid, uint32_t gid,
	      uint32_t egid);
/* It sleeps, at an address of the kernel. */
void task_blocked(int cpu, uint64_t at);

/* The files of /proc and /sys that a function writes. */
struct shown {
	char path[128];
	uint64_t show, store, node;
	unsigned int mode;
};
/* `fs' is the kernel's variable; the static ones, and how many. */
unsigned int files_of(const char *fs, struct shown *list, unsigned int room);
/* One that a lookup made. */
void file_of(uint64_t node, struct shown *f);

/* A process: an address space of its own, a program and libraries. */
struct module {
	const char *path; /* on LikeOS */
	const char *file; /* here */
	uint64_t bias;
	uint64_t start, end;
	uint64_t *calls; /* addresses in the file behind a call instruction */
	unsigned int n_calls;
};
extern struct module modules[16];
extern unsigned int n_modules;
/* Records there is room for, set before process_init(). */
extern uint32_t process_slots;
void process_init(int cpu, const char *name, void *tty);
/* Maps a file; `present': the share of its pages that is in memory, in
 * percent (the first one is). */
struct module *process_load(int cpu, const char *path, const char *file,
			    uint64_t bias, unsigned int present);
void process_vdso(int cpu, uint64_t at);
/* Anonymous memory: 0 plain, 1 the stack, 2 the heap. */
void process_memory(int cpu, uint64_t start, uint64_t bytes, int what);
/* Mappings of a page each, of two files in turn. */
void process_many(int cpu, uint64_t start, uint32_t n, int code);
/* It has rights its user has not. */
void process_private(int cpu);
uint64_t process_root(int cpu);
/* Copies into the process's memory, whatever the entries say. */
void process_write(int cpu, uint64_t va, const void *from, uint64_t n);
void process_lock(int cpu, int writer);
/* The other processor's task becomes a thread of this one's process. */
void process_thread(int of, int cpu);
/* Damages the list of all tasks. */
void break_task_list(void);
/* The page tables lead to memory that does not exist for the 2 MB from
 * there on. */
void break_tables(int cpu, uint64_t va);
/* Damages the region table at random. */
void break_regions(int cpu, uint64_t random);

#endif
