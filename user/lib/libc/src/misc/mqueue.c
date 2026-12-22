/*
 * POSIX message queues, kept in shared memory.
 *
 * A queue is the shared-memory object /dev/shm/.mqueue.<name>, mapped by
 * every process that has it open:
 *
 *   struct mq_shared   the header: attributes, a futex lock, two wake-up
 *                      sequence counters and the notification registration
 *   slots              mq_maxmsg fixed-size message slots, each on either
 *                      the free list or the message list
 *
 * The message list is kept in priority order -- highest first, and in
 * arrival order within one priority -- so a receive always takes the head.
 * A waiting sender or receiver sleeps on a sequence counter that the other
 * side bumps after every change, read under the lock before the lock is
 * dropped, so no wake-up between the two can be lost.
 *
 * The descriptor is the object's file descriptor (FD_CLOEXEC); the access
 * mode and O_NONBLOCK, which belong to the descriptor and not the queue,
 * are kept in a table in this process.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <mqueue.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/futex.h>
#include "../syscalls/syscall.h"

#define MQ_MAGIC 0x4d51554555455531ull /* "MQUEUE1" */
#define MQ_PREFIX ".mqueue."
#define MQ_DEF_MAXMSG 10
#define MQ_DEF_MSGSIZE 8192
/* Bounds on one queue, so a request cannot ask for an absurd mapping. */
#define MQ_MAX_MAXMSG 65536
#define MQ_MAX_MSGSIZE (16L << 20)
#define MQ_MAX_BYTES (256L << 20)

struct mq_shared {
	uint64_t magic; /* written last, once the rest is set up */
	uint32_t lock; /* 0 free, 1 held, 2 held with waiters */
	uint32_t recv_seq; /* bumped whenever a message is queued */
	uint32_t send_seq; /* bumped whenever a slot is freed */
	uint32_t recv_waiters; /* receivers asleep on recv_seq */
	long maxmsg;
	long msgsize;
	long curmsgs;
	long slot_size;
	int32_t head; /* first message, or -1 */
	int32_t free_head; /* first free slot, or -1 */
	/* mq_notify() registration: notify_pid 0 = none. */
	int32_t notify_pid;
	int32_t notify_signo;
	int32_t notify_kind; /* SIGEV_SIGNAL or SIGEV_NONE */
	int32_t pad;
	union sigval notify_value;
};

struct mq_slot {
	int32_t next;
	uint32_t prio;
	uint64_t len;
	/* the message follows */
};

struct mq_desc {
	int fd;
	int accmode; /* O_RDONLY, O_WRONLY or O_RDWR */
	int nonblock;
	size_t map_size;
	struct mq_shared *q;
};

static pthread_mutex_t mq_table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mq_desc *mq_table;
static size_t mq_table_len, mq_table_cap;

/* ---- futex helpers ----------------------------------------------------- */

static long futex_wait(uint32_t *addr, uint32_t val,
		       const struct timespec *abs_realtime)
{
	if (abs_realtime)
		return syscall6(SYS_FUTEX, (long)addr,
				FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME,
				(long)val, (long)abs_realtime, 0,
				(long)FUTEX_BITSET_MATCH_ANY);
	return syscall4(SYS_FUTEX, (long)addr, FUTEX_WAIT, (long)val, 0);
}

static void futex_wake(uint32_t *addr, int n)
{
	syscall3(SYS_FUTEX, (long)addr, FUTEX_WAKE, n);
}

static void q_lock(struct mq_shared *q)
{
	uint32_t c = 0;

	if (__atomic_compare_exchange_n(&q->lock, &c, 1, 0, __ATOMIC_ACQUIRE,
					__ATOMIC_RELAXED))
		return;
	if (c != 2)
		c = __atomic_exchange_n(&q->lock, 2, __ATOMIC_ACQUIRE);
	while (c != 0) {
		futex_wait(&q->lock, 2, NULL);
		c = __atomic_exchange_n(&q->lock, 2, __ATOMIC_ACQUIRE);
	}
}

static void q_unlock(struct mq_shared *q)
{
	if (__atomic_exchange_n(&q->lock, 0, __ATOMIC_RELEASE) == 2)
		futex_wake(&q->lock, 1);
}

