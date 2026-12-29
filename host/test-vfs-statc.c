// LikeOS -- host test of the permission walk's caches in kernel/fs/vfs.c
// (directory stats by path, inodes known to have no ACL) with several
// threads in them at once, as several CPUs are.
//
// Two mounts: "/", whose driver -- like a disk filesystem -- is asked about
// inodes by number and has a fixed set of them, and "/proc", where every
// lookup makes a new object with the next number of a counter that never
// stops.  A stat of one must never be handed out for a path of the other:
// the driver of "/" would be asked for an inode it does not have, which on
// ext4 is a slot of the inode table nothing was ever written to, and reads
// as a damaged filesystem.
//
// Built by host/test-vfs-path.sh.  kernel/fs/vfs.c and pathbuf.c are included
// here with spinlocks that really spin; the little they need of the rest of
// the kernel is below.
//
// Copyright (C) 2026 The LikeOS Project

extern int sched_yield(void);
extern int usleep(unsigned int us);
extern int pthread_create(unsigned long *t, void *attr, void *(*fn)(void *),
			  void *arg);
extern int pthread_join(unsigned long t, void **ret);

static void real_lock(volatile unsigned *l)
{
	while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
		sched_yield();
}

#define spin_lock(l) real_lock((volatile unsigned *)&(l)->locked)
#define spin_unlock(l) \
	__atomic_store_n((volatile unsigned *)&(l)->locked, 0, __ATOMIC_RELEASE)
#define spin_lock_irqsave(l, f) (*(f) = 0, spin_lock(l))
#define spin_unlock_irqrestore(l, f) ((void)(f), spin_unlock(l))
#undef might_sleep
#define might_sleep() ((void)0)

#include "kernel/fs/pathbuf.c"
#include "kernel/fs/vfs.c"

#define NDIR 24		/* directories on "/": inodes 100 .. 100+NDIR-1 */
#define FIRST 100

static vfs_mount_t m_root, m_proc;
static unsigned long proc_ino = 1000;
static unsigned long foreign, asked, denied;
static int removed; /* /gone has been removed and its inode freed */
static int slow_stat; /* 1: a stat of /gone is held up; 2: it is there */
static volatile int stop;

static int num(const char *p)
{
	int n = 0;

	while (*p >= '0' && *p <= '9')
		n = n * 10 + (*p++ - '0');
	return n;
}

static int root_stat(vfs_mount_t *m, const char *path, struct kstat *st)
{
	(void)m;
	mm_memset(st, 0, sizeof(*st));
	st->st_mode = S_IFDIR | 0755;
	if (path[1] == '\0') {
		st->st_ino = 2;
	} else if (path[1] == 'd') {
		st->st_ino = FIRST + num(path + 2) % NDIR;
	} else { /* /gone */
		if (__atomic_load_n(&removed, __ATOMIC_SEQ_CST))
			return ST_NOT_FOUND;
		st->st_ino = 77;
		if (slow_stat == 1) {
			slow_stat = 2;
			while (slow_stat == 2)
				usleep(100);
		}
	}
	return ST_OK;
}

static int root_getxattr_ino(vfs_mount_t *m, unsigned long ino,
			     const char *name, void *val, unsigned long size)
{
	(void)m, (void)name, (void)val, (void)size;
	__atomic_add_fetch(&asked, 1, __ATOMIC_RELAXED);
	if (!(ino == 2 || (ino == 77 && !removed) ||
	      (ino >= FIRST && ino < FIRST + NDIR)))
		__atomic_add_fetch(&foreign, 1, __ATOMIC_RELAXED);
	return ST_NODATA;
}

static int proc_stat(vfs_mount_t *m, const char *path, struct kstat *st)
{
	(void)m, (void)path;
	mm_memset(st, 0, sizeof(*st));
	st->st_mode = S_IFDIR | 0555;
	st->st_ino = __atomic_add_fetch(&proc_ino, 1, __ATOMIC_RELAXED);
	return ST_OK;
}

static const vfs_ops_t root_ops = { .stat = root_stat,
				    .getxattr_ino = root_getxattr_ino };
static const vfs_ops_t proc_ops = { .stat = proc_stat };

