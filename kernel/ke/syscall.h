// LikeOS System Call Interface
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_SYSCALL_H_
#define _KERNEL_SYSCALL_H_

#include <kernel/uapi/types.h>

// Syscall numbers - matching the conventional x86-64 numbering where possible
#define SYS_READ 0
#define SYS_WRITE 1
#define SYS_OPEN 2
#define SYS_CLOSE 3
#define SYS_LSEEK 8
#define SYS_MMAP 9
#define SYS_MUNMAP 11
#define SYS_BRK 12
#define SYS_PIPE 22
#define SYS_YIELD 24 // sched_yield
#define SYS_DUP 32
#define SYS_DUP2 33
#define SYS_GETPID 39
#define SYS_FORK 57
#define SYS_EXECVE 59
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define SYS_GETPPID 110

// Extended syscalls
#define SYS_STAT 200
#define SYS_LSTAT 201
#define SYS_FSTAT 202
#define SYS_ACCESS 203
#define SYS_CHDIR 204
#define SYS_GETCWD 205
#define SYS_UMASK 206
#define SYS_GETUID 207
#define SYS_GETGID 208
#define SYS_GETEUID 209
#define SYS_GETEGID 210
#define SYS_GETGROUPS 211
#define SYS_SETGROUPS 212
#define SYS_GETHOSTNAME 213
#define SYS_UNAME 214
#define SYS_TIME 215
#define SYS_GETTIMEOFDAY 216
#define SYS_FSYNC 217
#define SYS_FTRUNCATE 218
#define SYS_FCNTL 219
#define SYS_IOCTL 220
#define SYS_SETPGID 221
#define SYS_GETPGRP 222
#define SYS_TCGETPGRP 223
#define SYS_TCSETPGRP 224
#define SYS_KILL 225
#define SYS_SETUID 227
#define SYS_SETGID 228
#define SYS_SETEUID 229
#define SYS_SETEGID 230
#define SYS_UNLINK 231
#define SYS_RENAME 232
#define SYS_MKDIR 233
#define SYS_RMDIR 234
#define SYS_LINK 235
#define SYS_SYMLINK 236
#define SYS_READLINK 237
#define SYS_CHMOD 238
#define SYS_FCHMOD 239
#define SYS_CHOWN 240
#define SYS_FCHOWN 241
#define SYS_OPENAT 242
#define SYS_FSTATAT 243
#define SYS_FACCESSAT 244
#define SYS_GETDENTS64 245
#define SYS_GETDENTS 246

// Signal syscalls
#define SYS_RT_SIGACTION 250
#define SYS_RT_SIGPROCMASK 251
#define SYS_RT_SIGPENDING 252
#define SYS_RT_SIGTIMEDWAIT 253
#define SYS_RT_SIGQUEUEINFO 254
#define SYS_RT_SIGSUSPEND 255
#define SYS_RT_SIGRETURN 256
#define SYS_SIGALTSTACK 257
#define SYS_TKILL 258
#define SYS_TGKILL 259
#define SYS_ALARM 260
#define SYS_SETITIMER 261
#define SYS_GETITIMER 262
#define SYS_TIMER_CREATE 263
#define SYS_TIMER_SETTIME 264
#define SYS_TIMER_GETTIME 265
#define SYS_TIMER_GETOVERRUN 266
#define SYS_TIMER_DELETE 267
#define SYS_SIGNALFD 268
#define SYS_SIGNALFD4 269
#define SYS_PAUSE 270
#define SYS_NANOSLEEP 271
#define SYS_CLOCK_GETTIME 272
#define SYS_CLOCK_GETRES 273

// Clock IDs for clock_gettime
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3

// SMP/Threading syscalls (using 310+ to avoid conflicts)
#define SYS_CLONE 310
#define SYS_VFORK 311
#define SYS_EXIT_GROUP 312
#define SYS_GETTID 313
#define SYS_SET_TID_ADDRESS 314
#define SYS_FUTEX 315
#define SYS_SET_ROBUST_LIST 316
#define SYS_GET_ROBUST_LIST 317
#define SYS_ARCH_PRCTL 318 // TLS support (ARCH_SET_FS/ARCH_GET_FS)
#define SYS_FUTEX_REQUEUE 319 // Futex requeue operation

