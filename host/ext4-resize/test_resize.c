/*
 * LikeOS - ext4 host tests: growing a mounted filesystem
 *
 * The driver (kernel/fs/ext4, through kglue.c) mounts images the build
 * machine's mke2fs made, in the layouts mke2fs makes: 1k and 4k blocks,
 * with and without resize_inode, meta_bg, flex_bg of several sizes, 64bit,
 * metadata_csum, uninit_bg, a journal, sparse_super, small and multi-GB.
 * Each case writes files, grows the filesystem through the ioctl the way
 * resize2fs does (EXT4_IOC_RESIZE_FS; GROUP_EXTEND and GROUP_ADD where the
 * older protocol applies), writes more -- into the new groups -- and
 * unmounts; then e2fsck -fn must find nothing and dumpe2fs must show the
 * size the driver reports.  The same growth by the offline resize2fs is
 * shown next to it.  Then the refusals (shrinking, read-only, past the
 * device, without privilege, a second resize at once, sparse_super2), a
 * run with writers and racing resizes on other threads, and the crash
 * sweep: the device loses every write from the N-th one of a resize on
 * (and, in a second pass, an arbitrary part of what was not flushed
 * before it), for every N; the image left behind must mount (replaying
 * the journal), hold every file, grow on to the full size and pass
 * e2fsck -- and pass it after e2fsck's own journal replay, too.
 *
 *   test_resize -w DIR [-q] [-v] [-k] [only-case-name...]
 *     -w DIR  where the images go (sparse files, removed at the end)
 *     -q      no crash sweep
 *     -v      print the kernel log
 *     -k      keep the images of a failed case
 *     -n N    the crash sweep only at write N (all-kept model), the
 *             allocation failures only at allocation N
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kglue.h"

/* The requests (resize2fs's numbers). */
#define EXT4_IOC_GROUP_EXTEND 0x40086607ul
#define EXT4_IOC_GROUP_ADD 0x40286608ul
#define EXT4_IOC_RESIZE_FS 0x40086610ul

struct new_group_input {
	uint32_t group;
	uint64_t block_bitmap;
	uint64_t inode_bitmap;
	uint64_t inode_table;
	uint32_t blocks_count;
	uint16_t reserved_blocks;
	uint16_t unused;
};

_Static_assert(sizeof(struct new_group_input) == 40, "GROUP_ADD layout");

const char *__asan_default_options(void);
const char *__asan_default_options(void)
{
	/* Freed memory stays unused for the next 24 MB of allocations: the
	 * default of ten times that mostly makes the cases slow, by touching
	 * new memory all the time. */
	return "handle_segv=0:detect_leaks=1:quarantine_size_mb=24:"
	       "malloc_context_size=8:max_malloc_fill_size=0"; /* kalloc fills */
}

/* ---- options, log ------------------------------------------------------------- */

static const char *g_work = "/tmp";
static int g_quick, g_verbose, g_keep;
static long g_crash_only = -1; /* -n: only this crash point */
static char **g_only;
static int g_n_only;

/* Shared by the processes the cases run in (job_start, split). */
static struct counts {
	long pass, fail, warnings;
} *g_n;
#define g_pass (g_n->pass)
#define g_fail (g_n->fail)
#define PASS() __atomic_add_fetch(&g_pass, 1, __ATOMIC_SEQ_CST)
static const char *g_case = "";

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_LINES 400
static char g_log[LOG_LINES][200];
static unsigned g_log_n;

void host_log(const char *line)
{
	pthread_mutex_lock(&g_log_lock);
	snprintf(g_log[g_log_n++ % LOG_LINES], sizeof(g_log[0]), "%s", line);
	pthread_mutex_unlock(&g_log_lock);
	if (g_verbose)
		fputs(line, stderr);
}

static void dump_log(void)
{
	unsigned n = g_log_n < LOG_LINES ? g_log_n : LOG_LINES;

	fprintf(stderr, "---- last %u kernel log lines ----\n", n);
	for (unsigned i = g_log_n - n; i < g_log_n; i++)
		fputs(g_log[i % LOG_LINES], stderr);
	fprintf(stderr, "----\n");
}

void host_yield(void)
{
	sched_yield();
}

unsigned long long host_time(void)
{
	return (unsigned long long)time(NULL);
}

#define FAIL(...)                                                       \
	do {                                                            \
		fprintf(stderr, "FAIL [%s] %s:%d: ", g_case, __FILE__,  \
			__LINE__);                                      \
		fprintf(stderr, __VA_ARGS__);                           \
		fprintf(stderr, "\n");                                  \
		__atomic_add_fetch(&g_fail, 1, __ATOMIC_SEQ_CST);       \
	} while (0)

#define CHECK(cond, ...)                \
	do {                            \
		if (cond)               \
			PASS();         \
		else {                  \
			FAIL(__VA_ARGS__); \
			goto out;       \
		}                       \
	} while (0)

/* ---- the device ------------------------------------------------------------------ */

/* A write the device has taken but not yet flushed: what it wrote and what
 * it replaced, so that a crash can keep any part of the unflushed ones. */
struct pending {
	unsigned long lba, n;
	unsigned char *data, *old; /* NULL: zeroes */
};

struct dev {
	int fd;
	char path[640];
	pthread_mutex_t lock;
	/* the crash: armed, counting writes from the arming on */
	int armed, crashed;
	long writes, syncs;
	long crash_at; /* the write before which power fails */
	int keep_mode; /* 0 keep all unflushed, 1 a random part */
	unsigned rng;
	char crash_path[640];
	struct pending *pend;
	long n_pend, cap_pend;
	/* failing a cache flush: counting while sync_count, the one numbered
	 * fail_sync_at (from 0) fails */
	int sync_count;
	long sync_n, fail_sync_at;
	/* a metadata error reported before write number error_at (from 0)
	 * of those in a resize's window while write_count */
	int write_count;
	long write_n, error_at;
	kg_mount *error_m;
};

static void dev_open(struct dev *d, const char *path)
{
	memset(d, 0, sizeof(*d));
	snprintf(d->path, sizeof(d->path), "%s", path);
	d->fd = open(path, O_RDWR);
	if (d->fd < 0) {
		perror(path);
		exit(2);
	}
	pthread_mutex_init(&d->lock, NULL);
	d->crash_at = -1;
	d->fail_sync_at = -1;
	d->error_at = -1;
}

static void dev_drop_pending(struct dev *d)
{
	for (long i = 0; i < d->n_pend; i++) {
		free(d->pend[i].data);
		free(d->pend[i].old);
	}
	d->n_pend = 0;
}

static void dev_close(struct dev *d)
{
	dev_drop_pending(d);
	free(d->pend);
	d->pend = NULL;
	close(d->fd);
	pthread_mutex_destroy(&d->lock);
}

/* (Uninstrumented: it reads every block written, inside its bounds.) */
__attribute__((no_sanitize("address", "undefined"), optimize("O2"))) static int
all_zero(const void *p, size_t n)
{
	const uint64_t *q = p;
	uint64_t any = 0;

	for (size_t i = 0; i < n / 8 && !any; i += 64) {
		size_t end = i + 64 < n / 8 ? i + 64 : n / 8;

		for (size_t k = i; k < end; k++)
			any |= q[k];
	}
	return !any;
}

/* Zeroes (inode tables) stay holes: the images stay small. */
static int put(int fd, const void *buf, unsigned long lba, unsigned long n)
{
	static const unsigned char zero[4096];

	if ((!buf || (n * 512 >= 4096 && all_zero(buf, n * 512))) &&
	    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		      (off_t)lba * 512, (off_t)n * 512) == 0)
		return 0;
	for (unsigned long k = 0; !buf && k < n; k += 8) {
		size_t l = (n - k < 8 ? n - k : 8) * 512;

		if (pwrite(fd, zero, l, (off_t)(lba + k) * 512) != (ssize_t)l)
			return -1;
	}
	return !buf || pwrite(fd, buf, n * 512, (off_t)lba * 512) ==
			       (ssize_t)(n * 512) ?
		       0 :
		       -1;
}

static int copy_file(const char *from, const char *to)
{
	int in = open(from, O_RDONLY);
	int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	struct stat st;
	off_t at = 0;
	int r = -1;

	/* Only what is not a hole. */
	if (in < 0 || out < 0 || fstat(in, &st) || ftruncate(out, st.st_size))
		goto out;
	while ((at = lseek(in, at, SEEK_DATA)) >= 0) {
		off_t end = lseek(in, at, SEEK_HOLE), to_at = at;

		while (at < end) {
			ssize_t n = copy_file_range(in, &at, out, &to_at,
						    (size_t)(end - at), 0);

			if (n <= 0)
				goto out;
		}
	}
	r = errno == ENXIO ? 0 : -1;
out:
	if (in >= 0)
		close(in);
	if (out >= 0 && close(out))
		r = -1;
	return r;
}

static unsigned rnd(unsigned *s)
{
	*s = *s * 1103515245u + 12345u;
	return *s >> 16;
}

/* Power fails now: the image the device keeps is the live one with the
 * unflushed writes undone, and then the chosen part of them redone. */
static void dev_crash(struct dev *d)
{
	int fd;

	d->crashed = 1;
	if (copy_file(d->path, d->crash_path)) {
		fprintf(stderr, "cannot copy %s\n", d->path);
		exit(2);
	}
	fd = open(d->crash_path, O_RDWR);
	for (long i = d->n_pend - 1; i >= 0; i--)
		if (put(fd, d->pend[i].old, d->pend[i].lba, d->pend[i].n))
			exit(2);
	for (long i = 0; i < d->n_pend; i++)
		if ((d->keep_mode == 0 || (rnd(&d->rng) & 1)) &&
		    put(fd, d->pend[i].data, d->pend[i].lba, d->pend[i].n))
			exit(2);
	close(fd);
	dev_drop_pending(d);
}

int host_dev_read(void *dv, unsigned long lba, unsigned long n, void *buf)
{
	struct dev *d = dv;
	ssize_t r = pread(d->fd, buf, n * 512, (off_t)lba * 512);

	return r == (ssize_t)(n * 512) ? 0 : -1;
}

int host_dev_write(void *dv, unsigned long lba, unsigned long n,
		   const void *buf)
{
	struct dev *d = dv;
	int r;

	/* Outside the lock: the error stores the superblock, a write.
	 * Counted: the writes in a resize's window. */
	if (__atomic_load_n(&d->write_count, __ATOMIC_SEQ_CST) &&
	    kg_resize_window(d->error_m) &&
	    __atomic_fetch_add(&d->write_n, 1, __ATOMIC_SEQ_CST) ==
		    __atomic_load_n(&d->error_at, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&d->error_at, -1, __ATOMIC_SEQ_CST);
		kg_inject_error(d->error_m);
	}
	pthread_mutex_lock(&d->lock);
	if (d->armed && !d->crashed) {
		if (d->writes == d->crash_at)
			dev_crash(d);
		d->writes++;
	}
	if (d->armed && !d->crashed) {
		struct pending *p;

		if (d->n_pend == d->cap_pend) {
			d->cap_pend = d->cap_pend ? d->cap_pend * 2 : 256;
			d->pend = realloc(d->pend,
					  d->cap_pend * sizeof(*d->pend));
		}
		p = &d->pend[d->n_pend++];
		p->lba = lba;
		p->n = n;
		p->data = NULL;
		if (!all_zero(buf, n * 512)) {
			p->data = malloc(n * 512);
			memcpy(p->data, buf, n * 512);
		}
		p->old = malloc(n * 512);
		if (pread(d->fd, p->old, n * 512, (off_t)lba * 512) < 0 ||
		    all_zero(p->old, n * 512)) {
			free(p->old);
			p->old = NULL;
		}
	}
	r = put(d->fd, buf, lba, n);
	pthread_mutex_unlock(&d->lock);
	return r;
}

