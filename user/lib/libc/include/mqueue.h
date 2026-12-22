/*
 * <mqueue.h> -- POSIX message queues.
 *
 * A queue holds up to mq_maxmsg messages of at most mq_msgsize bytes each.
 * mq_receive() always takes the oldest message of the highest priority;
 * mq_send() blocks while the queue is full and mq_receive() while it is
 * empty, unless the descriptor is O_NONBLOCK (EAGAIN) or a timed form's
 * absolute CLOCK_REALTIME deadline passes first (ETIMEDOUT).
 *
 * The queues live in the C library: each is a shared-memory object (under
 * /dev/shm, with a name of its own so it never meets a shm_open() name)
 * mapped into every process that opens it, with the waiting done on futexes
 * inside the mapping.  A queue descriptor is a file descriptor, closed on
 * exec and inherited by fork() like any other.  Opening a queue needs read
 * and write permission on it whatever the access mode asked for, since both
 * a sender and a receiver update the shared state; the access mode then
 * decides which of mq_send()/mq_receive() the descriptor may use (EBADF
 * otherwise).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _MQUEUE_H
#define _MQUEUE_H

#include <sys/types.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int mqd_t;

struct mq_attr {
	long mq_flags;     /* 0 or O_NONBLOCK (per descriptor) */
	long mq_maxmsg;    /* the most messages the queue holds */
	long mq_msgsize;   /* the largest message, in bytes */
	long mq_curmsgs;   /* messages queued now */
	long __pad[4];
};

/* Priorities run from 0 to MQ_PRIO_MAX - 1 (also in <limits.h>). */
#ifndef MQ_PRIO_MAX
#define MQ_PRIO_MAX 32768
#endif

mqd_t mq_open(const char *name, int oflag, ...);
int mq_close(mqd_t mqdes);
int mq_unlink(const char *name);
int mq_getattr(mqd_t mqdes, struct mq_attr *attr);
int mq_setattr(mqd_t mqdes, const struct mq_attr *newattr,
	       struct mq_attr *oldattr);
int mq_send(mqd_t mqdes, const char *msg, size_t len, unsigned int prio);
int mq_timedsend(mqd_t mqdes, const char *msg, size_t len, unsigned int prio,
		 const struct timespec *abstime);
ssize_t mq_receive(mqd_t mqdes, char *msg, size_t len, unsigned int *prio);
ssize_t mq_timedreceive(mqd_t mqdes, char *msg, size_t len,
			unsigned int *prio, const struct timespec *abstime);
/* Ask for a signal (SIGEV_SIGNAL) when a message arrives on an empty queue
 * nobody is waiting on; NULL removes the registration.  One process may be
 * registered at a time (EBUSY otherwise).  SIGEV_THREAD is not provided
 * (EINVAL). */
int mq_notify(mqd_t mqdes, const struct sigevent *sevp);

#ifdef __cplusplus
}
#endif

#endif /* _MQUEUE_H */