// Scheduling syscalls (using 320+ to avoid conflicts)
#define SYS_SCHED_SETAFFINITY 320
#define SYS_SCHED_GETAFFINITY 321
#define SYS_SCHED_SETSCHEDULER 322
#define SYS_SCHED_GETSCHEDULER 323
#define SYS_SCHED_SETPARAM 324
#define SYS_SCHED_GETPARAM 325
#define SYS_SCHED_GET_PRIORITY_MAX 326
#define SYS_SCHED_GET_PRIORITY_MIN 327
#define SYS_SCHED_RR_GET_INTERVAL 328

// Memory protection
#define SYS_MPROTECT 329

// System management
#define SYS_REBOOT 330

// Process information (LikeOS specific)
#define SYS_GETPROCINFO 331
#define SYS_GETPROCMAPS 407 /* (pid, procmapinfo*, procmap*, max) */

/* Address-space report for one process (SYS_GETPROCMAPS).
 *
 * ps reports a single VSZ total, which cannot distinguish a region table
 * filling up from a few regions growing -- different faults with different
 * fixes.  These carry the region table itself. */
typedef struct procmap {
    uint64_t start;
    uint64_t length;
    uint64_t prot;
    uint64_t flags;
    uint64_t offset;
    int      file_backed;
    int      lazy;
    int      device;
    int      pad;
} procmap_t;

typedef struct procmapinfo {
    int      pid;
    int      tgid;
    uint64_t brk_start;
    uint64_t brk;
    uint64_t mmap_base;
    uint64_t total_bytes;   /* sum of in-use region lengths */
    uint32_t n_regions;     /* in-use records */
    uint32_t capacity;      /* records the table can hold */
    /* The main stack: mapped at exec directly into the page tables, so it is
     * reported here or nowhere.  Must stay in step with the userspace copy in
     * sys/procinfo.h; pthread_getattr_np() is the consumer. */
    uint64_t stack_top;
    uint64_t stack_size;
} procmapinfo_t;


// Filesystem extended syscalls
#define SYS_UTIMENSAT 332
#define SYS_STATFS 333
#define SYS_FSTATFS 334

// System information and kernel log
#define SYS_SYSINFO 335 // Get system info (memory, uptime, loadavg)
#define SYS_KLOGCTL 336 // Kernel ring buffer read/clear
#define SYS_SETTIMEOFDAY 337 // Set system time (and sync to CMOS RTC)
#define SYS_SYNC 338 // Flush all dirty caches to disk

// Socket syscalls (using 340+ to avoid conflicts)
#define SYS_SOCKET 340
#define SYS_BIND 341
#define SYS_LISTEN 342
#define SYS_ACCEPT 343
#define SYS_CONNECT 344
#define SYS_SENDTO 345
#define SYS_RECVFROM 346
#define SYS_SEND 347
#define SYS_RECV 348
#define SYS_SHUTDOWN 349
#define SYS_SETSOCKOPT 350
#define SYS_GETSOCKOPT 351
#define SYS_GETPEERNAME 352
#define SYS_GETSOCKNAME 353
#define SYS_SOCKETPAIR 354
#define SYS_ACCEPT4 355
#define SYS_SENDMSG 356
#define SYS_RECVMSG 357
#define SYS_SENDFILE 358
#define SYS_SELECT 359
#define SYS_PSELECT6 360
#define SYS_POLL 361
#define SYS_PPOLL 362
#define SYS_EPOLL_CREATE 363
#define SYS_EPOLL_CREATE1 364
#define SYS_EPOLL_CTL 365
#define SYS_EPOLL_WAIT 366
#define SYS_EPOLL_PWAIT 367
#define SYS_DUP3 368
#define SYS_DNS_RESOLVE 369
#define SYS_SETHOSTNAME 370
#define SYS_NET_GETINFO \
	371 // Get network info (ARP table, route table, connections)