int host_dev_sync(void *dv)
{
	struct dev *d = dv;

	pthread_mutex_lock(&d->lock);
	d->syncs++;
	if (d->sync_count && d->sync_n++ == d->fail_sync_at) {
		pthread_mutex_unlock(&d->lock);
		return -1; /* the device reports the flush failed */
	}
	if (d->armed && !d->crashed)
		dev_drop_pending(d);
	pthread_mutex_unlock(&d->lock);
	return 0;
}

/* ---- the build machine's tools ----------------------------------------------- */

static int run(const char *log, const char *fmt, ...)
{
	char cmd[2600];
	const char *nosync = getenv("NOSYNC_LIB");
	va_list ap;
	size_t n = 0;
	int st;

	if (nosync)
		n = (size_t)snprintf(cmd, 512,
				     "export LD_PRELOAD='%.400s'; ", nosync);
	/* The shell need not stay for a single command. */
	if (!strpbrk(fmt, "&|;"))
		n += (size_t)snprintf(cmd + n, 8, "exec ");
	va_start(ap, fmt);
	vsnprintf(cmd + n, sizeof(cmd) - n, fmt, ap);
	va_end(ap);
	if (log) {
		size_t l = strlen(cmd);

		snprintf(cmd + l, sizeof(cmd) - l, " >'%s' 2>&1", log);
	}
	st = system(cmd);
	if (st == -1 || !WIFEXITED(st))
		return -1;
	return WEXITSTATUS(st);
}

static void show_file(const char *path, int max)
{
	FILE *f = fopen(path, "r");
	char line[512];
	int n = 0;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f) && n++ < max)
		fprintf(stderr, "  | %s", line);
	fclose(f);
}

static char g_tmplog[600];

/* e2fsck -fn: 0 = nothing found. */
static int fsck_clean(const char *img)
{
	int r = run(g_tmplog, "e2fsck -fn '%s'", img);

	if (r != 0) {
		fprintf(stderr, "e2fsck -fn %s: exit %d\n", img, r);
		show_file(g_tmplog, 60);
	}
	return r == 0;
}

struct sbinfo {
	unsigned long blocks, inodes, bpg, ipg, bsize, fdb, rgdt, groups;
	unsigned long free_blocks, r_blocks, isize, errors;
	char features[512];
};

static int sbinfo(const char *img, struct sbinfo *s)
{
	char cmd[700], line[1024];
	FILE *p;

	memset(s, 0, sizeof(*s));
	snprintf(cmd, sizeof(cmd), "dumpe2fs -h '%s' 2>/dev/null",
		 img);
	p = popen(cmd, "r");
	if (!p)
		return -1;
	while (fgets(line, sizeof(line), p)) {
		char *v = strchr(line, ':');

		if (!v)
			continue;
		*v++ = 0;
		while (*v == ' ')
			v++;
#define F(name, field)                                \
	if (!strcmp(line, name))                      \
		s->field = strtoul(v, NULL, 10);
		F("Block count", blocks)
		F("Inode count", inodes)
		F("Blocks per group", bpg)
		F("Inodes per group", ipg)
		F("Block size", bsize)
		F("First block", fdb)
		F("Reserved GDT blocks", rgdt)
		F("Free blocks", free_blocks)
		F("Reserved block count", r_blocks)
		F("Inode size", isize)
		F("FS Error count", errors)
#undef F
		if (!strcmp(line, "Filesystem features"))
			snprintf(s->features, sizeof(s->features), "%s", v);
	}
	pclose(p);
	if (!s->bpg)
		return -1;
	s->groups = (s->blocks - s->fdb + s->bpg - 1) / s->bpg;
	return 0;
}

static int has_feature(const struct sbinfo *s, const char *f)
{
	const char *p = s->features;
	size_t l = strlen(f);

	while ((p = strstr(p, f))) {
		if ((p == s->features || p[-1] == ' ') &&
		    (p[l] == ' ' || p[l] == '\n' || !p[l]))
			return 1;
		p += l;
	}
	return 0;
}

static int make_image(const char *img, unsigned long dev_bytes,
		      const char *opts, unsigned long fs_kb)
{
	int fd;

	unlink(img);
	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, (off_t)dev_bytes))
		return -1;
	close(fd);
	if (run(g_tmplog, "mke2fs -q -F %s '%s' %luk", opts, img,
		fs_kb)) {
		show_file(g_tmplog, 20);
		return -1;
	}
	return 0;
}

static unsigned long file_bytes(const char *img)
{
	struct stat st;

	return stat(img, &st) ? 0 : (unsigned long)st.st_size;
}

/* ---- mounting --------------------------------------------------------------------- */

static kg_mount *mount_img(struct dev *d, const char *img, int ro,
			   const char *opts, int *err)
{
	dev_open(d, img);
	kg_mount *m = kg_mount_dev(d, file_bytes(img) / 512, ro, opts, err);

	if (!m)
		dev_close(d);
	return m;
}

static int umount_img(struct dev *d, kg_mount *m)
{
	int r = kg_unmount(m);

	dev_close(d);
	return r;
}

static long resize_to(kg_mount *m, uint64_t blocks)
{
	long r = kg_ioctl(m, "/", EXT4_IOC_RESIZE_FS, &blocks);
	/* The batch keeps room for one operation on top of a full one. */
	long spare = kg_journal_spare(m, 64, 2 * 64);

	/* The room a resize made in the journal is given back with it. */
	if (spare)
		FAIL("%ld journal buffers kept after the resize", spare);
	return r;
}

/* ---- several processes ------------------------------------------------------------- */

/* The cases are independent of each other, and so are the points of a sweep:
 * each case runs in a process of its own, and a sweep is shared out among
 * g_jobs of them, which take every g_jobs-th point.  Only one of the two at a
 * time, and nothing is mounted when they part. */
static int g_jobs = 1, g_running;

static void enter_process(void)
{
	snprintf(g_tmplog, sizeof(g_tmplog), "%s/tool.%d.log", g_work,
		 (int)getpid());
}

static void leave_process(void)
{
	unlink(g_tmplog);
	__atomic_add_fetch(&g_n->warnings, kg_warnings(), __ATOMIC_SEQ_CST);
	exit(0); /* looks for leaks */
}

static void reap(void)
{
	int st;

	if (wait(&st) < 0 || st)
		FAIL("a test process ended with status %#x", st);
	g_running--;
}

static void jobs_wait(void)
{
	while (g_running)
		reap();
}

static int job_start(void)
{
	pid_t p;

	while (g_running >= g_jobs)
		reap();
	fflush(NULL);
	p = fork();
	if (p == 0) {
		g_running = 0;
		enter_process();
		return 1;
	}
	if (p < 0)
		FAIL("fork");
	else
		g_running++;
	return 0;
}

#define JOB(call)                        \
	do {                             \
		if (job_start()) {       \
			call;            \
			leave_process(); \
		}                        \
	} while (0)

/* From here to join() the case runs g_jobs times; the caller's number. */
static int split(void)
{
	jobs_wait();
	for (int i = 1; i < g_jobs; i++)
		if (job_start())
			return i;
	return 0;
}

static void join(int me)
{
	if (me)
		leave_process();
	jobs_wait();
}

/* The images of point sweeps are named after the process as well. */
static const char *own_name(const char *name)
{
	static char own[80];

	snprintf(own, sizeof(own), "%s.%d", name, (int)getpid());
	return own;
}

/* ---- the files a case keeps ------------------------------------------------------ */

#define MAXF 256

struct fileset {
	char name[MAXF][48];
	unsigned long size[MAXF];
	unsigned seed[MAXF];
	int n;
};

static int add_file(kg_mount *m, struct fileset *fs, const char *name,
		    unsigned long size)
{
	int r;

	if (fs->n >= MAXF)
		return -1;
	r = kg_write_file(m, name, size, (unsigned)fs->n * 7919u + 13u);
	if (r) {
		fprintf(stderr, "write %s (%lu bytes): %d\n", name, size, r);
		return r;
	}
	snprintf(fs->name[fs->n], sizeof(fs->name[0]), "%s", name);
	fs->size[fs->n] = size;
	fs->seed[fs->n] = (unsigned)fs->n * 7919u + 13u;
	fs->n++;
	return 0;
}

static int check_files(kg_mount *m, const struct fileset *fs)
{
	for (int i = 0; i < fs->n; i++) {
		int r = kg_check_file(m, fs->name[i], fs->size[i],
				      fs->seed[i]);

		if (r) {
			fprintf(stderr, "check %s: %d\n", fs->name[i], r);
			return r;
		}
	}
	return 0;
}

/* Fill a share of the free space: the data lands in the new groups. */
static int fill(kg_mount *m, struct fileset *fs, const char *tag,
		unsigned pct, unsigned long max_bytes)
{
	unsigned long freeb = kg_free_blocks(m) * kg_block_size(m);
	unsigned long want = freeb / 100 * pct;
	unsigned long chunk = 8ul << 20;
	char name[48];
	int i = 0;

	if (want > max_bytes)
		want = max_bytes;
	while (want) {
		unsigned long n = want < chunk ? want : chunk;

		snprintf(name, sizeof(name), "/%s-%d", tag, i++);
		if (add_file(m, fs, name, n))
			return -1;
		want -= n;
	}
	return 0;
}

/* ---- one growth case ------------------------------------------------------------- */

struct gcase {
	const char *name;
	const char *mkfs; /* mke2fs options */
	unsigned long fs_kb; /* initial size */
	unsigned long dev_mb; /* the device (the grown LV) */
	unsigned long targets_kb[8]; /* grow to these, in turn */
	long expect; /* nonzero: the first resize must fail with it */
};

static int selected(const char *name)
{
	if (!g_n_only)
		return 1;
	for (int i = 0; i < g_n_only; i++)
		if (strstr(name, g_only[i]))
			return 1;
	return 0;
}

/* What RESIZE_FS makes of a request for `t' blocks: all of it, or up to
 * the start of a last group too small for its metadata. */
static int size_ok(unsigned long got, unsigned long t, unsigned long old,
		   const struct sbinfo *s)
{
	if (got == t)
		return 1;
	if (got < old || got > t)
		return 0;
	return t - got < 4096 + s->bpg / 8 && (got - s->fdb) % s->bpg == 0;
}

