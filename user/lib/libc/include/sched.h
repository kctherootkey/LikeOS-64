/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SCHED_H
#define _SCHED_H

#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// Scheduling policies
#define SCHED_NORMAL    0
#define SCHED_OTHER     0  // Alias for SCHED_NORMAL
#define SCHED_FIFO      1
#define SCHED_RR        2
#define SCHED_BATCH     3
#define SCHED_IDLE      5
#define SCHED_DEADLINE  6

// Clone flags
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PTRACE         0x00002000
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000
#define CLONE_UNTRACED       0x00800000
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_STOPPED        0x02000000
#define CLONE_NEWUTS         0x04000000
#define CLONE_NEWIPC         0x08000000
#define CLONE_NEWCGROUP      0x02000000
#define CLONE_NEWUSER        0x10000000
#define CLONE_NEWPID         0x20000000
#define CLONE_NEWNET         0x40000000
#define CLONE_IO             0x80000000
#define CLONE_NEWTIME        0x00000080   /* unshare() only */

// CPU set for affinity (supports up to 64 CPUs)
/* CPU_SETSIZE and cpu_set_t are in <bits/sched_param.h>: the thread
 * attribute type embeds a set, and that type is visible from
 * <sys/types.h> too. */

// CPU set macros
#define CPU_ZERO(set)       do { (set)->bits[0] = 0; } while(0)
#define CPU_SET(cpu, set)   do { (set)->bits[0] |= (1UL << (cpu)); } while(0)
#define CPU_CLR(cpu, set)   do { (set)->bits[0] &= ~(1UL << (cpu)); } while(0)
#define CPU_ISSET(cpu, set) (((set)->bits[0] & (1UL << (cpu))) != 0)

// Count bits set in CPU mask (simple implementation without __builtin_popcount)
static __inline int __cpu_count(const cpu_set_t* set) {
    unsigned long v = set->bits[0];
    int count = 0;
    while (v) {
        count += (v & 1);
        v >>= 1;
    }
    return count;
}
#define CPU_COUNT(set)      __cpu_count(set)

/* Sets of any size, allocated with CPU_ALLOC() and used with the *_S forms,
 * which take the set's size in bytes (CPU_ALLOC_SIZE()).  A cpu number past
 * the end of the set is ignored by CPU_SET_S/CPU_CLR_S and reads as clear. */
#define __CPU_NBITS (8 * sizeof(unsigned long))
#define CPU_ALLOC_SIZE(count) \
	((((size_t)(count) + __CPU_NBITS - 1) / __CPU_NBITS) * sizeof(unsigned long))
#define CPU_ALLOC(count)    __sched_cpualloc(count)
#define CPU_FREE(set)       __sched_cpufree(set)
#define CPU_COUNT_S(setsize, set) __sched_cpucount(setsize, set)
#define CPU_ZERO_S(setsize, set) \
	do { \
		size_t __i; \
		for (__i = 0; __i < (setsize) / sizeof(unsigned long); __i++) \
			(set)->bits[__i] = 0; \
	} while (0)
#define CPU_SET_S(cpu, setsize, set) \
	do { \
		size_t __c = (size_t)(cpu); \
		if (__c / 8 < (setsize)) \
			(set)->bits[__c / __CPU_NBITS] |= 1UL << (__c % __CPU_NBITS); \
	} while (0)
#define CPU_CLR_S(cpu, setsize, set) \
	do { \
		size_t __c = (size_t)(cpu); \
		if (__c / 8 < (setsize)) \
			(set)->bits[__c / __CPU_NBITS] &= ~(1UL << (__c % __CPU_NBITS)); \
	} while (0)
#define CPU_ISSET_S(cpu, setsize, set) \
	((size_t)(cpu) / 8 < (setsize) && \
	 ((set)->bits[(size_t)(cpu) / __CPU_NBITS] >> \
	  ((size_t)(cpu) % __CPU_NBITS) & 1UL) != 0)
#define CPU_EQUAL_S(setsize, a, b) (__sched_cpuequal(setsize, a, b))
#define CPU_EQUAL(a, b)     CPU_EQUAL_S(sizeof(cpu_set_t), a, b)
#define __CPU_OP_S(setsize, dst, a, b, op) \
	do { \
		size_t __i; \
		for (__i = 0; __i < (setsize) / sizeof(unsigned long); __i++) \
			(dst)->bits[__i] = (a)->bits[__i] op (b)->bits[__i]; \
	} while (0)
#define CPU_AND_S(setsize, dst, a, b) __CPU_OP_S(setsize, dst, a, b, &)
#define CPU_OR_S(setsize, dst, a, b)  __CPU_OP_S(setsize, dst, a, b, |)
#define CPU_XOR_S(setsize, dst, a, b) __CPU_OP_S(setsize, dst, a, b, ^)
#define CPU_AND(dst, a, b)  CPU_AND_S(sizeof(cpu_set_t), dst, a, b)
#define CPU_OR(dst, a, b)   CPU_OR_S(sizeof(cpu_set_t), dst, a, b)
#define CPU_XOR(dst, a, b)  CPU_XOR_S(sizeof(cpu_set_t), dst, a, b)
cpu_set_t *__sched_cpualloc(size_t count);
void __sched_cpufree(cpu_set_t *set);
int __sched_cpucount(size_t setsize, const cpu_set_t *set);
int __sched_cpuequal(size_t setsize, const cpu_set_t *a, const cpu_set_t *b);

// Scheduling parameters
/* struct sched_param lives in <bits/sched_param.h>: the thread attribute
 * type embeds it, and that type is visible from <sys/types.h> too. */
#include <bits/sched_param.h>

// Basic scheduling
int sched_yield(void);

// Thread/process creation
pid_t clone(int (*__fn)(void *), void *__stack, int __flags, void *__arg, ...);
pid_t vfork(void);
pid_t gettid(void);

// CPU affinity
int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t* mask);
int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask);

// Scheduling policy and parameters
int sched_setscheduler(pid_t pid, int policy, const struct sched_param* param);
int sched_getscheduler(pid_t pid);
int sched_setparam(pid_t pid, const struct sched_param* param);
int sched_getparam(pid_t pid, struct sched_param* param);

// Priority range
int sched_get_priority_max(int policy);
int sched_get_priority_min(int policy);
int sched_rr_get_interval(pid_t pid, struct timespec* tp);

// Exit all threads in process group
void exit_group(int status) __attribute__((noreturn));

// Thread ID management
int set_tid_address(int* tidptr);

/* The processor the caller runs on (it may move at any time). */
int sched_getcpu(void);
int getcpu(unsigned int* cpu, unsigned int* node);

/* Give the calling thread its own copy of what it shares: CLONE_FILES and
 * CLONE_FS.  There are no namespaces: every CLONE_NEW* flag is EINVAL, and
 * setns() fails with ENOSYS. */
int unshare(int flags);
int setns(int fd, int nstype);

// Robust futex list
int set_robust_list(void* head, size_t len);
int get_robust_list(pid_t pid, void** head_ptr, size_t* len_ptr);

// arch_prctl codes for TLS
#define ARCH_SET_GS     0x1001
#define ARCH_SET_FS     0x1002
#define ARCH_GET_FS     0x1003
#define ARCH_GET_GS     0x1004

// Architecture-specific thread state (TLS)
int arch_prctl(int code, unsigned long addr);

#ifdef __cplusplus
}
#endif

#endif