#define SYS_DHCP_CONTROL 372 // DHCP client control (discover, release, renew)
#define SYS_RAW_SEND 373 // Send raw IP/ICMP/ARP packet
#define SYS_RAW_RECV 374 // Receive raw IP/ICMP/ARP packet
#define SYS_DNS_RESOLVE_REVERSE 375 // Reverse DNS lookup (PTR)
#define SYS_SET_DNS_SERVER 376 // Install resolver server (RFC 3493 stub)
#define SYS_SENDMMSG 377 // (fd, mmsghdr *vec, vlen, flags)
#define SYS_RECVMMSG 378 // (fd, mmsghdr *vec, vlen, flags, timespec *timeout)
#define SYS_EPOLL_PWAIT2 379 // (epfd, events, maxevents, timespec *, sigmask, sigsetsize)

// Process / session management (POSIX)
#define SYS_SETSID 380 // Create a new session
#define SYS_GETSID 381 // Return session ID of process
#define SYS_GETPGID 382 // Return process-group ID of process
#define SYS_GETRUSAGE 383 // Resource usage (RUSAGE_SELF / RUSAGE_CHILDREN)

// Scatter/gather I/O (POSIX)
#define SYS_READV 384
#define SYS_WRITEV 385

// Entropy
#define SYS_GETRANDOM 386

// Credentials (real/effective/saved set+get)
#define SYS_SETRESUID 387
#define SYS_GETRESUID 388
#define SYS_SETRESGID 389
#define SYS_GETRESGID 390
/* Extended attributes.  Each path op takes a trailing nofollow flag so the
 * libc l*-variants reuse the same number; fd (f*) variants are 395-398. */
#define SYS_SETXATTR 391 // (path, name, val, size, flags|0x40000000=nofollow)
#define SYS_GETXATTR 392 // (path, name, val, size, nofollow)
#define SYS_LISTXATTR 393 // (path, list, size, nofollow)
#define SYS_REMOVEXATTR 394 // (path, name, nofollow)
#define SYS_FSETXATTR 395 // (fd, name, val, size, flags)
#define SYS_FGETXATTR 396 // (fd, name, val, size)
#define SYS_FLISTXATTR 397 // (fd, list, size)
#define SYS_FREMOVEXATTR 398 // (fd, name)
#define SYS_DEBUG_DUMP 399 // () root-only: dump TCP/AF_UNIX/PTY tables + tasks
#define SYS_UNLINKAT 405
/* madvise(2).  Only MADV_DONTNEED does anything: it releases the physical
 * pages of a range while LEAVING THE MAPPING IN PLACE, so the next touch
 * faults a fresh zero page.  That is the conventional way to hand memory back
 * without giving up the address space, and it is what an allocator needs when
 * it trims a heap -- using munmap for that punches a hole in the mapping and
 * costs a region record every time. */
#define SYS_MADVISE 406

/* ptrace(2) — observe and control another process.  (request, pid, addr, data)
 *
 * The single most privilege-sensitive call in the kernel: it hands the caller
 * another process's memory and registers outright.  Every request re-checks
 * task_may_access(target, ACCESS_ATTACH) rather than trusting a decision made
 * at attach time, because a tracee can change identity while it is traced.
 * The request numbers and register layout are this system's own; see
 * user/lib/libc/include/sys/ptrace.h for the interface contract. */
#define SYS_PTRACE 408
#define SYS_MINCORE 409 /* (addr, length, vec) page residency, one byte per page */
#define SYS_CLOCK_NANOSLEEP 410 /* (clockid, flags, req, rem) */
#define SYS_MREMAP 411 /* (old_addr, old_size, new_size, flags, new_addr) */
#define SYS_EVENTFD2 412 /* (initval, flags) */
#define SYS_TIMERFD_CREATE 413 /* (clockid, flags) */
#define SYS_TIMERFD_SETTIME 414 /* (fd, flags, new, old) */
#define SYS_TIMERFD_GETTIME 415 /* (fd, cur) */
#define SYS_MEMFD_CREATE 416 /* (name, flags) */
#define SYS_PREAD64 417 /* (fd, buf, count, offset) */
#define SYS_PWRITE64 418 /* (fd, buf, count, offset) */
#define SYS_FDATASYNC 419 /* (fd) */
#define SYS_FALLOCATE 420 /* (fd, mode, offset, len) */
/* Vectored positional I/O with per-call flags (RWF_*): offset -1 uses and
 * advances the file position.  (fd, iov, iovcnt, offset, flags) */