static void growth_case(const struct gcase *c)
{
	char img[600], off[600];
	struct dev d;
	struct sbinfo s0, s1, so;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	unsigned long t_last = 0;
	long w0 = kg_warnings();

	g_case = c->name;
	snprintf(img, sizeof(img), "%s/%s.img", g_work, c->name);
	snprintf(off, sizeof(off), "%s/%s.off.img", g_work, c->name);
	CHECK(make_image(img, c->dev_mb << 20, c->mkfs, c->fs_kb) == 0,
	      "mke2fs %s", c->mkfs);
	CHECK(sbinfo(img, &s0) == 0, "dumpe2fs");

	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(kg_mkdir(m, "/dir") == 0, "mkdir");
	for (int i = 0; i < 6; i++) {
		char name[48];

		snprintf(name, sizeof(name), i & 1 ? "/dir/f%d" : "/f%d", i);
		CHECK(add_file(m, fs, name, 1000ul + 37000ul * i) == 0,
		      "write");
	}

	for (int k = 0; k < 8 && c->targets_kb[k]; k++) {
		unsigned long bs = s0.bsize;
		unsigned long t = c->targets_kb[k] * 1024 / bs;
		unsigned long old = kg_blocks(m);
		long r;
		char name[48];

		/* The offline growth of the same image, for comparison. */
		CHECK(umount_img(&d, m) == 0, "unmount");
		m = NULL;
		CHECK(copy_file(img, off) == 0, "copy");
		m = mount_img(&d, img, 0, NULL, &err);
		CHECK(m, "mount: %d", err);

		r = resize_to(m, t);
		if (c->expect && k == 0) {
			CHECK(r == c->expect, "resize to %lu: %ld, want %ld",
			      t, r, c->expect);
			CHECK(kg_blocks(m) == old, "size changed on refusal");
			break;
		}
		CHECK(r == 0, "resize %lu -> %lu blocks: %ld", old, t, r);
		CHECK(!kg_fs_error(m), "filesystem error after resize");
		CHECK(size_ok(kg_blocks(m), t, old, &s0),
		      "resize to %lu gave %lu blocks", t, kg_blocks(m));
		t_last = kg_blocks(m);
		snprintf(name, sizeof(name), "/after%d", k);
		CHECK(add_file(m, fs, name, 200000) == 0, "write after");
		CHECK(fill(m, fs, name + 1, 30, 48ul << 20) == 0, "fill");
		CHECK(check_files(m, fs) == 0, "files after resize");
		CHECK(umount_img(&d, m) == 0, "unmount");
		m = NULL;
		CHECK(fsck_clean(img), "e2fsck after resize to %lu", t);
		CHECK(sbinfo(img, &s1) == 0, "dumpe2fs");
		CHECK(s1.blocks == t_last, "dumpe2fs: %lu blocks, driver %lu",
		      s1.blocks, t_last);
		CHECK(s1.inodes == s1.groups * s1.ipg,
		      "dumpe2fs: %lu inodes, %lu groups of %lu", s1.inodes,
		      s1.groups, s1.ipg);

		/* resize2fs offline on the copy: same size? */
		if (run(g_tmplog, "resize2fs -f '%s' %lu", off, t) ==
			    0 &&
		    sbinfo(off, &so) == 0)
			printf("  %-28s %8lu -> %8lu blocks (resize2fs offline: "
			       "%lu, %lu inodes vs %lu), reserved GDT %lu -> "
			       "%lu%s\n",
			       c->name, old, s1.blocks, so.blocks, so.inodes,
			       s1.inodes, s0.rgdt, s1.rgdt,
			       has_feature(&s1, "meta_bg") &&
					       !has_feature(&s0, "meta_bg") ?
				       ", now meta_bg" :
				       "");
		unlink(off);

		m = mount_img(&d, img, 0, NULL, &err);
		CHECK(m, "remount: %d", err);
		CHECK(kg_blocks(m) == t_last, "remount size");
	}
	if (m) {
		CHECK(check_files(m, fs) == 0, "files at the end");
		CHECK(umount_img(&d, m) == 0, "unmount");
		m = NULL;
	}
	CHECK(fsck_clean(img), "e2fsck at the end");
	CHECK(kg_warnings() == w0, "kernel warnings");
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	if (ok || !g_keep) {
		unlink(img);
		unlink(off);
	}
	free(fs);
}

/* ---- the refusals ------------------------------------------------------------------- */

static void negative_cases(void)
{
	char img[600];
	struct dev d;
	kg_mount *m = NULL;
	int err, ok = 0;
	unsigned long b;
	uint64_t v;
	uint32_t v32;

	g_case = "refusals";
	if (!selected(g_case))
		return;
	snprintf(img, sizeof(img), "%s/neg.img", g_work);
	CHECK(make_image(img, 512ul << 20, "-t ext4", 256ul << 10) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	b = kg_blocks(m);
	CHECK(resize_to(m, b - 1000) == -EINVAL, "shrink");
	CHECK(resize_to(m, b) == 0, "same size");
	CHECK(resize_to(m, (512ul << 20) / 4096 + 1) == -ENOSPC,
	      "past the device");
	CHECK(resize_to(m, 0) == -ENOSPC, "zero");
	kg_set_capable(0);
	CHECK(resize_to(m, b + 1000) == -EPERM, "unprivileged");
	v32 = (uint32_t)(b + 10);
	CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_EXTEND, &v32) == -EPERM,
	      "unprivileged extend");
	kg_set_capable(1);
	kg_set_resizing(m, 1);
	CHECK(resize_to(m, b + 1000) == -EBUSY, "second resize");
	kg_set_resizing(m, 0);
	CHECK(kg_ioctl(m, "/", 0x40086699ul, &v) == -ENOTTY, "other request");
	CHECK(kg_ioctl(m, "/", EXT4_IOC_RESIZE_FS, NULL) == -EFAULT,
	      "bad pointer");
	/* GROUP_EXTEND past the last group; GROUP_ADD of a wrong group. */
	v32 = (uint32_t)(b + 40000);
	CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_EXTEND, &v32) == -EPERM,
	      "extend a full last group");
	{
		struct new_group_input in = { 0 };

		in.group = 5;
		in.block_bitmap = b + 10;
		in.inode_bitmap = b + 11;
		in.inode_table = b + 12;
		in.blocks_count = 32768;
		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in) == -EINVAL,
		      "add a group that is not the next");
		/* The next group, larger than a group or empty. */
		in.group = (uint32_t)kg_groups(m);
		in.block_bitmap = b;
		in.inode_bitmap = b + 1;
		in.inode_table = b + 2;
		in.blocks_count = 32769;
		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in) == -EINVAL,
		      "add a group larger than a group");
		in.blocks_count = 0;
		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in) == -EINVAL,
		      "add an empty group");
		/* Its bitmap on the table of another group. */
		in.blocks_count = 32768;
		in.block_bitmap = 5;
		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in) == -EINVAL,
		      "add a group with its bitmap outside");
		in.block_bitmap = b + 2;
		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in) == -EINVAL,
		      "add a group with its bitmap in its inode table");
	}
	CHECK(kg_blocks(m) == b, "size unchanged");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	/* Read-only. */
	m = mount_img(&d, img, 1, NULL, &err);
	CHECK(m, "mount ro: %d", err);
	CHECK(resize_to(m, b + 1000) == -EROFS, "read-only");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(fsck_clean(img), "e2fsck");
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
}

/* ---- a journal too small for a batch ------------------------------------------- */

/* So many reserved descriptor blocks that one group's transaction does not
 * fit the journal: refused, as it would not be atomic. */
