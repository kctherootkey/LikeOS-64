/* Host test: shared memory objects and the seals of a memfd (built around the
 * kernel's own functions by host/test-shm.sh).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdbool.h>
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
#define mm_allocate_physical_page() ((uint64_t)calloc(1, PAGE_SIZE))
#define mm_free_physical_page(p) free((void *)(p))
#define phys_to_virt(p) ((void *)(p))
#define mm_memset memset
#define mm_memcpy memcpy
#define sched_yield_in_kernel() ((void)0)
#define mm_shmem_account(n) (shmem_pages += (n))

unsigned long shm_max_pages(void);
void shm_put(shm_object_t *obj);
uint64_t shm_page_phys(shm_object_t *obj, unsigned long index);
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
/* The program's memory is below, the kernel's above. */
static struct {
	char user[65536];
	unsigned char kernel[65536];
} mem;
static char *const user_mem = mem.user, *fault_at;
#define TASK_SIZE ((uint64_t)mem.kernel)
static int user_copy(void *to, const void *from, const char *user, size_t n)
{
	if (fault_at && user + n > fault_at)
		return -EFAULT;
	memcpy(to, from, n);
	return 0;
}
#define copy_to_user(to, from, n) user_copy(to, from, (const char *)(to), n)
#define copy_from_user(to, from, n) user_copy(to, from, (const char *)(from), n)
#define devfs_shm_object(f) (((devfs_file_t *)(f)->fs_private)->shm)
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

/* Reading, writing and changing the size at random, beside an array that shows
 * what a file has to do. */
static void test_rw(void)
{
	enum { MAX = 40000 };
	static unsigned char model[MAX];
	unsigned long size = 0;
	shm_object_t *o = shm_create_get("rw", 0600);
	devfs_file_t df = { DEVFS_TYPE_SHM, o };
	vfs_file_t f = { &g_devfs_ops, &df };
	unsigned char *kernel_mem = mem.kernel;

	srand(1);
	for (int i = 0; i < 200000; i++) {
		unsigned long pos = (unsigned long)rand() % (MAX - 9000);
		long n = rand() % 9000, r, want;
		unsigned char *b = rand() % 4 ? (unsigned char *)user_mem :
						kernel_mem;

		switch (rand() % 8) {
		case 0:
			CHECK(size_to(o, pos) == ST_OK, "a size");
			if (pos < size)
				memset(model + pos, 0, size - pos);
			size = pos;
			break;
		case 1:
		case 2:
			for (long k = 0; k < n; k++)
				b[k] = (unsigned char)rand();
			r = devfs_shm_rw(&f, b, n, pos, 1);
			CHECK(r == n, "all is written");
			memcpy(model + pos, b, (size_t)n);
			if (n && pos + (unsigned long)n > size)
				size = pos + (unsigned long)n;
			break;
		default:
			want = pos >= size ? 0 :
			       size - pos < (unsigned long)n ?
					     (long)(size - pos) :
					     n;
			memset(b, 0xEE, (size_t)n + 1);
			r = devfs_shm_rw(&f, b, n, pos, 0);
			CHECK(r == want, "how much there is to read");
			CHECK(!memcmp(b, model + pos, (size_t)want),
			      "what is read");
			CHECK(b[want] == 0xEE, "no more than that");
		}
		CHECK(o->size == size, "the size");
		if (fails)
			return;
	}
	/* Memory of the program that ends in the middle. */
	CHECK(size_to(o, 0) == ST_OK, "empty");
	fault_at = user_mem + 5000;
	CHECK(devfs_shm_rw(&f, user_mem, 9000, 0, 1) == 4096 && o->size == 4096,
	      "written as far as it goes");
	CHECK(devfs_shm_rw(&f, user_mem + 4999, 2, 0, 0) == -EFAULT, "a fault");
	fault_at = NULL;
	/* The seals. */
	o->seals = F_SEAL_GROW;
	CHECK(devfs_shm_rw(&f, user_mem, 97, 4000, 1) == -EPERM, "no growing");
	CHECK(devfs_shm_rw(&f, user_mem, 96, 4000, 1) == 96, "up to the end");
	o->seals = F_SEAL_WRITE;
	CHECK(devfs_shm_rw(&f, user_mem, 1, 0, 1) == -EPERM, "no writing");
	CHECK(devfs_shm_rw(&f, user_mem, 9000, 0, 0) == 4096, "but reading");
	o->seals = 0;
	CHECK(devfs_shm_rw(&f, user_mem, 1, SHM_MAX_BYTES, 1) == -EFBIG,
	      "too far");
	shm_unlink_name("rw");
	shm_put(o);
	CHECK(shmem_pages == 0, "every page is given back");
}

int main(void)
{
	enum { N = 600 }; /* more than two chunks of descriptors */
	static shm_object_t *memfd[N], *named[N];
	char nm[32];

	for (int i = 0; i < N; i++) {
		snprintf(nm, sizeof(nm), ".memfd.%d", i);
		memfd[i] = sealed_memfd(nm);
	}
	for (int i = 0; i < N; i++)
		shm_put(memfd[i]);

	/* shm_open(), unlink, ftruncate: every slot is one a sealed memfd
	 * had. */
	for (int i = 0; i < N; i++) {
		int reused = 0;

		snprintf(nm, sizeof(nm), "named.%d", i);
		named[i] = shm_create_get(nm, 0600);
		for (int k = 0; k < N && !reused; k++)
			reused = named[i] == memfd[k];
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
	test_rw();
	for (int i = 0; i < g_shm_nchunks; i++)
		free(g_shm_chunks[i]);

	printf(fails ? "test-shm: %d FAILED\n" : "test-shm: all passed\n", fails);
	return fails != 0;
}
