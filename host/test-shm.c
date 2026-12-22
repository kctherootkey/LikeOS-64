/* Host test: shared memory objects and the seals of a memfd (built around the
 * kernel's own functions by host/test-shm.sh).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 4096UL
#include "defs.h"

/* What the table needs from the rest of the kernel. */
typedef int spinlock_t;
typedef struct {
	struct {
		unsigned euid, egid;
	} cred;
} task_t;
static task_t me = { { 1000, 1000 } };
static long shmem_pages;

#define spinlock_init(l, n) ((void)(l), (void)(n))
#define spin_lock_irqsave(l, f) ((void)(l), *(f) = 0)
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))
#define sched_current() (&me)
#define kalloc malloc
#define kcalloc calloc
#define kfree free
#define mm_get_usable_pages() (1UL << 20)
#define mm_free_physical_page(p) ((void)(p))
#define mm_shmem_account(n) (shmem_pages += (n))

unsigned long shm_max_pages(void);
void shm_put(shm_object_t *obj);
#include "table.inc"

/* What ftruncate needs. */
enum { ST_OK = 0, ST_INVALID = -1, ST_NOT_FOUND = -3, ST_EXISTS = -4,
       ST_NOMEM = -5, ST_BUSY = -6, ST_PERM = -7 };
#define DEVFS_TYPE_SHM 15
static const int g_devfs_ops;
typedef struct {
	const void *ops;
	void *fs_private;
} vfs_file_t;
typedef struct {
	int type;
	shm_object_t *shm;
} devfs_file_t;
#include "truncate.inc"

static int fails;
#define CHECK(cond, what)                                                      \
	do {                                                                   \
		if (!(cond)) {                                                 \
			fails++;                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, what);  \
		}                                                              \
	} while (0)

static int size_to(shm_object_t *o, unsigned long size)
{
	devfs_file_t df = { DEVFS_TYPE_SHM, o };
	vfs_file_t f = { &g_devfs_ops, &df };

	return devfs_truncate(&f, size);
}

/* memfd_create() with MFD_ALLOW_SEALING, sized and sealed, as a browser makes
 * its shared regions. */
static shm_object_t *sealed_memfd(const char *name)
{
	shm_object_t *o = shm_create_get(name, 0600);

	o->sealable = 1;
	o->seals = 0;
	shm_unlink_name(name);
	CHECK(size_to(o, 8192) == ST_OK, "a memfd is sized before it is sealed");
	o->seals |= F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	CHECK(size_to(o, 16384) == ST_PERM, "a sealed memfd cannot grow");
	CHECK(size_to(o, 4096) == ST_PERM, "a sealed memfd cannot shrink");
	return o;
}

int main(void)
{
	enum { N = 600 }; /* more than two chunks of descriptors */
	static shm_object_t *mem[N], *named[N];
	char nm[32];

	for (int i = 0; i < N; i++) {
		snprintf(nm, sizeof(nm), ".memfd.%d", i);
		mem[i] = sealed_memfd(nm);
	}
	for (int i = 0; i < N; i++)
		shm_put(mem[i]);

	/* shm_open(), unlink, ftruncate: every slot is one a sealed memfd
	 * had. */
	for (int i = 0; i < N; i++) {
		int reused = 0;

		snprintf(nm, sizeof(nm), "named.%d", i);
		named[i] = shm_create_get(nm, 0600);
		for (int k = 0; k < N && !reused; k++)
			reused = named[i] == mem[k];
		CHECK(reused, "the slot is a reused one");
		CHECK(named[i]->seals == 0 && !named[i]->sealable,
		      "a new object has no seals");
		shm_unlink_name(nm);
		CHECK(size_to(named[i], 12288) == ST_OK,
		      "a new object can be given a size");
		CHECK(named[i]->size == 12288 && named[i]->npages == 3,
		      "and has it");
		CHECK(size_to(named[i], 4096) == ST_OK, "and can shrink");
	}
	for (int i = 0; i < N; i++)
		shm_put(named[i]);
	for (int i = 0; i < g_shm_nchunks; i++)
		free(g_shm_chunks[i]);

	printf(fails ? "test-shm: %d FAILED\n" : "test-shm: all passed\n", fails);
	return fails != 0;
}