static void small_journal_case(void)
{
	char img[600];
	struct dev d;
	kg_mount *m = NULL;
	int err, ok = 0;
	unsigned long b;

	g_case = "small-journal";
	if (!selected(g_case))
		return;
	snprintf(img, sizeof(img), "%s/smallj.img", g_work);
	CHECK(make_image(img, 2048ul << 20,
			 "-t ext4 -J size=4 -E resize=4000000000",
			 200ul << 10) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	b = kg_blocks(m);
	CHECK(resize_to(m, (400ul << 20) / 4096) == -EINVAL,
	      "resize with a journal too small");
	CHECK(kg_blocks(m) == b, "size unchanged");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(fsck_clean(img), "e2fsck");
	printf("  %-28s refused\n", g_case);
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
}

/* ---- a filesystem in a partition of a disk ------------------------------------- */

/* The driver finds the filesystem in a GPT partition of the whole disk: it
 * grows up to the partition's end, never into the next partition. */
static void partition_case(void)
{
	char img[600], part[600], other[600], other2[600];
	struct dev d;
	struct sbinfo s;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	const unsigned long p_start = 2048, p_len = 409600; /* 200 MiB */

	g_case = "gpt-partition";
	if (!selected(g_case)) {
		free(fs);
		return;
	}
	snprintf(img, sizeof(img), "%s/disk.img", g_work);
	snprintf(part, sizeof(part), "%s/disk-p1.img", g_work);
	snprintf(other, sizeof(other), "%s/disk-p2.bin", g_work);
	snprintf(other2, sizeof(other2), "%s/disk-p2-after.bin", g_work);
	unlink(img);
	CHECK(run(g_tmplog, "truncate -s 1G '%s'", img) == 0, "truncate");
	CHECK(run(g_tmplog,
		  "printf 'label: gpt\\nstart=%lu, size=%lu\\n"
		  "start=%lu, size=%lu\\n' | sfdisk -q '%s'",
		  p_start, p_len, p_start + p_len, p_len, img) == 0,
	      "sfdisk");
	/* The second partition holds something that must stay. */
	CHECK(run(g_tmplog,
		  "head -c 4194304 /dev/urandom > '%s' && dd if='%s' of='%s' "
		  "bs=512 seek=%lu conv=notrunc status=none",
		  other, other, img, p_start + p_len) == 0,
	      "fill partition 2");
	CHECK(run(g_tmplog, "mke2fs -q -F -t ext4 -E offset=%lu "
			    "'%s' 100M",
		  p_start * 512, img) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(add_file(m, fs, "/a", 3000000) == 0, "write");
	CHECK(resize_to(m, (p_len * 512 + 4096 * 1024) / 4096) == -ENOSPC,
	      "grow past the partition's end");
	CHECK(resize_to(m, p_len * 512 / 4096) == 0, "grow to the partition");
	CHECK(add_file(m, fs, "/b", 60000000) == 0, "write");
	CHECK(check_files(m, fs) == 0, "files");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(run(g_tmplog,
		  "dd if='%s' of='%s' bs=512 skip=%lu count=%lu conv=sparse "
		  "status=none && dd if='%s' of='%s' bs=512 skip=%lu count=8192 "
		  "status=none && cmp -s '%s' '%s'",
		  img, part, p_start, p_len, img, other2, p_start + p_len,
		  other, other2) == 0,
	      "the next partition is untouched");
	CHECK(fsck_clean(part), "e2fsck");
	CHECK(sbinfo(part, &s) == 0, "dumpe2fs");
	CHECK(s.blocks == p_len * 512 / 4096, "blocks %lu", s.blocks);
	printf("  %-28s grown to the end of its partition\n", g_case);
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	unlink(part);
	unlink(other);
	unlink(other2);
	free(fs);
}

/* The partition grows while the filesystem in it is mounted (the disk
 * itself mounted, the filesystem found in its partition table): the resize
 * after it may use the new length, not the one seen at the mount. */
static void partition_grow_case(void)
{
	char img[600], part[600];
	struct dev d;
	struct sbinfo s;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	const unsigned long p_start = 2048, p_len = 409600; /* 200 MiB */
	const unsigned long p_len2 = 1228800; /* 600 MiB */

	g_case = "gpt-partition-grown";
	if (!selected(g_case)) {
		free(fs);
		return;
	}
	snprintf(img, sizeof(img), "%s/disk-grow.img", g_work);
	snprintf(part, sizeof(part), "%s/disk-grow-p1.img", g_work);
	unlink(img);
	CHECK(run(g_tmplog, "truncate -s 1G '%s'", img) == 0, "truncate");
	CHECK(run(g_tmplog,
		  "printf 'label: gpt\nstart=%lu, size=%lu\n' | sfdisk -q '%s'",
		  p_start, p_len, img) == 0,
	      "sfdisk");
	CHECK(run(g_tmplog, "mke2fs -q -F -t ext4 -E offset=%lu "
			    "'%s' 100M",
		  p_start * 512, img) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(add_file(m, fs, "/a", 3000000) == 0, "write");
	CHECK(resize_to(m, 300ul * 256) == -ENOSPC,
	      "grow past the partition's end");
	CHECK(run(g_tmplog,
		  "printf 'size=%lu\n' | sfdisk -q -N 1 --no-reread '%s'",
		  p_len2, img) == 0,
	      "sfdisk: grow partition 1");
	CHECK(resize_to(m, (p_len2 * 512 + 4096 * 1024) / 4096) == -ENOSPC,
	      "grow past the grown partition's end");
	CHECK(resize_to(m, p_len2 * 512 / 4096) == 0,
	      "grow to the grown partition");
	CHECK(add_file(m, fs, "/b", 60000000) == 0, "write");
	CHECK(check_files(m, fs) == 0, "files");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(run(g_tmplog,
		  "dd if='%s' of='%s' bs=512 skip=%lu count=%lu conv=sparse "
		  "status=none",
		  img, part, p_start, p_len2) == 0,
	      "extract the partition");
	CHECK(fsck_clean(part), "e2fsck");
	CHECK(sbinfo(part, &s) == 0, "dumpe2fs");
	CHECK(s.blocks == p_len2 * 512 / 4096, "blocks %lu", s.blocks);
	printf("  %-28s grown to the end of its grown partition\n", g_case);
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	unlink(part);
	free(fs);
}

/* A journal in a partition whose replayed superblock claims more blocks
 * than the partition holds, and a block past the partition's end: the
 * replay writes nothing outside the partition (the next one keeps its
 * bytes), whether or not the filesystem then mounts. */
static void partition_replay_case(void)
{
	char img[600], p1[600], tmp[600], blk[600], cmds[600];
	char other[600], other2[600];
	struct dev d;
	kg_mount *m = NULL;
	int err, ok = 0;
	FILE *f;
	const unsigned long p_start = 2048, p_len = 409600; /* 200 MiB */
	const unsigned long beyond = 51300; /* a 4k block in partition 2 */

	g_case = "gpt-partition-replay";
	if (!selected(g_case))
		return;
	snprintf(img, sizeof(img), "%s/disk-rp.img", g_work);
	snprintf(p1, sizeof(p1), "%s/disk-rp-p1.img", g_work);
	snprintf(tmp, sizeof(tmp), "%s/disk-rp-tmp.img", g_work);
	snprintf(blk, sizeof(blk), "%s/disk-rp.sb", g_work);
	snprintf(cmds, sizeof(cmds), "%s/disk-rp.cmds", g_work);
	snprintf(other, sizeof(other), "%s/disk-rp-p2.bin", g_work);
	snprintf(other2, sizeof(other2), "%s/disk-rp-p2-after.bin", g_work);
	unlink(img);
	CHECK(make_image(p1, p_len * 512, "-t ext4", 100ul << 10) == 0,
	      "mke2fs");
	/* The superblock as a resize to 300 MiB commits it, and the journal
	 * holding it and a block past the partition (written on a copy grown
	 * offline, where that block exists; the journal stays in place). */
	CHECK(copy_file(p1, tmp) == 0, "copy");
	CHECK(run(g_tmplog, "truncate -s 300M '%s' && resize2fs -f '%s' 300M",
		  tmp, tmp) == 0,
	      "resize2fs");
	CHECK(run(g_tmplog, "dd if='%s' of='%s' bs=4096 count=1 status=none",
		  tmp, blk) == 0,
	      "dd");
	CHECK(run(g_tmplog, "head -c 4096 /dev/urandom | dd of='%s' bs=4096 "
			    "seek=1 conv=notrunc status=none",
		  blk) == 0,
	      "junk");
	/* One transaction: the superblock first, then the block past the
	 * partition. */
	f = fopen(cmds, "w");
	CHECK(f, "cmds");
	fprintf(f, "jo\njw -b 0,%lu %s\njc\n", beyond, blk);
	fclose(f);
	CHECK(run(g_tmplog, "debugfs -w -f '%s' '%s'", cmds, tmp) == 0,
	      "debugfs journal write");
	CHECK(run(g_tmplog,
		  "debugfs -R 'blocks <8>' '%s' | tr ' ' '\\n' | grep . | "
		  "awk 'NR==1{s=$1;p=$1;next} $1!=p+1{print s, p-s+1; s=$1} "
		  "{p=$1} END{print s, p-s+1}' | while read s n; do "
		  "dd if='%s' of='%s' bs=4096 skip=$s seek=$s count=$n "
		  "conv=notrunc status=none || exit 1; done && "
		  "debugfs -w -R 'feature needs_recovery' '%s'",
		  tmp, tmp, p1, p1) == 0,
	      "the journal into partition 1");
	CHECK(run(g_tmplog, "truncate -s 1G '%s'", img) == 0, "truncate");
	CHECK(run(g_tmplog,
		  "printf 'label: gpt\nstart=%lu, size=%lu\n"
		  "start=%lu, size=%lu\n' | sfdisk -q '%s'",
		  p_start, p_len, p_start + p_len, p_len, img) == 0,
	      "sfdisk");
	CHECK(run(g_tmplog,
		  "dd if='%s' of='%s' bs=512 seek=%lu conv=notrunc,sparse "
		  "status=none",
		  p1, img, p_start) == 0,
	      "partition 1");
	CHECK(run(g_tmplog,
		  "head -c 8388608 /dev/urandom > '%s' && dd if='%s' of='%s' "
		  "bs=512 seek=%lu conv=notrunc status=none",
		  other, other, img, p_start + p_len) == 0,
	      "fill partition 2");
	m = mount_img(&d, img, 0, NULL, &err);
	if (m) {
		CHECK(umount_img(&d, m) == 0, "unmount");
		m = NULL;
	}
	CHECK(run(g_tmplog,
		  "dd if='%s' of='%s' bs=512 skip=%lu count=16384 status=none "
		  "&& cmp -s '%s' '%s'",
		  img, other2, p_start + p_len, other, other2) == 0,
	      "the replay wrote into the next partition");
	printf("  %-28s nothing written past the partition\n", g_case);
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	unlink(p1);
	unlink(tmp);
	unlink(blk);
	unlink(cmds);
	unlink(other);
	unlink(other2);
}

/* ---- a superblock committed by another writer ------------------------------------ */

/* Other writers of the filesystem commit the superblock for many reasons -- a
 * feature set the first time it is used, among them.  The journal of such
 * a commit (made with debugfs's journal writer) must replay and mount:
 * known features are taken, an unknown read-only compatible one makes the
 * mount read-only, an unknown incompatible one refuses it. */
enum { RSB_RW, RSB_RO, RSB_REFUSED };
/* The journaled superblock's checksum is stale; the superblock in place
 * has a newer error record. */
#define RSB_STALE_CSUM 1
#define RSB_NEWER_ERRORS 2

static void replayed_sb_case(const char *name, const char *mkfs,
			     unsigned long fs_kb, const char *change,
			     int expect, const char *want, int flags)
{
	char img[600], tmp[600], blk[600], cmds[600];
	struct dev d;
	struct sbinfo s;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	unsigned long nr;
	FILE *f;

	g_case = name;
	if (!selected(name)) {
		free(fs);
		return;
	}
	snprintf(img, sizeof(img), "%s/%s.img", g_work, name);
	snprintf(tmp, sizeof(tmp), "%s/%s.tmp.img", g_work, name);
	snprintf(blk, sizeof(blk), "%s/%s.sb", g_work, name);
	snprintf(cmds, sizeof(cmds), "%s/%s.cmds", g_work, name);
	CHECK(make_image(img, 300ul << 20, mkfs, fs_kb) == 0, "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(kg_mkdir(m, "/d") == 0, "mkdir");
	CHECK(add_file(m, fs, "/d/a", 700000) == 0, "write");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(sbinfo(img, &s) == 0, "dumpe2fs");
	CHECK(!want || !has_feature(&s, want), "%s already there", want);
	/* The changed superblock's block, committed to the journal. */
	nr = s.bsize == 1024 ? 1 : 0;
	CHECK(copy_file(img, tmp) == 0, "copy");
	CHECK(run(g_tmplog, "debugfs -w -R '%s' '%s'", change, tmp) == 0,
	      "debugfs %s", change);
	CHECK(run(g_tmplog, "dd if='%s' of='%s' bs=%lu skip=%lu count=1 "
			    "status=none",
		  tmp, blk, s.bsize, nr) == 0,
	      "dd");
	if (flags & RSB_STALE_CSUM) {
		/* s_checksum, the superblock's last 4 bytes */
		unsigned long off = 1024 - nr * s.bsize + 0x3FC;

		CHECK(run(g_tmplog, "printf '\\001\\002\\003\\004' | dd "
				    "of='%s' bs=1 seek=%lu conv=notrunc "
				    "status=none",
			  blk, off) == 0,
		      "stale checksum");
	}
	f = fopen(cmds, "w");
	CHECK(f, "cmds");
	fprintf(f, "jo\njw -b %lu %s\njc\n", nr, blk);
	fclose(f);
	CHECK(run(g_tmplog, "debugfs -w -f '%s' '%s'", cmds, img) == 0,
	      "debugfs journal write");
	if (flags & RSB_NEWER_ERRORS)
		CHECK(run(g_tmplog, "debugfs -w -R 'ssv error_count 7' '%s'",
			  img) == 0 &&
			      run(g_tmplog,
				  "debugfs -w -R 'ssv last_error_time "
				  "20261201000000' '%s'",
				  img) == 0,
		      "error record");
	if (flags & RSB_STALE_CSUM)
		/* The needs-recovery flag lost (a device cache kept the log
		 * but not the flag): the mount replays all the same, and
		 * writes the superblock no more -- what the replay wrote
		 * stays as it is. */
		CHECK(run(g_tmplog,
			  "debugfs -w -R 'feature -needs_recovery' '%s'",
			  img) == 0,
		      "debugfs feature");
	CHECK(sbinfo(img, &s) == 0, "dumpe2fs");
	CHECK((flags & RSB_STALE_CSUM) || has_feature(&s, "needs_recovery"),
	      "no recovery needed");

	m = mount_img(&d, img, 0, NULL, &err);
	if (expect == RSB_REFUSED) {
		CHECK(!m, "mounted with an unknown incompatible feature");
		printf("  %-28s refused\n", name);
		ok = 1;
		goto out;
	}
	CHECK(m, "mount after the replay: %d", err);
	/* The superblock as the replay stored it: a valid checksum. */
	CHECK(!(flags & RSB_STALE_CSUM) ||
		      run(g_tmplog, "dumpe2fs -h '%s'", img) == 0,
	      "the replayed superblock's checksum on disk");
	CHECK(check_files(m, fs) == 0, "files");
	if (expect == RSB_RO) {
		CHECK(kg_write_file(m, "/b", 1000, 5) != 0,
		      "written with an unknown read-only feature");
		CHECK(umount_img(&d, m) == 0, "unmount");
		m = NULL;
		printf("  %-28s read-only\n", name);
		ok = 1;
		goto out;
	}
	CHECK(add_file(m, fs, "/b", 2000000) == 0, "write");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(fsck_clean(img), "e2fsck");
	CHECK(sbinfo(img, &s) == 0, "dumpe2fs");
	CHECK(has_feature(&s, want), "%s lost", want);
	CHECK(!has_feature(&s, "needs_recovery"), "still needs recovery");
	if (flags & RSB_NEWER_ERRORS)
		CHECK(s.errors >= 7, "error count %lu, not the newer 7",
		      s.errors);
	printf("  %-28s mounted with %s\n", name, want);
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	unlink(tmp);
	unlink(blk);
	unlink(cmds);
	free(fs);
}

/* ---- the older protocol: GROUP_EXTEND, then GROUP_ADD ---------------------------- */

static int is_power(unsigned long g, unsigned long b)
{
	unsigned long x = b;

	while (x < g)
		x *= b;
	return x == g;
}

static int group_has_super(const struct sbinfo *s, unsigned long g)
{
	if (g <= 1 || !has_feature(s, "sparse_super"))
		return 1;
	return is_power(g, 3) || is_power(g, 5) || is_power(g, 7);
}

static void group_add_case(const char *name, const char *mkfs,
			   unsigned long fs_kb, unsigned long dev_mb,
			   int add_groups)
{
	char img[600];
	struct dev d;
	struct sbinfo s;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;

	g_case = name;
	if (!selected(name)) {
		free(fs);
		return;
	}
	snprintf(img, sizeof(img), "%s/%s.img", g_work, name);
	CHECK(make_image(img, dev_mb << 20, mkfs, fs_kb) == 0, "mke2fs");
	CHECK(sbinfo(img, &s) == 0, "dumpe2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(add_file(m, fs, "/a", 300000) == 0, "write");
	{
		/* Fill the last group. */
		unsigned long full = s.fdb + s.groups * s.bpg;
		uint32_t v = (uint32_t)full;

		CHECK(kg_ioctl(m, "/", EXT4_IOC_GROUP_EXTEND, &v) == 0,
		      "extend to %lu", full);
		CHECK(kg_blocks(m) == full, "extended to %lu", kg_blocks(m));
	}
	for (int k = 0; k < add_groups; k++) {
		unsigned long g = kg_groups(m);
		unsigned long first = s.fdb + g * s.bpg;
		unsigned long per_block = s.bsize / (has_feature(&s, "64bit") ?
							     64 :
							     32);
		unsigned long gdb = (g + per_block - 1) / per_block;
		unsigned long base = first;
		struct new_group_input in = { 0 };
		long r;

		/* The descriptor blocks of today: the new group's descriptor
		 * goes into the last of them (this test stays inside it). */
		if (group_has_super(&s, g))
			base += 1 + gdb + s.rgdt;
		in.group = (uint32_t)g;
		in.block_bitmap = base;
		in.inode_bitmap = base + 1;
		in.inode_table = base + 2;
		in.blocks_count = (uint32_t)s.bpg;
		in.reserved_blocks = (uint16_t)(s.bpg * 5 / 100);
		r = kg_ioctl(m, "/", EXT4_IOC_GROUP_ADD, &in);
		CHECK(r == 0, "add group %lu (bb %lu): %ld", g,
		      (unsigned long)in.block_bitmap, r);
		CHECK(kg_groups(m) == g + 1, "groups %lu", kg_groups(m));
		{
			char name[48];

			snprintf(name, sizeof(name), "/group%lu", g);
			CHECK(add_file(m, fs, name, 2000000) == 0, "write");
		}
	}
	CHECK(fill(m, fs, "fill", 40, 64ul << 20) == 0, "fill");
	CHECK(check_files(m, fs) == 0, "files");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(fsck_clean(img), "e2fsck");
	{
		struct sbinfo s1;

		CHECK(sbinfo(img, &s1) == 0, "dumpe2fs");
		CHECK(s1.groups == s.groups + (unsigned long)add_groups,
		      "groups %lu", s1.groups);
		printf("  %-28s %8lu -> %8lu blocks by GROUP_EXTEND + %d x "
		       "GROUP_ADD\n",
		       name, s.blocks, s1.blocks, add_groups);
	}
	ok = 1;
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	free(fs);
}

/* ---- concurrency ---------------------------------------------------------------- */

struct writer {
	kg_mount *m;
	int id;
	volatile int *stop;
	long rounds, errors;
};

static void *writer_main(void *arg)
{
	struct writer *w = arg;
	char name[48];
	unsigned long size;

	kg_task_enter();
	while (!*w->stop) {
		snprintf(name, sizeof(name), "/w%d-%ld", w->id, w->rounds % 6);
		size = 50000ul + (unsigned long)(w->rounds % 5) * 400000ul;
		if (kg_write_file(w->m, name, size, (unsigned)w->rounds) ||
		    kg_check_file(w->m, name, size, (unsigned)w->rounds))
			w->errors++;
		if (w->rounds % 7 == 3 && kg_unlink(w->m, name))
			w->errors++;
		if (w->rounds % 11 == 5)
			kg_sync(w->m);
		w->rounds++;
	}
	return NULL;
}

struct racer {
	kg_mount *m;
	uint64_t to;
	long r;
	pthread_barrier_t *bar;
};

static void *racer_main(void *arg)
{
	struct racer *x = arg;

	kg_task_enter();
	pthread_barrier_wait(x->bar);
	x->r = resize_to(x->m, x->to);
	return NULL;
}

static void concurrency_case(void)
{
	char img[600];
	struct dev d;
	kg_mount *m = NULL;
	int err, ok = 0;
	volatile int stop = 0;
	struct writer w[3];
	pthread_t th[3];
	int started = 0;
	unsigned long t;

	g_case = "concurrent";
	if (!selected(g_case))
		return;
	snprintf(img, sizeof(img), "%s/conc.img", g_work);
	CHECK(make_image(img, 4096ul << 20, "-t ext4 -G 4", 200ul << 10) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	for (int i = 0; i < 3; i++) {
		w[i] = (struct writer){ m, i, &stop, 0, 0 };
		if (pthread_create(&th[i], NULL, writer_main, &w[i]))
			break;
		started++;
	}
	/* Grow in steps under the writers. */
	for (t = (200ul << 10) / 4; t < (3072ul << 20) / 4096;
	     t += (300ul << 20) / 4096) {
		long r = resize_to(m, t);

		CHECK(r == 0, "resize to %lu: %ld", t, r);
	}
	/* Two at once: one of them grows it, the other is turned away or
	 * finds it grown. */
	{
		pthread_barrier_t bar;
		struct racer x[2];
		pthread_t rt[2];

		pthread_barrier_init(&bar, NULL, 2);
		for (int i = 0; i < 2; i++) {
			x[i] = (struct racer){ m, (4096ul << 20) / 4096, 0,
					       &bar };
			pthread_create(&rt[i], NULL, racer_main, &x[i]);
		}
		for (int i = 0; i < 2; i++)
			pthread_join(rt[i], NULL);
		pthread_barrier_destroy(&bar);
		CHECK((x[0].r == 0 || x[0].r == -EBUSY) &&
			      (x[1].r == 0 || x[1].r == -EBUSY) &&
			      (x[0].r == 0 || x[1].r == 0),
		      "racing resizes: %ld %ld", x[0].r, x[1].r);
		if (kg_blocks(m) != (4096ul << 20) / 4096)
			CHECK(resize_to(m, (4096ul << 20) / 4096) == 0,
			      "finish");
		CHECK(kg_blocks(m) == (4096ul << 20) / 4096, "size %lu",
		      kg_blocks(m));
	}
	stop = 1;
	for (int i = 0; i < started; i++)
		pthread_join(th[i], NULL);
	started = 0;
	for (int i = 0; i < 3; i++)
		CHECK(w[i].errors == 0, "writer %d: %ld errors in %ld rounds",
		      i, w[i].errors, w[i].rounds);
	printf("  %-28s writers did %ld/%ld/%ld rounds during the resizes\n",
	       g_case, w[0].rounds, w[1].rounds, w[2].rounds);
	CHECK(!kg_fs_error(m), "filesystem error");
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(fsck_clean(img), "e2fsck");
	ok = 1;
out:
	stop = 1;
	for (int i = 0; i < started; i++)
		pthread_join(th[i], NULL);
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
}

/* ---- the crash sweep ------------------------------------------------------------- */

struct ccase {
	const char *name;
	const char *mkfs;
	unsigned long fs_kb, dev_mb, target_kb;
};

/* One crash: power fails before write `n' of the resize. */
static int crash_point(const struct ccase *c, const char *base,
		       const struct fileset *fs, long n, int keep_mode,
		       unsigned long old_blocks, unsigned long t,
		       long *writes_out)
{
	char live[600], crashed[600], host[600];
	struct dev d;
	kg_mount *m;
	int err, ok = 0;
	long r;

	snprintf(live, sizeof(live), "%s/%s.live.img", g_work, c->name);
	snprintf(crashed, sizeof(crashed), "%s/%s.crash.img", g_work,
		 c->name);
	snprintf(host, sizeof(host), "%s/%s.host.img", g_work, c->name);
	if (copy_file(base, live)) {
		FAIL("copy of the base image");
		return 0;
	}
	m = mount_img(&d, live, 0, NULL, &err);
	if (!m) {
		FAIL("mount: %d", err);
		return 0;
	}
	snprintf(d.crash_path, sizeof(d.crash_path), "%s", crashed);
	d.keep_mode = keep_mode;
	d.rng = (unsigned)n * 2654435761u + 1u;
	d.crash_at = n;
	d.armed = 1;
	r = resize_to(m, t);
	pthread_mutex_lock(&d.lock);
	if (!d.crashed)
		dev_crash(&d);
	pthread_mutex_unlock(&d.lock);
	if (writes_out)
		*writes_out = d.writes;
	if (r != 0) {
		FAIL("resize: %ld", r);
		umount_img(&d, m);
		return 0;
	}
	/* The system goes on as if nothing happened; its later writes reach
	 * only the live image. */
	umount_img(&d, m);
	unlink(live);

	/* e2fsck's own replay must leave a clean filesystem as well. */
	if (copy_file(crashed, host) ||
	    run(g_tmplog, "e2fsck -y -E journal_only '%s'", host) >
		    1) {
		FAIL("e2fsck journal replay at write %ld", n);
		show_file(g_tmplog, 30);
		goto out;
	}
	if (!fsck_clean(host)) {
		FAIL("e2fsck after e2fsck's replay, crash at write %ld/%d", n,
		     keep_mode);
		goto out;
	}
	unlink(host);

	/* The driver's replay. */
	m = mount_img(&d, crashed, 0, NULL, &err);
	if (!m) {
		FAIL("mount after crash at write %ld: %d", n, err);
		goto out;
	}
	{
		unsigned long b = kg_blocks(m);

		if (b < old_blocks || b > t) {
			FAIL("crash at %ld: %lu blocks, not in [%lu, %lu]", n,
			     b, old_blocks, t);
			umount_img(&d, m);
			goto out;
		}
	}
	if (check_files(m, fs)) {
		FAIL("files after crash at write %ld", n);
		umount_img(&d, m);
		goto out;
	}
	r = resize_to(m, t);
	if (r != 0 || kg_fs_error(m)) {
		FAIL("resize after crash at write %ld: %ld", n, r);
		umount_img(&d, m);
		goto out;
	}
	if (kg_write_file(m, "/post", 3000000, 99) ||
	    kg_check_file(m, "/post", 3000000, 99)) {
		FAIL("write after crash at write %ld", n);
		umount_img(&d, m);
		goto out;
	}
	if (umount_img(&d, m)) {
		FAIL("unmount");
		goto out;
	}
	if (!fsck_clean(crashed)) {
		FAIL("e2fsck after the driver's replay, crash at write %ld/%d",
		     n, keep_mode);
		goto out;
	}
	ok = 1;
	PASS();
out:
	if (!ok)
		dump_log();
	if (ok || !g_keep) {
		unlink(crashed);
		unlink(host);
	}
	return ok;
}

static void crash_case(const struct ccase *c)
{
	struct ccase mine = *c;
	int me;
	char base[600];
	struct dev d;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	long writes = 0, fails0 = g_fail, points = 0;
	unsigned long old, t;

	g_case = c->name;
	snprintf(base, sizeof(base), "%s/%s.base.img", g_work, c->name);
	CHECK(make_image(base, c->dev_mb << 20, c->mkfs, c->fs_kb) == 0,
	      "mke2fs");
	m = mount_img(&d, base, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(kg_mkdir(m, "/d") == 0, "mkdir");
	for (int i = 0; i < 5; i++) {
		char name[48];

		snprintf(name, sizeof(name), "/d/f%d", i);
		CHECK(add_file(m, fs, name, 5000ul + 90000ul * i) == 0,
		      "write");
	}
	old = kg_blocks(m);
	t = c->target_kb * 1024 / kg_block_size(m);
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;

	/* How many writes the whole resize makes. */
	CHECK(crash_point(c, base, fs, 1l << 40, 0, old, t, &writes),
	      "uninterrupted run");
	/* Every write when there are few (the ordered model), a sample of
	 * them otherwise; the random-subset model on a sample. */
	me = split();
	mine.name = own_name(c->name);
	for (int keep = 0; keep < 2; keep++) {
		long step = keep == 0 ? (writes <= 300 ? 1 : writes / 300 + 1) :
					writes / 100 + 1;

		for (long n = 0; n <= writes; n += step) {
			if (g_crash_only >= 0 &&
			    (n != g_crash_only || keep != 0))
				continue;
			if (points++ % g_jobs != me)
				continue;
			if (!crash_point(&mine, base, fs, n, keep, old, t, NULL) &&
			    g_fail - fails0 > 3)
				goto done;
		}
	}
done:
	join(me);
	printf("  %-28s %ld writes, %ld crash points, %ld failed\n", c->name,
	       writes, points, g_fail - fails0);
	ok = g_fail == fails0;
out:
	if (m)
		umount_img(&d, m);
	if (ok || !g_keep)
		unlink(base);
	free(fs);
}

/* ---- allocation failures ---------------------------------------------------------- */

/* One resize with kernel allocation `k' failing (or every one from it on):
 * it completes, or fails with ENOMEM leaving a consistent filesystem --
 * on disk as it stands right then (as after a power loss: replayed by
 * e2fsck and by the driver), and in memory (it grows on and unmounts
 * clean).  *allocs: how many allocations the resize made. */
static int oom_point(const struct ccase *c, const char *base,
		     const struct fileset *fs, long k, int from_on,
		     unsigned long old_blocks, unsigned long t, long *allocs)
{
	char live[600], snap[600], host[600];
	struct dev d;
	kg_mount *m;
	int err, ok = 0;
	long r;

	snprintf(live, sizeof(live), "%s/%s.live.img", g_work, c->name);
	snprintf(snap, sizeof(snap), "%s/%s.snap.img", g_work, c->name);
	snprintf(host, sizeof(host), "%s/%s.host.img", g_work, c->name);
	if (copy_file(base, live)) {
		FAIL("copy of the base image");
		return 0;
	}
	m = mount_img(&d, live, 0, NULL, &err);
	if (!m) {
		FAIL("mount: %d", err);
		return 0;
	}
	kg_fail_alloc(k, from_on);
	r = resize_to(m, t);
	if (allocs)
		*allocs = kg_allocs();
	kg_fail_alloc_off();
	/* With every allocation failing from a point on, the journal's
	 * writer cannot map its log blocks either: the commit fails (EIO)
	 * and the batch stays for the next one. */
	if (r != 0 && r != -ENOMEM && !(from_on && r == -EIO)) {
		FAIL("resize with allocation %ld%s failing: %ld", k,
		     from_on ? " on" : "", r);
		umount_img(&d, m);
		goto out;
	}
	if (kg_fs_error(m)) {
		FAIL("filesystem error after allocation %ld%s failed", k,
		     from_on ? " on" : "");
		umount_img(&d, m);
		goto out;
	}
	/* The request is over, whatever it left to commit: the rules of its
	 * window are off, and an aborted journal is never left writable. */
	if (kg_resize_window(m) ||
	    (kg_journal_aborted(m) && !kg_read_only(m))) {
		FAIL("after allocation %ld%s failed: window %d, journal "
		     "aborted %d, read-only %d",
		     k, from_on ? " on" : "", kg_resize_window(m),
		     kg_journal_aborted(m), kg_read_only(m));
		umount_img(&d, m);
		goto out;
	}
	/* What the disk holds now. */
	if (copy_file(live, snap)) {
		FAIL("copy of the disk");
		umount_img(&d, m);
		goto out;
	}
	/* An ordinary operation with the failed request's commit pending. */
	if (kg_write_file(m, "/between", 300000, 98)) {
		FAIL("write after allocation %ld%s failed", k,
		     from_on ? " on" : "");
		umount_img(&d, m);
		goto out;
	}
	r = resize_to(m, t);
	if (r != 0 || kg_blocks(m) != t) {
		FAIL("resize after allocation %ld%s failed: %ld (%lu blocks)",
		     k, from_on ? " on" : "", r, kg_blocks(m));
		umount_img(&d, m);
		goto out;
	}
	if (check_files(m, fs) || kg_check_file(m, "/between", 300000, 98) ||
	    kg_write_file(m, "/post", 3000000, 99) ||
	    kg_check_file(m, "/post", 3000000, 99)) {
		FAIL("files after allocation %ld%s failed", k,
		     from_on ? " on" : "");
		umount_img(&d, m);
		goto out;
	}
	if (umount_img(&d, m)) {
		FAIL("unmount");
		goto out;
	}
	if (!fsck_clean(live)) {
		FAIL("e2fsck after allocation %ld%s failed", k,
		     from_on ? " on" : "");
		goto out;
	}
	/* The disk at the moment the resize returned. */
	if (copy_file(snap, host) ||
	    run(g_tmplog, "e2fsck -y -E journal_only '%s'", host) >
		    1 ||
	    !fsck_clean(host)) {
		FAIL("e2fsck of the disk after allocation %ld%s failed", k,
		     from_on ? " on" : "");
		goto out;
	}
	m = mount_img(&d, snap, 0, NULL, &err);
	if (!m) {
		FAIL("mount of the disk after allocation %ld%s failed: %d", k,
		     from_on ? " on" : "", err);
		goto out;
	}
	if (kg_blocks(m) < old_blocks || kg_blocks(m) > t ||
	    check_files(m, fs) || resize_to(m, t) != 0) {
		FAIL("the disk after allocation %ld%s failed: %lu blocks", k,
		     from_on ? " on" : "", kg_blocks(m));
		umount_img(&d, m);
		goto out;
	}
	if (umount_img(&d, m) || !fsck_clean(snap)) {
		FAIL("e2fsck of the disk grown after allocation %ld%s failed",
		     k, from_on ? " on" : "");
		goto out;
	}
	ok = 1;
	PASS();
out:
	if (!ok)
		dump_log();
	unlink(live);
	if (ok || !g_keep) {
		unlink(snap);
		unlink(host);
	}
	return ok;
}

static void oom_case(const struct ccase *c)
{
	struct ccase mine = *c;
	int me;
	char base[600];
	struct dev d;
	struct fileset *fs = calloc(1, sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	long allocs = 0, fails0 = g_fail, points = 0;
	unsigned long old, t;

	g_case = c->name;
	snprintf(base, sizeof(base), "%s/%s.base.img", g_work, c->name);
	CHECK(make_image(base, c->dev_mb << 20, c->mkfs, c->fs_kb) == 0,
	      "mke2fs");
	m = mount_img(&d, base, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(kg_mkdir(m, "/d") == 0, "mkdir");
	for (int i = 0; i < 4; i++) {
		char name[48];

		snprintf(name, sizeof(name), "/d/f%d", i);
		CHECK(add_file(m, fs, name, 5000ul + 90000ul * i) == 0,
		      "write");
	}
	old = kg_blocks(m);
	t = c->target_kb * 1024 / kg_block_size(m);
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;

	/* How many allocations the whole resize makes. */
	CHECK(oom_point(c, base, fs, -1, 0, old, t, &allocs),
	      "uninterrupted run");
	/* Each allocation failing alone (a sample when there are many),
	 * and all of them from a point on. */
	me = split();
	mine.name = own_name(c->name);
	for (int from_on = 0; from_on < 2; from_on++) {
		long step = from_on ? allocs / 60 + 1 :
				      (allocs <= 400 ? 1 : allocs / 400 + 1);

		for (long k = 0; k < allocs; k += step) {
			if (g_crash_only >= 0 && k != g_crash_only)
				continue;
			if (points++ % g_jobs != me)
				continue;
			if (!oom_point(&mine, base, fs, k, from_on, old, t, NULL) &&
			    g_fail - fails0 > 3)
				goto done;
		}
	}
done:
	join(me);
	printf("  %-28s %ld allocations, %ld failure points, %ld failed\n",
	       c->name, allocs, points, g_fail - fails0);
	ok = g_fail == fails0;
out:
	if (m)
		umount_img(&d, m);
	if (ok || !g_keep)
		unlink(base);
	free(fs);
}

/* ---- an error in the middle of a resize -------------------------------------------- */

/* The base image of a sweep: a few files, unmounted.  0 or -1. */
static int sweep_base(const struct ccase *c, const char *base,
		      struct fileset *fs, unsigned long *old, unsigned long *t)
{
	struct dev d;
	kg_mount *m;
	int err;

	if (make_image(base, c->dev_mb << 20, c->mkfs, c->fs_kb))
		return -1;
	m = mount_img(&d, base, 0, NULL, &err);
	if (!m || kg_mkdir(m, "/d"))
		return -1;
	for (int i = 0; i < 4; i++) {
		char name[48];

		snprintf(name, sizeof(name), "/d/f%d", i);
		if (add_file(m, fs, name, 5000ul + 90000ul * i))
			return -1;
	}
	*old = kg_blocks(m);
	*t = c->target_kb * 1024 / kg_block_size(m);
	return umount_img(&d, m) ? -1 : 0;
}

/* The image the disk holds: e2fsck's journal replay, then nothing to
 * find; the driver mounts it with every file.  With `repair' (no journal:
 * the writes in place before an error stay, as after a crash there), what
 * e2fsck finds it repairs, and then finds nothing more. */
static int disk_ok(const char *img, const char *host,
		   const struct fileset *fs, const char *what, long k,
		   int repair)
{
	struct dev d;
	kg_mount *m;
	int err;

	/* What a repair may find: the summary of pass 5 (bitmaps, free
	 * counts) and the resize inode (its blocks are written in place
	 * before the descriptors and superblock describing them) -- never the
	 * superblock, a descriptor, or any other inode or directory. */
	if (repair &&
	    (copy_file(img, host) ||
	     run(g_tmplog, "e2fsck -fn '%s'", host) >= 8 ||
	     run(NULL,
		 "awk '/^Pass 5/ { p5 = 1 } /\\? no|IGNORED/ { if (!p5 && "
		 "!/[Ii]node 7[ .,]|[Rr]esize inode|^Clear inode\\? no|"
		 "^Suppress messages\\? no/) bad = 1 } "
		 "/[Ss]uperblock|descriptor|corrupt/ { bad = 1 } "
		 "END { exit bad }' '%s'",
		 g_tmplog))) {
		FAIL("more to repair than the summary and the resize inode "
		     "on the disk %s, point %ld",
		     what, k);
		show_file(g_tmplog, 40);
		return 0;
	}
	if (copy_file(img, host) ||
	    run(g_tmplog, repair ? "e2fsck -fy '%s'" :
				   "e2fsck -y -E journal_only '%s'",
		host) > 1 ||
	    !fsck_clean(host)) {
		FAIL("e2fsck of the disk %s, point %ld", what, k);
		return 0;
	}
	/* Read-write: a journal holding committed batches is replayed (the
	 * image is a copy made for this); repaired, the repaired copy. */
	if (!repair)
		unlink(host);
	m = mount_img(&d, repair ? host : img, 0, NULL, &err);
	if (!m) {
		FAIL("mount of the disk %s, point %ld: %d", what, k, err);
		unlink(host);
		return 0;
	}
	err = check_files(m, fs);
	umount_img(&d, m);
	unlink(host);
	if (err) {
		FAIL("files on the disk %s, point %ld", what, k);
		return 0;
	}
	return 1;
}

/* A metadata error reported at allocation `k' of the resize: the error
 * record goes to the superblock in place right then.  That store must not
 * carry the new size before the blocks describing it are committed: the
 * disk, as it is when the resize returns and after the unmount, passes
 * e2fsck and mounts.  *allocs: the allocations of the whole resize. */
static int error_point(const struct ccase *c, const char *base,
		       const struct fileset *fs, long k, int at_write,
		       long *allocs)
{
	char live[600], snap[600], host[600];
	struct dev d;
	kg_mount *m;
	int err, ok = 0;
	/* An error stops a resize without a journal half-way. */
	int repair = strstr(c->mkfs, "^has_journal") != NULL;

	snprintf(live, sizeof(live), "%s/%s.live.img", g_work, c->name);
	snprintf(snap, sizeof(snap), "%s/%s.snap.img", g_work, c->name);
	snprintf(host, sizeof(host), "%s/%s.host.img", g_work, c->name);
	if (copy_file(base, live)) {
		FAIL("copy of the base image");
		return 0;
	}
	m = mount_img(&d, live, 0, NULL, &err);
	if (!m) {
		FAIL("mount: %d", err);
		return 0;
	}
	kg_fail_alloc(-1, 0);
	if (k >= 0 && !at_write)
		kg_alloc_hook(k, (void (*)(void *))kg_inject_error, m);
	d.error_m = m;
	d.error_at = at_write ? k : -1;
	d.write_n = 0;
	d.write_count = 1;
	resize_to(m, c->target_kb * 1024 / kg_block_size(m));
	d.write_count = 0;
	kg_alloc_hook(-1, NULL, NULL);
	if (allocs)
		*allocs = at_write ? d.write_n : kg_allocs();
	kg_fail_alloc_off();
	if (k >= 0 && !kg_fs_error(m)) {
		FAIL("no error recorded at %s %ld",
		     at_write ? "write" : "allocation", k);
		umount_img(&d, m);
		goto out;
	}
	if (copy_file(live, snap)) {
		FAIL("copy of the disk");
		umount_img(&d, m);
		goto out;
	}
	if (umount_img(&d, m)) {
		FAIL("unmount after the error at allocation %ld", k);
		goto out;
	}
	if (!disk_ok(snap, host, fs, "when the resize returned", k, repair) ||
	    !disk_ok(live, host, fs, "after the unmount", k, repair))
		goto out;
	ok = 1;
	PASS();
out:
	if (!ok)
		dump_log();
	unlink(live);
	if (ok || !g_keep) {
		unlink(snap);
		unlink(host);
	}
	return ok;
}

static void error_case(const struct ccase *c)
{
	struct ccase mine = *c;
	int me;
	char base[600];
	struct fileset *fs = calloc(1, sizeof(*fs));
	long allocs = 0, fails0 = g_fail, points = 0;
	unsigned long old, t;
	int ok = 0;

	g_case = c->name;
	snprintf(base, sizeof(base), "%s/%s.base.img", g_work, c->name);
	CHECK(sweep_base(c, base, fs, &old, &t) == 0, "base image");
	/* Before each allocation of the resize, then before each write in
	 * its window under the metadata lock (nothing is allocated there). */
	for (int at_write = 0; at_write < 2; at_write++) {
		long n = 0, step;

		CHECK(error_point(c, base, fs, -1, at_write, &n),
		      "uninterrupted run");
		step = n <= 400 ? 1 : n / 400 + 1;
		allocs += n;
		me = split();
		mine.name = own_name(c->name);
		for (long k = 0; k < n; k += step) {
			if (g_crash_only >= 0 && k != g_crash_only)
				continue;
			if (points++ % g_jobs != me)
				continue;
			if (!error_point(&mine, base, fs, k, at_write, NULL) &&
			    g_fail - fails0 > 3)
				break;
		}
		join(me);
		if (g_fail - fails0 > 3)
			break;
	}
	printf("  %-28s %ld allocations and writes, %ld error points, "
	       "%ld failed\n",
	       c->name, allocs, points, g_fail - fails0);
	ok = g_fail == fails0;
out:
	if (ok || !g_keep)
		unlink(base);
	free(fs);
}

/* ---- a failure storing the resize inode in a conversion to meta_bg ------------------- */

/* One resize of a filesystem with a resize inode and no reserved
 * descriptor blocks left: it is converted to meta_bg on the way.  The block
 * pool is all in use, so the driver's block buffers come from the
 * allocator, and allocation `k' of the resize fails (-1: none).  Whatever
 * the resize returns, the disk passes e2fsck (after its journal replay) and
 * mounts with every file.  *mark, *allocs: the allocation count when the
 * conversion starts, and of the whole resize. */
static int rinode_point(long k, long *mark, long *allocs, long *failed)
{
	char img[600], host[600];
	struct fileset *fs = calloc(1, sizeof(*fs));
	struct dev d;
	kg_mount *m = NULL;
	int err, ok = 0;
	long r;

	snprintf(img, sizeof(img), "%s/rinode.img", g_work);
	snprintf(host, sizeof(host), "%s/rinode.host.img", g_work);
	CHECK(make_image(img, 640ul << 20, "-t ext4 -b 1024 -E resize=200000",
			 16ul << 10) == 0,
	      "mke2fs");
	m = mount_img(&d, img, 0, NULL, &err);
	CHECK(m, "mount: %d", err);
	CHECK(kg_mkdir(m, "/d") == 0 && add_file(m, fs, "/d/f", 400000) == 0,
	      "write");
	kg_hold_pool(m, 1);
	kg_mark_allocs("converting file system to meta_bg");
	kg_fail_alloc(k, 0);
	r = resize_to(m, (600ul << 20) / kg_block_size(m));
	if (mark)
		*mark = kg_marked_allocs();
	if (allocs)
		*allocs = kg_allocs();
	kg_fail_alloc_off();
	kg_mark_allocs(NULL);
	kg_hold_pool(m, 0);
	CHECK(r == 0 || r == -ENOMEM || r == -EIO,
	      "resize with allocation %ld failing: %ld", k, r);
	if (r && failed)
		(*failed)++;
	CHECK(umount_img(&d, m) == 0, "unmount");
	m = NULL;
	CHECK(disk_ok(img, host, fs, "after the failed allocation", k, 0),
	      "disk");
	ok = 1;
	PASS();
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	unlink(img);
	unlink(host);
	free(fs);
	return ok;
}

static void rinode_error_case(void)
{
	long mark = -1, allocs = 0, failed = 0, points = 0, fails0 = g_fail;

	g_case = "error-rinode-metabg";
	if (!selected(g_case))
		return;
	if (!rinode_point(-1, &mark, &allocs, NULL))
		return;
	if (mark < 0) {
		FAIL("no conversion to meta_bg");
		return;
	}
	/* The allocations of the conversion and a little after. */
	for (long k = mark; k < allocs && k < mark + 40; k++) {
		if (g_crash_only >= 0 && k != g_crash_only)
			continue;
		points++;
		if (!rinode_point(k, NULL, NULL, &failed) &&
		    g_fail - fails0 > 3)
			break;
	}
	printf("  %-28s %ld allocations from the conversion on, %ld "
	       "failed the resize, %ld failed\n",
	       g_case, points, failed, g_fail - fails0);
}

/* ---- a failed cache flush in the middle of a resize ---------------------------------- */

/* Cache flush number `k' of the resize fails: whatever the resize returns,
 * the filesystem goes on in a defined state -- it takes files (into the new
 * groups), unmounts, and passes e2fsck with every file there.  *syncs: the
 * flushes of the whole resize. */
static int sync_point(const struct ccase *c, const char *base,
		      const struct fileset *fs0, long k, long *syncs)
{
	char live[600], host[600];
	struct dev d;
	struct fileset *fs = malloc(sizeof(*fs));
	kg_mount *m = NULL;
	int err, ok = 0;
	long r;

	memcpy(fs, fs0, sizeof(*fs));
	snprintf(live, sizeof(live), "%s/%s.live.img", g_work, c->name);
	snprintf(host, sizeof(host), "%s/%s.host.img", g_work, c->name);
	if (copy_file(base, live)) {
		FAIL("copy of the base image");
		goto out;
	}
	m = mount_img(&d, live, 0, NULL, &err);
	if (!m) {
		FAIL("mount: %d", err);
		goto out;
	}
	d.sync_n = 0;
	d.fail_sync_at = k;
	d.sync_count = 1;
	r = resize_to(m, c->target_kb * 1024 / kg_block_size(m));
	d.sync_count = 0;
	if (syncs)
		*syncs = d.sync_n;
	if (r != 0 && r != -EIO) {
		FAIL("resize with flush %ld failing: %ld", k, r);
		goto out;
	}
	if (kg_journal_aborted(m) && !kg_read_only(m)) {
		FAIL("flush %ld failed: journal aborted, still writable", k);
		goto out;
	}
	if (kg_read_only(m))
		goto unmount; /* read-only by the error policy: as it is */
	if (fill(m, fs, "after", 30, 64ul << 20) || check_files(m, fs)) {
		FAIL("files after flush %ld failed", k);
		goto out;
	}
unmount:
	if (umount_img(&d, m)) {
		m = NULL;
		FAIL("unmount after flush %ld failed", k);
		goto out;
	}
	m = NULL;
	if (!fsck_clean(live)) {
		FAIL("e2fsck after flush %ld of the resize failed", k);
		goto out;
	}
	if (!disk_ok(live, host, fs, "after a failed flush", k, 0))
		goto out;
	ok = 1;
	PASS();
out:
	if (m)
		umount_img(&d, m);
	if (!ok)
		dump_log();
	if (ok || !g_keep)
		unlink(live);
	unlink(host);
	free(fs);
	return ok;
}

static void sync_case(const struct ccase *c)
{
	char base[600];
	struct fileset *fs = calloc(1, sizeof(*fs));
	long syncs = 0, fails0 = g_fail, points = 0;
	unsigned long old, t;
	int ok = 0;

	g_case = c->name;
	snprintf(base, sizeof(base), "%s/%s.base.img", g_work, c->name);
	CHECK(sweep_base(c, base, fs, &old, &t) == 0, "base image");
	CHECK(sync_point(c, base, fs, -1, &syncs), "uninterrupted run");
	{
		long step = syncs <= 100 ? 1 : syncs / 100 + 1;
		int me = split();
		struct ccase mine = *c;

		mine.name = own_name(c->name);

		for (long k = 0; k < syncs; k += step) {
			if (g_crash_only >= 0 && k != g_crash_only)
				continue;
			if (points++ % g_jobs != me)
				continue;
			if (!sync_point(&mine, base, fs, k, NULL) &&
			    g_fail - fails0 > 3)
				break;
		}
		join(me);
	}
	printf("  %-28s %ld flushes, %ld failure points, %ld failed\n",
	       c->name, syncs, points, g_fail - fails0);
	ok = g_fail == fails0;
out:
	if (ok || !g_keep)
		unlink(base);
	free(fs);
}

/* ---- the matrix ------------------------------------------------------------------- */

#define MB(x) ((unsigned long)(x) << 10) /* in KiB */
#define GB(x) ((unsigned long)(x) << 20)

static const struct gcase g_cases[] = {
	/* 4k, ext4 defaults (flex_bg 16, 64bit, metadata_csum, resize_inode) */
	{ "ext4-4k", "-t ext4", MB(64), 6144,
	  { MB(100), MB(300), GB(2), GB(6) } },
	{ "ext4-4k-big", "-t ext4", GB(1), 24576, { GB(20) } },
	{ "ext4-4k-flex4", "-t ext4 -G 4", MB(200), 3072,
	  { MB(700), GB(3) } },
	{ "ext4-4k-flex64", "-t ext4 -G 64", MB(200), 3072, { GB(3) } },
	{ "ext4-4k-noflex", "-t ext4 -O ^flex_bg", MB(200), 2048,
	  { MB(1100), GB(2) } },
	{ "ext4-4k-32bit", "-t ext4 -O ^64bit", MB(300), 3072, { GB(3) } },
	{ "ext4-4k-nocsum-uninit", "-t ext4 -O ^metadata_csum,uninit_bg",
	  MB(300), 3072, { GB(3) } },
	{ "ext4-4k-nocsum", "-t ext4 -O ^metadata_csum,^uninit_bg", MB(300),
	  3072, { GB(3) } },
	{ "ext4-4k-nosparse", "-t ext4 -O ^sparse_super,^resize_inode", MB(300), 2048,
	  { GB(2) } },
	{ "ext4-4k-inode128", "-t ext4 -I 128", MB(300), 2048, { GB(2) } },
	{ "ext4-4k-nojournal", "-t ext4 -O ^has_journal", MB(200), 2048,
	  { MB(500), GB(2) } },
	{ "ext4-4k-metabg", "-t ext4 -O meta_bg,^resize_inode", MB(200), 3072,
	  { MB(700), GB(3) } },
	{ "ext4-4k-noresize", "-t ext4 -O ^resize_inode", MB(100), 6144,
	  { MB(500), GB(6) } },
	/* 1k blocks: descriptor blocks fill up quickly */
	{ "ext4-1k", "-t ext4 -b 1024", MB(16), 1024,
	  { MB(20), MB(100), MB(1000) } },
	{ "ext4-1k-rgdt-exhaust", "-t ext4 -b 1024 -E resize=200000", MB(16),
	  2048, { MB(30), MB(300), GB(2) } },
	{ "ext4-1k-32bit-rgdt", "-t ext4 -b 1024 -O ^64bit -E resize=300000",
	  MB(24), 2048, { MB(500), GB(2) } },
	{ "ext4-1k-metabg", "-t ext4 -b 1024 -O meta_bg,^resize_inode",
	  MB(16), 1024, { MB(300), MB(1000) } },
	{ "ext4-1k-noresize", "-t ext4 -b 1024 -O ^resize_inode", MB(16),
	  1024, { MB(100), MB(1000) } },
	{ "ext4-1k-flex2", "-t ext4 -b 1024 -G 2", MB(16), 512, { MB(500) } },
	/* the older formats */
	{ "ext3-4k", "-t ext3", MB(200), 2048, { MB(600), GB(2) } },
	{ "ext3-1k", "-t ext3 -b 1024", MB(16), 512, { MB(100), MB(500) } },
	{ "ext2-4k", "-t ext2", MB(200), 2048, { MB(600), GB(2) } },
	{ "ext2-1k-rgdt-exhaust", "-t ext2 -b 1024 -E resize=400000", MB(16),
	  1100, { MB(500), GB(1) } },
	/* refused */
	{ "ext4-sparse_super2", "-t ext4 -O sparse_super2", MB(200), 1024,
	  { MB(600) }, -EOPNOTSUPP },
};

static const struct ccase g_crash[] = {
	{ "crash-ext4-4k", "-t ext4 -G 4", MB(100), 1536, MB(1400) },
	{ "crash-ext4-1k-rgdt", "-t ext4 -b 1024 -E resize=200000", MB(16), 512,
	  MB(200) },
	{ "crash-ext4-1k-noresize", "-t ext4 -b 1024 -O ^resize_inode", MB(16),
	  512, MB(150) },
	{ "crash-ext3-1k", "-t ext3 -b 1024", MB(16), 512, MB(200) },
	{ "crash-ext4-4k-metabg", "-t ext4 -O meta_bg,^resize_inode", MB(100),
	  1024, MB(800) },
};

static const struct ccase g_oom[] = {
	{ "oom-ext3-1k", "-t ext3 -b 1024", MB(16), 512, MB(200) },
	{ "oom-ext4-4k", "-t ext4 -G 4", MB(100), 1536, MB(1400) },
	{ "oom-ext4-4k-nojournal", "-t ext4 -O ^has_journal", MB(100), 1024,
	  MB(800) },
};

static const struct ccase g_err[] = {
	{ "error-ext3-1k", "-t ext3 -b 1024", MB(16), 512, MB(200) },
	{ "error-ext4-4k", "-t ext4 -G 4", MB(100), 1536, MB(1400) },
	{ "error-ext4-4k-nojournal", "-t ext4 -O ^has_journal", MB(100), 1024,
	  MB(800) },
	{ "error-ext4-1k-noresize", "-t ext4 -b 1024 -O ^resize_inode", MB(16),
	  512, MB(150) },
};

static const struct ccase g_sync[] = {
	{ "flush-ext4-4k-nojournal", "-t ext4 -O ^has_journal", MB(100), 1024,
	  MB(800) },
	{ "flush-ext4-4k", "-t ext4 -G 4", MB(100), 1536, MB(1400) },
	{ "flush-ext3-1k", "-t ext3 -b 1024", MB(16), 512, MB(200) },
};

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "w:qvkn:j:")) != -1)
		switch (c) {
		case 'w':
			g_work = optarg;
			break;
		case 'q':
			g_quick = 1;
			break;
		case 'v':
			g_verbose = 1;
			break;
		case 'k':
			g_keep = 1;
			break;
		case 'j':
			g_jobs = atoi(optarg);
			if (g_jobs < 1)
				g_jobs = 1;
			break;
		case 'n':
			g_crash_only = atol(optarg);
			break;
		default:
			fprintf(stderr, "usage: %s -w DIR [-q] [-v] [-k] [-j JOBS] "
					"[case...]\n",
				argv[0]);
			return 2;
		}
	g_only = argv + optind;
	g_n_only = argc - optind;
	setvbuf(stdout, NULL, _IOLBF, 0);
	enter_process();

	g_n = mmap(NULL, sizeof(*g_n), PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_n == MAP_FAILED)
		return 2;
	setenv("LC_ALL", "C", 1);
	kg_init();

	printf("growth cases:\n");
	for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++)
		if (selected(g_cases[i].name))
			JOB(growth_case(&g_cases[i]));
	jobs_wait();
	printf("the older protocol:\n");
	JOB(group_add_case("ext3-4k-group-add", "-t ext3", MB(200), 1024, 3));
	JOB(group_add_case("ext4-4k-noflex-group-add", "-t ext4 -O ^flex_bg",
		       MB(200), 1024, 3));
	jobs_wait();
	printf("refusals:\n");
	JOB(negative_cases());
	JOB(small_journal_case());
	JOB(partition_case());
	JOB(partition_grow_case());
	JOB(partition_replay_case());
	jobs_wait();
	printf("a superblock in the journal:\n");
	JOB(replayed_sb_case("replayed-sb-ext4-4k", "-t ext4 -O ^dir_nlink",
			 MB(64), "feature dir_nlink", RSB_RW, "dir_nlink", 0));
	JOB(replayed_sb_case("replayed-sb-ext3-1k",
			 "-t ext3 -b 1024 -O ^large_file,^ext_attr", MB(16),
			 "feature large_file ext_attr", RSB_RW, "large_file", 0));
	JOB(replayed_sb_case("replayed-sb-unknown-ro", "-t ext4", MB(64),
			 "feature FEATURE_R30", RSB_RO, NULL, 0));
	JOB(replayed_sb_case("replayed-sb-unknown-incompat", "-t ext4", MB(64),
			 "feature FEATURE_I30", RSB_REFUSED, NULL, 0));
	JOB(replayed_sb_case("replayed-sb-stale-csum", "-t ext4 -O ^dir_nlink",
			 MB(64), "feature dir_nlink", RSB_RW, "dir_nlink",
			 RSB_STALE_CSUM));
	JOB(replayed_sb_case("replayed-sb-newer-errors", "-t ext4 -O ^dir_nlink",
			 MB(64), "feature dir_nlink", RSB_RW, "dir_nlink",
			 RSB_NEWER_ERRORS));
	jobs_wait();
	printf("concurrency:\n");
	JOB(concurrency_case());
	jobs_wait();
	if (!g_quick) {
		printf("errors and failed flushes during a resize:\n");
		for (size_t i = 0; i < sizeof(g_err) / sizeof(g_err[0]); i++)
			if (selected(g_err[i].name))
				error_case(&g_err[i]);
		rinode_error_case();
		for (size_t i = 0; i < sizeof(g_sync) / sizeof(g_sync[0]); i++)
			if (selected(g_sync[i].name))
				sync_case(&g_sync[i]);
		printf("allocation failures:\n");
		for (size_t i = 0; i < sizeof(g_oom) / sizeof(g_oom[0]); i++)
			if (selected(g_oom[i].name))
				oom_case(&g_oom[i]);
		printf("crash sweep:\n");
		for (size_t i = 0; i < sizeof(g_crash) / sizeof(g_crash[0]);
		     i++)
			if (selected(g_crash[i].name))
				crash_case(&g_crash[i]);
	}
	printf("%ld checks passed, %ld failed, %ld kernel warnings\n", g_pass,
	       g_fail, g_n->warnings + kg_warnings());
	return g_fail ? 1 : 0;
}
