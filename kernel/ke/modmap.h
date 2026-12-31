// LikeOS -- which module does an address belong to?
//
// With addresses that are different at every start, a number in a log says
// nothing.  What can be looked up later is "this file, this far in": the
// module an address lies in, how far that was moved from the address it was
// linked for (its load bias), and the build ID that tells one build of it
// from another.
//
//   kernel		the image itself
//   slots		code loaded into the kernel: modmap_add()
//   [vdso]		the kernel's library in every process
//   files		a process's program, its loader and its libraries
//
// Nothing is kept for the last kind: it is read from the process's region
// table (kernel/mm/regions.h) when somebody asks, so that exec, mmap and page
// faults have no more to do.
//
// All of this can be called from a crash report: nothing sleeps, nothing is
// allocated, no page is brought in, and memory is read through the page
// tables, so that a bad address is an answer and not another fault.  The lock
// of the region table is tried once, where locks can be taken at all;
// without it a record that changes at that moment may be missed.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_MODMAP_H_
#define _KERNEL_MODMAP_H_

#include <kernel/uapi/types.h>

struct task;

/* What the kernel is linked for (kernel.lds), and where the boot loader may
 * put it. */
#define KERNEL_LINK_BASE 0xFFFFFFFF80000000ULL
#define KERNEL_RANGE_BYTES 0x40000000ULL
/* Behind that is the place for code that is loaded into the kernel: near
 * enough for a direct call.  It begins at modmap_modules(), which is a few
 * pages further on, at random; nothing else may be mapped there. */
#define MODULE_RANGE_BASE (KERNEL_LINK_BASE + KERNEL_RANGE_BYTES)
#define MODULE_RANGE_END 0xFFFFFFFFFF000000ULL

/* SHA-1 is what our linker makes; others are longer. */
#define MODMAP_ID_MAX 32
#define MODMAP_PATH_MAX 128
#define MODMAP_SLOTS 16

enum modmap_kind {
	MODMAP_NONE = 0, /* nothing is there */
	MODMAP_ANON, /* memory of a process that is no file's */
	MODMAP_KERNEL,
	MODMAP_SLOT,
	MODMAP_VDSO,
	MODMAP_FILE,
};

struct modmap {
	uint8_t kind;
	uint8_t code; /* some of it can be executed */
	/* 0: the beginning of the file is not mapped, `bias' says nothing */
	uint8_t bias_known;
	uint8_t id_len; /* 0: none, or not in memory */
	uint8_t id[MODMAP_ID_MAX];
	uint64_t start; /* of the whole module */
	uint64_t end;
	uint64_t bias; /* run-time address - address in the file */
	/* the one mapping the address asked for is in */
	uint64_t map_start;
	uint64_t map_end;
	uint64_t map_offset; /* in the file */
	uint32_t map_prot;
	/* cut at the front when it is longer; for MODMAP_ANON what it is */
	char path[MODMAP_PATH_MAX];
};

/* The module `addr' lies in: 1 and *m, or 0.  Then m->kind is MODMAP_ANON
 * when a process has memory there, and the map_ fields and the path are
 * filled in.  `t' may be NULL for an address of the kernel. */
int modmap_find(struct task *t, uint64_t addr, struct modmap *m);
/* The process's lowest module with code that ends above `addr': begin with 0,
 * go on with m->end.  0 behind the last one.  A process can have tens of
 * thousands of mappings: *searches is how often the region table may still be
 * searched, a few times for each of them, and 0 when that is why it ended. */
int modmap_next(struct task *t, uint64_t addr, struct modmap *m,
		uint32_t *searches);

/* The last part of the path. */
const char *modmap_name(const struct modmap *m);
/* libfoo.so.1+0x1234, the address in the file; libfoo.so.1@0x1234, the
 * distance from the beginning of the file, when the load bias is unknown.
 * Returns the length. */
int modmap_text(char *buf, size_t size, const struct modmap *m, uint64_t addr);
/* The build ID as text, at most `digits' of it (0: all); "unknown". */
#define MODMAP_ID_TEXT (2 * MODMAP_ID_MAX + 1)
const char *modmap_id_text(char *buf, const struct modmap *m,
			   unsigned int digits);

/* Code that is loaded into the kernel beside its image.  `name' and `id' are
 * copied; id_len may be 0.  0, or -1 when there is no slot left or the range
 * is not one of the kernel's. */
int modmap_add(const char *name, uint64_t start, uint64_t bytes,
	       uint64_t bias, const uint8_t *id, unsigned int id_len);
void modmap_remove(uint64_t start);
/* Once, after random_init(). */
void modmap_init(void);
uint64_t modmap_modules(void);

/* Copies memory without a fault: through the page tables whose root is at
 * this physical address (0: those in use), page by page, and only ordinary
 * memory, not a device's.  0 if any of it is not there. */
int crash_read(uint64_t root, uint64_t addr, void *to, size_t len);
/* Does the instruction before this address of the process look like a
 * call? */
int modmap_after_call(struct task *t, uint64_t addr);
/* The page tables of a process, for crash_read(). */
uint64_t modmap_root(struct task *t);

#endif /* _KERNEL_MODMAP_H_ */