#define SYS_PREADV2 427
#define SYS_PWRITEV2 428
/* msync(2): write what was stored into a shared file mapping to the file.
 * (addr, length, flags) */
#define SYS_MSYNC 429
/* Mounting and the remaining directory-relative name calls. */
#define SYS_MOUNT 430 /* (source, target, fstype, flags, data) */
#define SYS_UMOUNT2 431 /* (target, flags) */
#define SYS_MKNODAT 432 /* (dirfd, path, mode, dev) */
#define SYS_FCHOWNAT 433 /* (dirfd, path, owner, group, flags) */
#define SYS_LINKAT 434 /* (olddirfd, oldpath, newdirfd, newpath, flags) */
#define SYS_SYMLINKAT 435 /* (target, newdirfd, linkpath) */
#define SYS_MKDIRAT 436 /* (dirfd, path, mode) */
#define SYS_RENAMEAT2 437 /* (olddirfd, oldpath, newdirfd, newpath, flags) */
#define SYS_FCHMODAT 438 /* (dirfd, path, mode, flags) */
#define SYS_SYNCFS 439 /* (fd) */
#define SYS_READLINKAT 440 /* (dirfd, path, buf, bufsiz) */
#define SYS_PRCTL 441 /* (option, arg2, arg3, arg4, arg5) */
/* Advisory whole-file locks (kernel/fs/flock.c).  (fd, operation) */
#define SYS_FLOCK 442
#define SYS_PIPE2 443 /* (fds[2], flags) */
#define SYS_PRLIMIT64 444 /* (pid, resource, new, old) */
#define SYS_WAITID 445 /* (idtype, id, siginfo*, options, rusage*) */
#define SYS_GETCPU 446 /* (cpu*, node*, unused) */
#define SYS_CLOSE_RANGE 447 /* (first, last, flags) */
#define SYS_UNSHARE 448 /* (flags) */
#define SYS_SETNS 449 /* (fd, nstype) */
#define SYS_COPY_FILE_RANGE 450 /* (fd_in, off_in*, fd_out, off_out*, len, flags) */
#define SYS_SPLICE 451 /* (fd_in, off_in*, fd_out, off_out*, len, flags) */
#define SYS_TEE 452 /* (fd_in, fd_out, len, flags) */
#define SYS_VMSPLICE 453 /* (fd, iov*, nr_segs, flags) */
#define SYS_PERSONALITY 454 /* (persona) */
/* personality(): the flag that turns address randomisation off for the
 * programs executed from now on, and the flags a set-ID program does not take
 * over from its caller.  Mirrored in user/lib/libc/include/sys/personality.h. */
#define ADDR_NO_RANDOMIZE 0x0040000
#define PER_CLEAR_ON_SETID (0x0400000 | ADDR_NO_RANDOMIZE | 0x0200000 | 0x0100000)
#define MS_ASYNC 1
#define MS_INVALIDATE 2
#define MS_SYNC 4

/* Trace options (PTRACE_SETOPTIONS): which extra events stop the tracee.
 * Mirrored in user/lib/libc/include/sys/ptrace.h. */
#define PTRACE_O_TRACEFORK 0x0001
#define PTRACE_O_TRACEVFORK 0x0002
#define PTRACE_O_TRACECLONE 0x0004
#define PTRACE_O_TRACEEXEC 0x0008
#define PTRACE_O_TRACEEXIT 0x0010
#define PTRACE_O_EXITKILL 0x0020