static struct mq_slot *q_slot(struct mq_shared *q, int32_t i)
{
	return (struct mq_slot *)((char *)(q + 1) + (size_t)i * q->slot_size);
}

/* ---- descriptor table -------------------------------------------------- */

/* Copies the entry for `fd' into *out; caller holds nothing. */
static int mq_lookup(mqd_t fd, struct mq_desc *out)
{
	int found = 0;

	pthread_mutex_lock(&mq_table_lock);
	for (size_t i = 0; i < mq_table_len; i++) {
		if (mq_table[i].fd == fd) {
			*out = mq_table[i];
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&mq_table_lock);
	if (!found)
		errno = EBADF;
	return found ? 0 : -1;
}

static int mq_table_add(const struct mq_desc *d)
{
	int ret = 0;

	pthread_mutex_lock(&mq_table_lock);
	/* A stale entry for the same number (its descriptor was closed with
	 * close(), not mq_close()) is replaced. */
	for (size_t i = 0; i < mq_table_len; i++) {
		if (mq_table[i].fd == d->fd) {
			munmap(mq_table[i].q, mq_table[i].map_size);
			mq_table[i] = *d;
			pthread_mutex_unlock(&mq_table_lock);
			return 0;
		}
	}
	if (mq_table_len == mq_table_cap) {
		size_t ncap = mq_table_cap ? mq_table_cap * 2 : 8;
		struct mq_desc *n = realloc(mq_table, ncap * sizeof(*n));
		if (!n) {
			ret = -1;
			goto out;
		}
		mq_table = n;
		mq_table_cap = ncap;
	}
	mq_table[mq_table_len++] = *d;
out:
	pthread_mutex_unlock(&mq_table_lock);
	return ret;
}

/* ---- names ------------------------------------------------------------- */

static int mq_shm_name(const char *name, char *out, size_t cap)
{
	size_t n;

	if (!name || name[0] != '/') {
		errno = EINVAL;
		return -1;
	}
	name++;
	n = strlen(name);
	if (n == 0 || strchr(name, '/')) {
		errno = EINVAL;
		return -1;
	}
	if (n + sizeof(MQ_PREFIX) - 1 > NAME_MAX ||
	    n + sizeof(MQ_PREFIX) + 1 > cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	out[0] = '/';
	memcpy(out + 1, MQ_PREFIX, sizeof(MQ_PREFIX) - 1);
	memcpy(out + sizeof(MQ_PREFIX), name, n + 1);
	return 0;
}

/* ---- open / close / unlink --------------------------------------------- */

static void q_init(struct mq_shared *q, long maxmsg, long msgsize,
		   long slot_size)
{
	q->lock = 0;
	q->recv_seq = 0;
	q->send_seq = 0;
	q->recv_waiters = 0;
	q->maxmsg = maxmsg;
	q->msgsize = msgsize;
	q->curmsgs = 0;
	q->slot_size = slot_size;
	q->head = -1;
	q->notify_pid = 0;
	for (long i = 0; i < maxmsg; i++)
		q_slot(q, (int32_t)i)->next = i + 1 < maxmsg ? (int32_t)(i + 1) :
							       -1;
	q->free_head = 0;
	__atomic_store_n(&q->magic, MQ_MAGIC, __ATOMIC_RELEASE);
}

mqd_t mq_open(const char *name, int oflag, ...)
{
	char shm_name[NAME_MAX + 2];
	mode_t mode = 0;
	struct mq_attr *attr = NULL;
	long maxmsg = MQ_DEF_MAXMSG, msgsize = MQ_DEF_MSGSIZE, slot_size;
	size_t map_size = 0;
	int accmode = oflag & O_ACCMODE;
	struct mq_desc d;
	struct mq_shared *q;
	int fd, created = 0;

	if (oflag & O_CREAT) {
		va_list ap;
		va_start(ap, oflag);
		mode = (mode_t)va_arg(ap, int);
		attr = va_arg(ap, struct mq_attr *);
		va_end(ap);
	}
	if (accmode != O_RDONLY && accmode != O_WRONLY && accmode != O_RDWR) {
		errno = EINVAL;
		return (mqd_t)-1;
	}
	if (mq_shm_name(name, shm_name, sizeof(shm_name)) != 0)
		return (mqd_t)-1;
	if ((oflag & O_CREAT) && attr) {
		if (attr->mq_maxmsg <= 0 || attr->mq_msgsize <= 0 ||
		    attr->mq_maxmsg > MQ_MAX_MAXMSG ||
		    attr->mq_msgsize > MQ_MAX_MSGSIZE) {
			errno = EINVAL;
			return (mqd_t)-1;
		}
		maxmsg = attr->mq_maxmsg;
		msgsize = attr->mq_msgsize;
	}
	slot_size = (long)((sizeof(struct mq_slot) + (size_t)msgsize + 7) &
			   ~(size_t)7);
	if ((oflag & O_CREAT) && maxmsg * slot_size > MQ_MAX_BYTES) {
		errno = ENOMEM;
		return (mqd_t)-1;
	}

	for (;;) {
		if (oflag & O_CREAT) {
			fd = shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, mode);
			if (fd >= 0) {
				created = 1;
				break;
			}
			if (errno != EEXIST || (oflag & O_EXCL))
				return (mqd_t)-1;
		}
		fd = shm_open(shm_name, O_RDWR, 0);
		if (fd >= 0)
			break;
		/* Unlinked between the two opens: create it after all. */
		if (errno != ENOENT || !(oflag & O_CREAT))
			return (mqd_t)-1;
	}

	if (created) {
		map_size = sizeof(struct mq_shared) +
			   (size_t)maxmsg * (size_t)slot_size;
		if (ftruncate(fd, (off_t)map_size) != 0) {
			int e = errno;
			shm_unlink(shm_name);
			close(fd);
			errno = e;
			return (mqd_t)-1;
		}
	} else {
		/* The creator may still be sizing it. */
		struct stat st;
		for (int tries = 0;; tries++) {
			if (fstat(fd, &st) != 0) {
				int e = errno;
				close(fd);
				errno = e;
				return (mqd_t)-1;
			}
			if (st.st_size >= (off_t)sizeof(struct mq_shared))
				break;
			if (tries > 1000) {
				close(fd);
				errno = EACCES;
				return (mqd_t)-1;
			}
			sched_yield();
		}
		map_size = (size_t)st.st_size;
	}

	q = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (q == MAP_FAILED) {
		int e = errno;
		if (created)
			shm_unlink(shm_name);
		close(fd);
		errno = e;
		return (mqd_t)-1;
	}
	if (created) {
		q_init(q, maxmsg, msgsize, slot_size);
	} else {
		for (int tries = 0;
		     __atomic_load_n(&q->magic, __ATOMIC_ACQUIRE) != MQ_MAGIC;
		     tries++) {
			if (tries > 1000) {
				munmap(q, map_size);
				close(fd);
				errno = EACCES;
				return (mqd_t)-1;
			}
			sched_yield();
		}
		if (sizeof(struct mq_shared) +
			    (size_t)q->maxmsg * (size_t)q->slot_size >
		    map_size) {
			munmap(q, map_size);
			close(fd);
			errno = EINVAL;
			return (mqd_t)-1;
		}
	}
	fcntl(fd, F_SETFD, FD_CLOEXEC);

	d.fd = fd;
	d.accmode = accmode;
	d.nonblock = (oflag & O_NONBLOCK) != 0;
	d.map_size = map_size;
	d.q = q;
	if (mq_table_add(&d) != 0) {
		munmap(q, map_size);
		close(fd);
		errno = ENOMEM;
		return (mqd_t)-1;
	}
	return fd;
}

int mq_close(mqd_t mqdes)
{
	struct mq_desc d;
	int found = 0;

	pthread_mutex_lock(&mq_table_lock);
	for (size_t i = 0; i < mq_table_len; i++) {
		if (mq_table[i].fd == mqdes) {
			d = mq_table[i];
			mq_table[i] = mq_table[--mq_table_len];
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&mq_table_lock);
	if (!found) {
		errno = EBADF;
		return -1;
	}
	/* Closing drops this process's notification registration. */
	q_lock(d.q);
	if (d.q->notify_pid == (int32_t)getpid())
		d.q->notify_pid = 0;
	q_unlock(d.q);
	munmap(d.q, d.map_size);
	return close(mqdes);
}

int mq_unlink(const char *name)
{
	char shm_name[NAME_MAX + 2];

	if (mq_shm_name(name, shm_name, sizeof(shm_name)) != 0)
		return -1;
	return shm_unlink(shm_name);
}

/* ---- attributes -------------------------------------------------------- */

int mq_getattr(mqd_t mqdes, struct mq_attr *attr)
{
	struct mq_desc d;

	if (mq_lookup(mqdes, &d) != 0)
		return -1;
	memset(attr, 0, sizeof(*attr));
	attr->mq_flags = d.nonblock ? O_NONBLOCK : 0;
	q_lock(d.q);
	attr->mq_maxmsg = d.q->maxmsg;
	attr->mq_msgsize = d.q->msgsize;
	attr->mq_curmsgs = d.q->curmsgs;
	q_unlock(d.q);
	return 0;
}

/* Only O_NONBLOCK can change; the other fields are ignored. */
int mq_setattr(mqd_t mqdes, const struct mq_attr *newattr,
	       struct mq_attr *oldattr)
{
	int found = 0;

	if (oldattr && mq_getattr(mqdes, oldattr) != 0)
		return -1;
	pthread_mutex_lock(&mq_table_lock);
	for (size_t i = 0; i < mq_table_len; i++) {
		if (mq_table[i].fd == mqdes) {
			mq_table[i].nonblock =
				(newattr->mq_flags & O_NONBLOCK) != 0;
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&mq_table_lock);
	if (!found) {
		errno = EBADF;
		return -1;
	}
	return 0;
}

/* ---- send / receive ---------------------------------------------------- */

static int valid_abstime(const struct timespec *t)
{
	return !t || (t->tv_nsec >= 0 && t->tv_nsec < 1000000000L);
}

/* Sleep on *seq while it still holds `val'.  The lock is NOT held. */
static int q_wait(uint32_t *seq, uint32_t val, const struct timespec *abs)
{
	long r = futex_wait(seq, val, abs);

	if (r == -ETIMEDOUT)
		return ETIMEDOUT;
	if (r == -EINTR)
		return EINTR;
	return 0;
}

int mq_timedsend(mqd_t mqdes, const char *msg, size_t len, unsigned int prio,
		 const struct timespec *abstime)
{
	struct mq_desc d;
	struct mq_shared *q;
	struct mq_slot *s;
	int32_t i, *link;
	int notify = 0;
	pid_t npid = 0;
	int nsigno = 0;
	union sigval nval = { 0 };

	if (mq_lookup(mqdes, &d) != 0)
		return -1;
	if (d.accmode == O_RDONLY) {
		errno = EBADF;
		return -1;
	}
	q = d.q;
	if ((long)len > q->msgsize || len > (size_t)LONG_MAX) {
		errno = EMSGSIZE;
		return -1;
	}
	if (prio >= MQ_PRIO_MAX) {
		errno = EINVAL;
		return -1;
	}

	q_lock(q);
	while (q->curmsgs >= q->maxmsg) {
		uint32_t seq;
		int e;

		if (d.nonblock) {
			q_unlock(q);
			errno = EAGAIN;
			return -1;
		}
		if (!valid_abstime(abstime)) {
			q_unlock(q);
			errno = EINVAL;
			return -1;
		}
		seq = __atomic_load_n(&q->send_seq, __ATOMIC_RELAXED);
		q_unlock(q);
		e = q_wait(&q->send_seq, seq, abstime);
		if (e) {
			errno = e;
			return -1;
		}
		q_lock(q);
	}

	i = q->free_head;
	s = q_slot(q, i);
	q->free_head = s->next;
	s->prio = prio;
	s->len = len;
	memcpy(s + 1, msg, len);
	/* After every message of the same or a higher priority. */
	link = &q->head;
	while (*link != -1 && q_slot(q, *link)->prio >= prio)
		link = &q_slot(q, *link)->next;
	s->next = *link;
	*link = i;
	q->curmsgs++;

	/* A message arriving on an empty queue is what a registration waits
	 * for -- when no receiver is already waiting to take it. */
	if (q->curmsgs == 1 && q->notify_pid != 0 && q->recv_waiters == 0) {
		if (q->notify_kind == SIGEV_SIGNAL) {
			notify = 1;
			npid = q->notify_pid;
			nsigno = q->notify_signo;
			nval = q->notify_value;
		}
		q->notify_pid = 0;
	}
	__atomic_add_fetch(&q->recv_seq, 1, __ATOMIC_RELEASE);
	q_unlock(q);
	futex_wake(&q->recv_seq, INT_MAX);
	if (notify)
		sigqueue(npid, nsigno, nval);
	return 0;
}

int mq_send(mqd_t mqdes, const char *msg, size_t len, unsigned int prio)
{
	return mq_timedsend(mqdes, msg, len, prio, NULL);
}

ssize_t mq_timedreceive(mqd_t mqdes, char *msg, size_t len,
			unsigned int *prio, const struct timespec *abstime)
{
	struct mq_desc d;
	struct mq_shared *q;
	struct mq_slot *s;
	int32_t i;
	size_t n;

	if (mq_lookup(mqdes, &d) != 0)
		return -1;
	if (d.accmode == O_WRONLY) {
		errno = EBADF;
		return -1;
	}
	q = d.q;
	if (len < (size_t)q->msgsize) {
		errno = EMSGSIZE;
		return -1;
	}

	q_lock(q);
	while (q->curmsgs == 0) {
		uint32_t seq;
		int e;

		if (d.nonblock) {
			q_unlock(q);
			errno = EAGAIN;
			return -1;
		}
		if (!valid_abstime(abstime)) {
			q_unlock(q);
			errno = EINVAL;
			return -1;
		}
		seq = __atomic_load_n(&q->recv_seq, __ATOMIC_RELAXED);
		q->recv_waiters++;
		q_unlock(q);
		e = q_wait(&q->recv_seq, seq, abstime);
		q_lock(q);
		q->recv_waiters--;
		if (e) {
			q_unlock(q);
			errno = e;
			return -1;
		}
	}

	i = q->head;
	s = q_slot(q, i);
	q->head = s->next;
	n = (size_t)s->len;
	memcpy(msg, s + 1, n);
	if (prio)
		*prio = s->prio;
	s->next = q->free_head;
	q->free_head = i;
	q->curmsgs--;
	__atomic_add_fetch(&q->send_seq, 1, __ATOMIC_RELEASE);
	q_unlock(q);
	futex_wake(&q->send_seq, INT_MAX);
	return (ssize_t)n;
}

ssize_t mq_receive(mqd_t mqdes, char *msg, size_t len, unsigned int *prio)
{
	return mq_timedreceive(mqdes, msg, len, prio, NULL);
}

/* ---- notification ------------------------------------------------------ */

int mq_notify(mqd_t mqdes, const struct sigevent *sevp)
{
	struct mq_desc d;
	struct mq_shared *q;
	int32_t me = (int32_t)getpid();

	if (mq_lookup(mqdes, &d) != 0)
		return -1;
	q = d.q;
	if (sevp) {
		if (sevp->sigev_notify != SIGEV_SIGNAL &&
		    sevp->sigev_notify != SIGEV_NONE) {
			errno = EINVAL;
			return -1;
		}
		if (sevp->sigev_notify == SIGEV_SIGNAL &&
		    (sevp->sigev_signo <= 0 || sevp->sigev_signo >= NSIG)) {
			errno = EINVAL;
			return -1;
		}
	}

	q_lock(q);
	if (!sevp) {
		if (q->notify_pid == me)
			q->notify_pid = 0;
		q_unlock(q);
		return 0;
	}
	if (q->notify_pid != 0 && q->notify_pid != me) {
		/* A registration whose process has gone counts for nothing. */
		if (kill(q->notify_pid, 0) == 0 || errno != ESRCH) {
			q_unlock(q);
			errno = EBUSY;
			return -1;
		}
	}
	if (q->notify_pid == me) {
		q_unlock(q);
		errno = EBUSY;
		return -1;
	}
	q->notify_pid = me;
	q->notify_kind = sevp->sigev_notify;
	q->notify_signo = sevp->sigev_signo;
	q->notify_value = sevp->sigev_value;
	q_unlock(q);
	return 0;
}
