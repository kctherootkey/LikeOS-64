/*
 * LikeOS semaphore.c - POSIX semaphores
 *
 * Built on the futex, which is what a semaphore wants: the count IS the word a
 * blocked thread sleeps on, so a waiter is woken by the same write that makes
 * the semaphore available rather than by a separate condition variable that
 * would have to be kept in step with it.
 *
 * The fast paths take no lock at all.  A wait that finds a positive count
 * claims it with one compare-exchange, and a post with no waiters is a single
 * atomic increment -- neither enters the kernel.  Only actually blocking, and
 * waking someone who is blocked, costs a syscall.
 *
 * Every semaphore sleeps and wakes with the SHARED futex form, so one that
 * sem_open() mapped into several processes pairs its waiters with posts from
 * any of them.  For a semaphore in a process's own memory the kernel keys the
 * shared form exactly as it keys the private one.
 *
 * See <semaphore.h> for what is deliberately not implemented.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <semaphore.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern int __futex_wait_until_shared(volatile int *uaddr, int val,
				     const struct timespec *abstime);
extern int futex_wake_shared(volatile int *uaddr, int count);

/* __val[0] is the count and the futex word; __val[1] counts blocked threads. */
#define SEM_COUNT(s)   (&(s)->__val[0])
#define SEM_WAITERS(s) (&(s)->__val[1])

int sem_init(sem_t *sem, int pshared, unsigned int value)
{
	if (!sem) {
		errno = EINVAL;
		return -1;
	}
	if (value > SEM_VALUE_MAX) {
		errno = EINVAL;
		return -1;
	}
	if (pshared) {
		/* Would have to live in shared memory and be woken across
		 * address spaces.  Refusing is better than returning a
		 * semaphore that works only within one process, which would
		 * fail as lost wakeups somewhere far away. */
		errno = ENOSYS;
		return -1;
	}
	__atomic_store_n(SEM_COUNT(sem), (int)value, __ATOMIC_RELEASE);
	__atomic_store_n(SEM_WAITERS(sem), 0, __ATOMIC_RELEASE);
	return 0;
}

int sem_destroy(sem_t *sem)
{
	if (!sem) {
		errno = EINVAL;
		return -1;
	}
	/* Destroying a semaphore with waiters is undefined behaviour; they
	 * would sleep on memory the caller is about to reuse.  Reporting it is
	 * more use than the fault that would otherwise follow. */
	if (__atomic_load_n(SEM_WAITERS(sem), __ATOMIC_ACQUIRE) != 0) {
		errno = EBUSY;
		return -1;
	}
	return 0;
}

int sem_trywait(sem_t *sem)
{
	int v;

	if (!sem) {
		errno = EINVAL;
		return -1;
	}
	v = __atomic_load_n(SEM_COUNT(sem), __ATOMIC_RELAXED);
	while (v > 0) {
		/* Weak is right in a loop: a spurious failure just goes round
		 * again, and v is reloaded by the compare-exchange itself. */
		if (__atomic_compare_exchange_n(SEM_COUNT(sem), &v, v - 1, 1,
						__ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED))
			return 0;
	}
	errno = EAGAIN;
	return -1;
}

/* The blocking half of sem_wait and sem_timedwait.  `abstime' is NULL to wait
 * indefinitely. */
static int sem_wait_common(sem_t *sem, const struct timespec *abstime)
{
	if (!sem) {
		errno = EINVAL;
		return -1;
	}

	for (;;) {
		int rc;

		if (sem_trywait(sem) == 0)
			return 0;

		/* Announce the intention to sleep BEFORE re-reading the count.
		 * A post that happens after this increment is guaranteed to
		 * see a non-zero waiter count and issue the wake; one that
		 * happens before it is caught by the zero-check below, which
		 * skips the sleep entirely.  Getting these two in the other
		 * order is the classic lost-wakeup. */
		__atomic_add_fetch(SEM_WAITERS(sem), 1, __ATOMIC_SEQ_CST);

		if (__atomic_load_n(SEM_COUNT(sem), __ATOMIC_SEQ_CST) > 0) {
			__atomic_sub_fetch(SEM_WAITERS(sem), 1,
					   __ATOMIC_SEQ_CST);
			continue; /* Something was posted; go and claim it. */
		}

		/* Sleeps only while the count is still zero.  If a post lands
		 * between the check above and this call, the kernel sees the
		 * mismatch and returns immediately rather than sleeping. */
		rc = __futex_wait_until_shared(SEM_COUNT(sem), 0, abstime);
		__atomic_sub_fetch(SEM_WAITERS(sem), 1, __ATOMIC_SEQ_CST);

		if (rc < 0) {
			/* Only a wait that HAS a deadline can time out.  The
			 * kernel used to answer ETIMEDOUT for any wake it had
			 * not issued itself, which made a plain sem_wait()
			 * fail with an error POSIX does not define for it; the
			 * futex tells the reasons apart now, and this check
			 * keeps sem_wait() honest either way. */
			if (errno == ETIMEDOUT && abstime)
				return -1;
			/* A malformed deadline is the caller's error and
			 * cannot improve by being retried. */
			if (errno == EINVAL)
				return -1;
			if (errno == EINTR) {
				/* POSIX: a signal whose handler returns makes
				 * sem_wait fail rather than resume, so the
				 * program can act on the signal. */
				return -1;
			}
			/* EAGAIN means the count changed under us, which is
			 * not an error -- go round and try to claim it. */
		}
	}
}