/* Why a tracee stopped.  Reported in the high bits of the wait status so a
 * tracer can tell an event stop from a plain signal-delivery stop.  Mirrored
 * in user/lib/libc/include/sys/ptrace.h. */
#define PTRACE_EVENT_FORK 1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC 4
#define PTRACE_EVENT_EXIT 5
/* Entry and exit are reported as distinct events rather than left for the
 * tracer to infer by counting stops.  Counting is what a debugger has to do on
 * systems that report both the same way, and it desynchronises the moment a
 * stop is missed -- after which every syscall is reported backwards. */
#define PTRACE_EVENT_SYSCALL_ENTRY 6
#define PTRACE_EVENT_SYSCALL_EXIT 7

#define MADV_NORMAL 0
#define MADV_RANDOM 1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4
/* MADV_FREE: the pages may be reclaimed and the contents lost.  Discarding
 * them at once (as DONTNEED does) is one of the allowed outcomes -- a later
 * read sees zeros, which is what the caller agreed to. */
#define MADV_FREE 8
/* Accepted as hints with nothing behind them. */
#define MADV_REMOVE 9
#define MADV_DONTFORK 10
#define MADV_DOFORK 11
#define MADV_MERGEABLE 12
#define MADV_UNMERGEABLE 13
#define MADV_HUGEPAGE 14
#define MADV_NOHUGEPAGE 15
#define MADV_DONTDUMP 16
#define MADV_DODUMP 17
#define SYS_CHROOT 400

// System V shared memory (the MIT-SHM extension's interface)
/* System V shared memory control commands and the stat structure.  Only the
 * few operations the MIT-SHM extension uses are implemented. */
#define IPC_PRIVATE 0
#define IPC_CREAT 01000
#define IPC_NOWAIT 04000
#define IPC_EXCL 02000
#define IPC_RMID 0
#define IPC_SET 1
#define IPC_STAT 2
#define IPC_INFO 3 /* shmctl: the System V shared memory limits */
#define SHM_RDONLY 010000

struct k_ipc_perm {
	int32_t key;
	uint32_t uid, gid, cuid, cgid;
	uint32_t mode;
	uint32_t seq;
};

/* shmctl(IPC_INFO): the limits, in the layout programs pass a struct
 * shminfo for (shmall in pages, the rest in bytes or counts). */
struct k_shminfo {
	uint64_t shmmax, shmmin, shmmni, shmseg, shmall;
	uint64_t unused[4];
};

struct k_shmid_ds {
	struct k_ipc_perm shm_perm;
	uint64_t shm_segsz;
	int64_t shm_atime, shm_dtime, shm_ctime;
	int32_t shm_cpid, shm_lpid;
	uint64_t shm_nattch;
};

#define SYS_SHMGET 401
#define SYS_SHMAT 402
#define SYS_SHMDT 403
#define SYS_SHMCTL 404 // (path) root-only: confine textual path resolution to a subtree
#define SYS_SEMGET 421
#define SYS_SEMOP 422
#define SYS_SEMCTL 423
#define SYS_INOTIFY_INIT1 424 /* (flags) */
#define SYS_INOTIFY_ADD_WATCH 425 /* (fd, path, mask) */
#define SYS_INOTIFY_RM_WATCH 426 /* (fd, wd) */

// rusage who values
#define RUSAGE_SELF 0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD 1

// NET_GETINFO sub-commands
#define NET_GET_ARP_TABLE 1
#define NET_GET_ROUTE_TABLE 2
#define NET_GET_TCP_CONNECTIONS 3
#define NET_GET_UDP_SOCKETS 4
#define NET_GET_IFACE_STATS 5
#define NET_DNS_QUERY 6
#define NET_GET_NETSTATS 7

// DHCP_CONTROL sub-commands
#define DHCP_CMD_DISCOVER 1
#define DHCP_CMD_RELEASE 2
#define DHCP_CMD_RENEW 3
#define DHCP_CMD_STATUS 4