/* ---- what vfs.c needs of the rest of the kernel ---- */
vfs_mount_t *vfs_mnt_get(const char *path, const char **rel)
{
	if (rel)
		*rel = path;
	return kstrncmp(path, "/proc", 5) == 0 ? &m_proc : &m_root;
}
void vfs_mnt_put(vfs_mount_t *m)
{
	(void)m;
}
int kstrcmp(const char *a, const char *b)
{
	return h_strcmp(a, b);
}
int kstrncmp(const char *a, const char *b, size_t n)
{
	return h_strncmp(a, b, n);
}
/* No pages here: a path buffer comes from kalloc(). */
uint64_t mm_allocate_physical_page(void)
{
	return 0;
}
void mm_free_physical_page(uint64_t phys)
{
	(void)phys;
}
unsigned long pagecache_shrink(unsigned long nr_pages, int flush_dirty)
{
	(void)nr_pages, (void)flush_dirty;
	return 0;
}
void pagecache_request_writeback(void)
{
}
uint64_t test_irq_flag;
void *kalloc(size_t n)
{
	return h_calloc(1, n);
}
void kfree(void *p)
{
	h_free(p);
}
void mm_memset(void *p, int c, size_t n)
{
	h_memset(p, c, n);
}
void mm_memcpy(void *d, const void *s, size_t n)
{
	h_memcpy(d, s, n);
}
static cred_t the_cred;
cred_t *current_cred(void)
{
	return &the_cred;
}
int cred_check_access(const cred_t *c, uint32_t mode, uint32_t uid,
		      uint32_t gid, int want)
{
	(void)c, (void)uid, (void)gid;
	return (mode & (unsigned)want) == (unsigned)want ? 0 : -1;
}
task_t *sched_current(void)
{
	return NULL;
}

/* ---- the threads ---- */
static void *walker(void *arg)
{
	unsigned long id = (unsigned long)arg, i = 0;
	char p[64];

	while (!stop) {
		i++;
		/* a program started: its libraries' folders, and a task
		 * list being read at the same time */
		if ((i + id) & 1)
			h_snprintf(p, sizeof(p), "/d%lu/x",
				   (i * 7 + id) % NDIR);
		else
			h_snprintf(p, sizeof(p), "/proc/%lu/stat",
				   (i * 13 + id) % 400);
		if (vfs_permission_traverse_id(p, 0) != ST_OK)
			__atomic_add_fetch(&denied, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *changer(void *arg)
{
	(void)arg;
	while (!stop) {
		vfs_meta_bump();
		if ((g_meta_gen & 31) == 0)
			vfs_acl_cache_flush();
		usleep(50);
	}
	return NULL;
}

static void *late_stat(void *arg)
{
	(void)arg;
	vfs_permission_traverse_id("/gone/x", 0);
	return NULL;
}

int main(void)
{
	unsigned long t[6];
	int fail = 0;

	the_cred.uid = the_cred.euid = the_cred.fsuid = 1000;
	m_root.ops = &root_ops;
	m_root.dev = 0x801;
	m_proc.ops = &proc_ops;
	m_proc.dev = 0x20;
	pathbuf_init();

	for (unsigned long i = 0; i < 5; i++)
		pthread_create(&t[i], NULL, walker, (void *)i);
	pthread_create(&t[5], NULL, changer, NULL);
	usleep(4000000);
	stop = 1;
	for (int i = 0; i < 6; i++)
		pthread_join(t[i], NULL);
	h_printf("statc threads: %lu questions, %lu about inodes the "
		 "filesystem does not have, %lu refused\n",
		 asked, foreign, denied);
	fail |= foreign != 0 || denied != 0 || asked == 0;

	/* A stat taken before a removal and stored after it: it must not
	 * be there for the next walk. */
	foreign = 0;
	slow_stat = 1;
	pthread_create(&t[0], NULL, late_stat, NULL);
	while (slow_stat != 2)
		usleep(100);
	removed = 1; /* rmdir, */
	vfs_meta_bump(); /* done; another walk comes by */
	vfs_permission_traverse_id("/d1/x", 0);
	slow_stat = 3;
	pthread_join(t[0], NULL);
	foreign = 0;
	vfs_acl_cache_flush();
	vfs_permission_traverse_id("/gone/x", 0);
	h_printf("statc late stat: %lu about the removed inode\n", foreign);
	fail |= foreign != 0;

	/* A stat that is not of the filesystem the path is on (a mount put
	 * there in between) is not taken to its driver. */
	{
		struct kstat st;

		proc_stat(&m_proc, "/proc/5", &st);
		st.st_dev = m_proc.dev;
		foreign = 0;
		vfs_perm_access("/d1", &st, MAY_EXEC, 0);
		h_printf("statc other mount: %lu asked\n", foreign);
		fail |= foreign != 0;
	}
	h_printf("test-vfs-statc: %s\n", fail ? "FAILED" : "ok");
	return fail;
}