int sem_wait(sem_t *sem)
{
	return sem_wait_common(sem, NULL);
}

int sem_timedwait(sem_t *sem, const struct timespec *abstime)
{
	if (!abstime) {
		errno = EINVAL;
		return -1;
	}
	return sem_wait_common(sem, abstime);
}

int sem_post(sem_t *sem)
{
	int v;

	if (!sem) {
		errno = EINVAL;
		return -1;
	}

	v = __atomic_load_n(SEM_COUNT(sem), __ATOMIC_RELAXED);
	do {
		if (v >= SEM_VALUE_MAX) {
			errno = EOVERFLOW;
			return -1;
		}
	} while (!__atomic_compare_exchange_n(SEM_COUNT(sem), &v, v + 1, 1,
					      __ATOMIC_RELEASE,
					      __ATOMIC_RELAXED));

	/* Only enter the kernel when somebody is actually blocked.  The
	 * increment above is already visible, so a thread that registers as a
	 * waiter after this read will see the new count and not sleep. */
	if (__atomic_load_n(SEM_WAITERS(sem), __ATOMIC_SEQ_CST) > 0)
		futex_wake_shared(SEM_COUNT(sem), 1);
	return 0;
}

int sem_getvalue(sem_t *sem, int *sval)
{
	if (!sem || !sval) {
		errno = EINVAL;
		return -1;
	}
	/* A snapshot, and POSIX says so: any other thread may change it before
	 * the caller looks at the answer.  It is for diagnostics. */
	*sval = __atomic_load_n(SEM_COUNT(sem), __ATOMIC_ACQUIRE);
	return 0;
}

/* ------------------------------------------------------------------ *
 * Named semaphores.
 *
 * A named semaphore is a sem_t in a shared memory object "/dev/shm/sem.NAME",
 * mapped MAP_SHARED, so every process that opens the name works on the same
 * count.  sem_unlink() removes the name; the semaphore lives on in the
 * processes that have it open.
 *
 * POSIX asks that opening one name twice in a process give the same address
 * until it is closed, so the mappings this process holds are kept in a table
 * with an open count, keyed by the object's identity.
 * ------------------------------------------------------------------ */

#define SEM_DIR      "/dev/shm/sem."
#define SEM_OPEN_MAX 256

static struct {
	dev_t dev;
	ino_t ino;
	sem_t *sem;
	int refs;
} sem_tab[SEM_OPEN_MAX];
static pthread_mutex_t sem_tab_lock = PTHREAD_MUTEX_INITIALIZER;