// Kernel log control operations (for SYS_KLOGCTL)
#define SYSLOG_ACTION_READ 2
#define SYSLOG_ACTION_READ_ALL 3
#define SYSLOG_ACTION_READ_CLEAR 4
#define SYSLOG_ACTION_CLEAR 5
#define SYSLOG_ACTION_SIZE_BUFFER 10

// sysinfo structure returned by SYS_SYSINFO
typedef struct k_sysinfo {
	long uptime; // Seconds since boot
	unsigned long
		loads[3]; // 1, 5, 15 minute load averages (fixed-point << 16)
	unsigned long totalram; // Total usable main memory in bytes
	unsigned long freeram; // Available memory in bytes
	unsigned long sharedram; // Shared memory (kernel heap used)
	unsigned long bufferram; // Memory used by buffers (0 for now)
	unsigned long totalswap; // Total swap space (0)
	unsigned long freeswap; // Free swap space (0)
	unsigned short procs; // Number of current processes
	unsigned long totalhigh; // Total high memory (0)
	unsigned long freehigh; // Free high memory (0)
	unsigned int mem_unit; // Memory unit size in bytes
	unsigned long cached; // Kernel heap used as proxy for cached
	unsigned long available; // Estimated available memory
} k_sysinfo_t;

// Debug/diagnostic syscalls (LikeOS specific)
#define SYS_MEMSTATS 300 // Print memory stats

// Special dirfd value for *at() syscalls
#define AT_FDCWD -100
// faccessat: check using the effective IDs instead of the real IDs
#define AT_EACCESS 0x200
// unlinkat: remove a DIRECTORY rather than a file (same value as AT_EACCESS,
// as in the reference: the two are used by different syscalls and never meet).
#define AT_REMOVEDIR 0x200
// fchownat/fstatat/utimensat/fchmodat: act on a final symlink itself
#define AT_SYMLINK_NOFOLLOW 0x100
// linkat: follow a final symlink of the existing name
#define AT_SYMLINK_FOLLOW 0x400
// an empty path names the file the dirfd refers to
#define AT_EMPTY_PATH 0x1000
// renameat2: fail if the new name exists / swap the two names
#define RENAME_NOREPLACE 0x1
#define RENAME_EXCHANGE 0x2

// File descriptor limits
#define MAX_FDS 1024

// Standard file descriptors
#define STDIN_FD 0
#define STDOUT_FD 1
#define STDERR_FD 2

// Open flags
#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0040
#define O_EXCL 0x0080
#define O_NOCTTY 0x0100
#define O_TRUNC 0x0200
#define O_APPEND 0x0400
#define O_NONBLOCK 0x0800
/* Direct I/O: kept in the open flags; a filesystem that does it (NTFS)
 * writes through to the device, the others treat it as a hint. */
#define O_DIRECT 0x4000
/* Signal-driven I/O: there is no SIGIO delivery, so neither open() nor
 * F_SETFL keeps it and F_GETFL never reports it. */
#define O_ASYNC 0x2000
#define O_CLOEXEC 0x80000
/* A descriptor that only names a file: no access is checked or granted, so
 * reading, writing, ioctl, mmap, chmod and the like fail EBADF on it;
 * fstat, fchdir and the *at() calls work. */
#define O_PATH 0x200000

// Socket creation flags (OR'd into type)
#define SOCK_NONBLOCK O_NONBLOCK
#define SOCK_CLOEXEC O_CLOEXEC

// fcntl commands
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030
#define F_DUPFD_QUERY 1027 /* 1 if arg names the same open file description */
#define F_SETPIPE_SZ 1031 /* resize a pipe's buffer; returns the size */
#define F_GETPIPE_SZ 1032
/* POSIX advisory record locking (see kernel/fs/frlock.c). */
#define F_GETLK 5
#define F_SETLK 6
#define F_SETLKW 7
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

/* Userspace struct flock, x86-64 layout. */
typedef struct k_flock {
	short l_type;
	short l_whence;
	int64_t l_start;
	int64_t l_len;
	int32_t l_pid;
} k_flock_t;

#ifndef FD_CLOEXEC
#define FD_CLOEXEC 1
#endif

// mmap protection flags
#define PROT_NONE 0x0
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4

// mmap flags
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_32BIT 0x40 /* an address below 2 GB */
#define MAP_ANON MAP_ANONYMOUS
/* Pre-fault the whole range at mmap time instead of on first touch.  Only a
 * hint elsewhere; here it is honoured, because a caller asking for it is
 * usually about to hand the memory to a device or to a signal handler that
 * cannot take a page fault. */
#define MAP_POPULATE 0x8000
/* Like MAP_FIXED, but refuses (EEXIST) instead of silently replacing a
 * mapping already at that address. */
#define MAP_FIXED_NOREPLACE 0x100000
/* Pure hints: no bits of behaviour behind them on this kernel. */
#define MAP_NORESERVE 0x4000
#define MAP_STACK 0x20000
/* Huge-page mappings: there is no huge-page pool, so a request for one
 * fails with ENOMEM, as when the pool is empty. */
#define MAP_HUGETLB 0x40000

// mmap failure return
#define MAP_FAILED ((void *)-1)

// Seek whence
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// Error codes
#define EAGAIN 11 // Resource temporarily unavailable
#define EBADF 9 // Bad file descriptor
#define ECHILD 10 // No child processes
#define EINTR 4 // Interrupted system call

/* Not an error a program can ever see: the answer "a signal cut this call
 * short before it had done anything, so it may simply be run again".
 *
 * A handler wants an interrupted call RESUMED, not failed, whenever it was
 * installed with SA_RESTART -- that is the whole meaning of the flag, and a
 * program that sets it is entitled to write no EINTR handling at all.  The
 * decision needs two things the waiting code does not have: which signal is
 * about to be delivered, and its flags.  So the wait says only that it is
 * resumable, and the syscall return path settles it -- into a restart, or
 * into EINTR when the handler did not ask for one.
 *
 * Numbered above the range shared with userspace so it can never be mistaken
 * for one, and syscall_handler() converts every one of them; nothing else
 * may return it to user mode. */
#define ERESTARTSYS 512

/* The SYSCALL instruction is two bytes (0F 05).  Restarting a call means
 * returning to the instruction itself rather than the one after it. */
#define SYSCALL_INSN_LEN 2
#define ESRCH 3 // No such process
#define EIO 5 // I/O error
#define ENOMEM 12 // Out of memory
#define EACCES 13 // Permission denied
#define EFAULT 14 // Bad address
#define ENOEXEC 8 // Exec format error
#define E2BIG 7 // Argument list too long
#define ENOENT 2 // No such file or directory
#define EPERM 1 // Operation not permitted
#define ENOTDIR 20 // Not a directory
#define ENOTTY 25 // Not a typewriter
#define EINVAL 22 // Invalid argument
#define EMFILE 24 // Too many open files
#define ESPIPE 29 // Illegal seek
#define EPIPE 32 // Broken pipe
#define ENOTBLK 15 // Block device required
#define EBUSY 16 // Device or resource busy
#define EEXIST 17 // File exists
#define EXDEV 18 // Cross-device link
#define EISDIR 21 // Is a directory
#define EFBIG 27 // File too large
#define ENXIO 6 // No such device or address
#define ENOSPC 28 // No space left on device
#define EROFS 30 // Read-only file system
#define ENAMETOOLONG 36 // File name too long
#define ENODEV 19 // No such device
#define ENOLCK 37 // No record locks available (fcntl table full)
#define ENOSYS 38 // Function not implemented
#define ENOTEMPTY 39 // Directory not empty
#define ENODATA 61 // No data available (xattr: no such attribute)
#define ETIME 62 // Timer expired
#define ETIMEDOUT 110 // Connection timed out
#define ENOTSOCK 88 // Socket operation on non-socket
#define EDESTADDRREQ 89 // Destination address required
#define EPROTOTYPE 91 // Protocol wrong type for socket
#define ENOPROTOOPT 92 // Protocol not available
#define ESOCKTNOSUPPORT 94 // Socket type not supported
#define EOPNOTSUPP 95 // Operation not supported
#define EAFNOSUPPORT 97 // Address family not supported
#define EADDRINUSE 98 // Address already in use
#define EADDRNOTAVAIL 99 // Cannot assign requested address
#define ENOBUFS 105 // No buffer space available
#define ENETDOWN 100 // Network is down
#define ENETUNREACH 101 // Network is unreachable
#define ECONNABORTED 103 // Connection aborted
#define ECONNRESET 104 // Connection reset by peer
#define EISCONN 106 // Already connected
#define ENOTCONN 107 // Not connected
#define ECONNREFUSED 111 // Connection refused
#define EINPROGRESS 115 // Operation now in progress
#define EHOSTDOWN 112 // Host is down
#define EHOSTUNREACH 113 // No route to host
#define EPROTO 71 // Protocol error
#define ERANGE 34 // Math result not representable
#define ENOMSG 42 // No message of desired type
#define EIDRM 43 // Identifier removed
#define ELOOP 40 // Too many symbolic links
#define ENFILE 23 // File table overflow
#define EMSGSIZE 90 // Message too long
/* The storage stack's error vocabulary (block layer, ATA/AHCI, SCSI
 * translation); the numbers are the conventional ones the libc's
 * <errno.h> uses. */