/* "/dev/shm/sem.<name>": one leading slash or several, then one component. */
static int sem_path(const char *name, char *out, size_t cap)
{
	size_t i, n = sizeof(SEM_DIR) - 1;

	if (!name) {
		errno = EINVAL;
		return -1;
	}
	while (*name == '/')
		name++;
	if (*name == '\0') {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; name[i]; i++) {
		if (name[i] == '/') {
			errno = EINVAL;
			return -1;
		}
	}
	if (i > NAME_MAX - 4 || n + i + 1 > cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(out, SEM_DIR, n);
	memcpy(out + n, name, i + 1);
	return 0;
}

sem_t *sem_open(const char *name, int oflag, ...)
{
	char path[sizeof(SEM_DIR) + NAME_MAX];
	mode_t mode = 0;
	unsigned int value = 0;
	struct stat st;
	sem_t *sem;
	int fd, created = 0, slot = -1;

	if (oflag & O_CREAT) {
		va_list ap;
		va_start(ap, oflag);
		mode = (mode_t)va_arg(ap, int);
		value = va_arg(ap, unsigned int);
		va_end(ap);
		if (value > SEM_VALUE_MAX) {
			errno = EINVAL;
			return SEM_FAILED;
		}
	}
	if (sem_path(name, path, sizeof(path)) != 0)
		return SEM_FAILED;

	/* Create it, or open the one that is there; one that is unlinked
	 * between the two attempts is created after all. */
	for (;;) {
		if (oflag & O_CREAT) {
			fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
				  mode & 0777);
			if (fd >= 0) {
				created = 1;
				break;
			}
			if (errno != EEXIST || (oflag & O_EXCL))
				return SEM_FAILED;
		}
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0)
			break;
		if (errno != ENOENT || !(oflag & O_CREAT))
			return SEM_FAILED;
	}

	if (created) {
		if (ftruncate(fd, (off_t)sizeof(sem_t)) != 0)
			goto fail_unlink;
	} else {
		/* The creator may still be sizing it. */
		for (int tries = 0;; tries++) {
			if (fstat(fd, &st) != 0)
				goto fail;
			if (st.st_size >= (off_t)sizeof(sem_t))
				break;
			if (tries > 1000) {
				errno = EACCES;
				goto fail;
			}
			sched_yield();
		}
	}
	if (fstat(fd, &st) != 0)
		goto fail_unlink;

	pthread_mutex_lock(&sem_tab_lock);
	/* Already open here: the same address, one more open. */
	for (int i = 0; i < SEM_OPEN_MAX; i++) {
		if (sem_tab[i].refs > 0 && sem_tab[i].dev == st.st_dev &&
		    sem_tab[i].ino == st.st_ino) {
			sem_tab[i].refs++;
			sem = sem_tab[i].sem;
			pthread_mutex_unlock(&sem_tab_lock);
			close(fd);
			return sem;
		}
		if (slot < 0 && sem_tab[i].refs == 0)
			slot = i;
	}
	if (slot < 0) {
		pthread_mutex_unlock(&sem_tab_lock);
		errno = EMFILE;
		goto fail_unlink;
	}
	sem = mmap(NULL, sizeof(sem_t), PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, 0);
	if (sem == MAP_FAILED) {
		pthread_mutex_unlock(&sem_tab_lock);
		goto fail_unlink;
	}
	sem_tab[slot].dev = st.st_dev;
	sem_tab[slot].ino = st.st_ino;
	sem_tab[slot].sem = sem;
	sem_tab[slot].refs = 1;
	pthread_mutex_unlock(&sem_tab_lock);
	close(fd);

	if (created && value > 0) {
		/* The object starts zeroed, a count of 0 with no waiters.  A
		 * process that opened it meanwhile may already sleep on that
		 * 0, or have posted, so the initial count is added the way a
		 * post adds, never stored over a post. */
		__atomic_add_fetch(SEM_COUNT(sem), (int)value, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(SEM_WAITERS(sem), __ATOMIC_SEQ_CST) > 0)
			futex_wake_shared(SEM_COUNT(sem), INT_MAX);
	}
	return sem;

fail_unlink:
	if (created) {
		int e = errno;
		unlink(path);
		errno = e;
	}
fail: {
	int e = errno;
	close(fd);
	errno = e;
}
	return SEM_FAILED;
}

int sem_close(sem_t *sem)
{
	int i;

	pthread_mutex_lock(&sem_tab_lock);
	for (i = 0; i < SEM_OPEN_MAX; i++)
		if (sem_tab[i].refs > 0 && sem_tab[i].sem == sem)
			break;
	if (!sem || i == SEM_OPEN_MAX) {
		pthread_mutex_unlock(&sem_tab_lock);
		errno = EINVAL;
		return -1;
	}
	if (--sem_tab[i].refs == 0) {
		sem_tab[i].sem = NULL;
		munmap(sem, sizeof(sem_t));
	}
	pthread_mutex_unlock(&sem_tab_lock);
	return 0;
}

int sem_unlink(const char *name)
{
	char path[sizeof(SEM_DIR) + NAME_MAX];

	if (sem_path(name, path, sizeof(path)) != 0)
		return -1;
	return unlink(path);
}