#define ENOLINK 67 // Link has been severed
#define EBADMSG 74 // Not a data message (corrupt structure)
#define EOVERFLOW 75 // Value too large for defined data type
#define EILSEQ 84 // Illegal byte sequence
#define EUCLEAN 117 // Structure needs cleaning (a journal to replay first)
#define EREMOTEIO 121 // Remote I/O error (device-reported failure)
#define ENOMEDIUM 123 // No medium found
#define EMEDIUMTYPE 124 // Wrong medium type
#define ECANCELED 125 // Operation canceled

// Syscall handler prototype
int64_t syscall_handler(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
			uint64_t a4, uint64_t a5, uint64_t a6);

// ============================================================================
// Process info structure for SYS_GETPROCINFO
// ============================================================================
typedef struct procinfo {
	int pid; // Process ID
	int ppid; // Parent PID
	int tgid; // Thread group ID
	int pgid; // Process group ID
	int sid; // Session ID
	int uid; // Real user ID
	int gid; // Real group ID
	int euid; // Effective user ID
	int egid; // Effective group ID
	int state; // 0=READY 1=RUNNING 2=BLOCKED 3=STOPPED 4=ZOMBIE
	int nice; // Nice value (always 0 for now)
	int nr_threads; // Number of threads in thread group
	int on_cpu; // CPU number the task runs on
	int exit_code; // Exit status (for zombies)
	int tty_nr; // Controlling terminal (0 = none)
	int is_kernel; // 1 if kernel task, 0 if user
	uint64_t start_tick; // Tick when process started
	uint64_t utime_ticks; // User-mode ticks
	uint64_t stime_ticks; // Kernel-mode ticks
	uint64_t vsz; // Virtual memory size (bytes)
	uint64_t rss; // Resident set size (pages)
	/* Kernel address of the call this task is asleep in (0 if not blocked).
	 * Must stay in step with procinfo_t in the libc's <sys/procinfo.h>. */
	uint64_t wchan;
	char comm[256]; // Process name (basename of executable)
	char cmdline[1024]; // Full command line (argv joined by spaces)
	char environ[2048]; // Environment (envp joined by spaces)
	char cwd[256]; // Current working directory
} procinfo_t;

/* Drop the reference held by one descriptor-table slot, whatever kind of
 * object the slot holds -- a file, a pipe end, a socket, an epoll instance.
 *
 * Exported because a kernel object can itself hold a descriptor: one sent
 * in-band over a socket and never received still owes a release when the
 * socket carrying it is destroyed, and the socket cannot know what kind of
 * thing it is holding. */
struct vfs_file;
void fd_release_entry(struct vfs_file *entry);

#endif // _KERNEL_SYSCALL_H_
