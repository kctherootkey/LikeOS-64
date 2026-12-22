/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _UNISTD_H
#define _UNISTD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* The whence values of lseek(2).  POSIX has <unistd.h> and <fcntl.h>
 * define them as well as <stdio.h>; software that seeks a descriptor
 * without ever touching stdio counts on it. */
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif
/* lseek(2) to the next data or the next hole (see <fcntl.h>). */
#ifndef SEEK_DATA
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* POSIX conformance level implemented by this libc (required by POSIX;
 * ported software keys feature selection off it, e.g. termios vs old
 * BSD tty interfaces). */
#define _POSIX_VERSION  200809L
#define _POSIX2_VERSION 200809L

/* POSIX option macros.  These are how a program asks what the system actually
 * supports, and leaving them out is not neutral: code that feature-tests falls
 * back to an older interface.  X11's Xos_r.h is exactly that case — without
 * _POSIX_THREAD_SAFE_FUNCTIONS it selects a four-argument getpwnam_r that no
 * POSIX system has had in decades, and the build fails on the arity.
 *
 * Only options that are genuinely implemented are declared here. */
#define _POSIX_THREAD_SAFE_FUNCTIONS 200809L /* the *_r family */
#define _POSIX_THREADS               200809L /* pthreads (inside libc) */
#define _POSIX_REENTRANT_FUNCTIONS   1
#define _POSIX_MAPPED_FILES          200809L /* mmap/munmap/msync */
#define _POSIX_SHARED_MEMORY_OBJECTS 200809L /* shm_open/shm_unlink */
#define _POSIX_MEMORY_PROTECTION     200809L /* mprotect */
#define _POSIX_JOB_CONTROL           1
#define _POSIX_SAVED_IDS             1
#define _POSIX_TIMERS                200809L
#define _POSIX_MONOTONIC_CLOCK       200809L
#define _POSIX_READER_WRITER_LOCKS   200809L
#define _POSIX_SPIN_LOCKS            200809L
#define _POSIX_BARRIERS              200809L
#define _POSIX_SEMAPHORES            (-1) /* sem_open/sem_init: not implemented */
#define _POSIX_MESSAGE_PASSING       200809L /* mq_* (<mqueue.h>) */
#define _POSIX_PRIORITY_SCHEDULING   (-1) /* sched_setscheduler: not implemented */
#define _POSIX_REALTIME_SIGNALS      200809L /* sigqueue, sigtimedwait, SIGRTMIN.. */
#define _POSIX_FSYNC                 200809L
#define _POSIX_ADVISORY_INFO         200809L /* posix_fadvise, posix_fallocate.. */
#define _POSIX_CPUTIME               200809L /* CLOCK_PROCESS_CPUTIME_ID */
#define _POSIX_THREAD_CPUTIME        200809L /* CLOCK_THREAD_CPUTIME_ID */
#define _POSIX_CLOCK_SELECTION       200809L /* clock_nanosleep, condattr clock */
#define _POSIX_TIMEOUTS              200809L /* the *_timedlock/timedwait family */
#define _POSIX_SPAWN                 200809L
#define _POSIX_REGEXP                1
#define _POSIX_SHELL                 1
#define _POSIX_THREAD_ATTR_STACKADDR 200809L
#define _POSIX_THREAD_ATTR_STACKSIZE 200809L
#define _POSIX_ASYNCHRONOUS_IO       200809L /* <aio.h> */
#define _POSIX_SYNCHRONIZED_IO       (-1) /* O_DSYNC/O_SYNC not distinguished */
#define _POSIX_V6_LP64_OFF64         1
#define _POSIX_V7_LP64_OFF64         1

// File operations
int open(const char* pathname, int flags, ...);
ssize_t read(int fd, void* buf, size_t count);
/* Positional I/O: at `offset', leaving the descriptor's position alone. */
ssize_t pread(int fd, void *buf, size_t count, off_t offset);
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset);
#define pread64 pread
#define pwrite64 pwrite
ssize_t write(int fd, const void* buf, size_t count);
int close(int fd);
/* Close every descriptor in [first, last] -- or, with CLOSE_RANGE_CLOEXEC,
 * mark them close-on-exec.  CLOSE_RANGE_UNSHARE first gives the caller its
 * own descriptor table. */
#define CLOSE_RANGE_UNSHARE (1U << 1)
#define CLOSE_RANGE_CLOEXEC (1U << 2)
int close_range(unsigned int first, unsigned int last, int flags);
off_t lseek(int fd, off_t offset, int whence);
int pipe(int pipefd[2]);
int pipe2(int pipefd[2], int flags);
int getpagesize(void);
int getdtablesize(void);

// Access and directories
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
int access(const char* path, int mode);
int faccessat(int dirfd, const char* path, int mode, int flags);
/* access() with the effective user and group IDs instead of the real ones. */
int eaccess(const char* path, int mode);
int euidaccess(const char* path, int mode);
int chdir(const char* path);
int fchdir(int fd);
int chroot(const char* path);
char* getcwd(char* buf, size_t size);

// User/group IDs
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int getgroups(int size, gid_t list[]);
int setuid(uid_t uid);
int seteuid(uid_t uid);
int setgid(gid_t gid);
int setegid(gid_t gid);
/* The count stays an int (the register width every caller was built with);
 * the list is of gid_t. */
int setgroups(int size, const gid_t* list);
int setreuid(uid_t ruid, uid_t euid);
int setregid(gid_t rgid, gid_t egid);
int setresuid(uid_t ruid, uid_t euid, uid_t suid);
int setresgid(gid_t rgid, gid_t egid, gid_t sgid);
/* Pointers to uid_t and gid_t, not to int.  Every other system declares them
 * that way, and software that has to prototype them itself -- GLib does,
 * because they are missing from some systems' headers -- writes the
 * conventional signature and then collides with one that does not match. */
int getresuid(uid_t* ruid, uid_t* euid, uid_t* suid);
int getresgid(gid_t* rgid, gid_t* egid, gid_t* sgid);
int initgroups(const char* user, gid_t group);

// Process groups / terminal
int setpgid(pid_t pid, pid_t pgid);
pid_t getpgrp(void);
/* POSIX spells this with no arguments and defines it as setpgid(0, 0).  The
 * two-argument BSD form of the same name is not provided: the two cannot
 * coexist, and this is the one POSIX standardised. */
pid_t setpgrp(void);
pid_t tcgetpgrp(int fd);
int tcsetpgrp(int fd, pid_t pgrp);
int kill(pid_t pid, int sig);

// Sessions
pid_t setsid(void);

/* Detach from the controlling terminal and run in the background.
 *
 * Forks, leaves the parent, starts a new session, and unless told otherwise
 * changes to / and points the three standard descriptors at /dev/null.  Not
 * POSIX -- it is BSD's, and in every C library since.
 *
 * `nochdir' keeps the current directory (which pins the filesystem it is on);
 * `noclose' keeps the standard descriptors, which is what a daemon that has
 * already redirected its own output wants. */
int daemon(int nochdir, int noclose);
pid_t getsid(pid_t pid);
pid_t getpgid(pid_t pid);

/* Process environment vector. Defined in libc; may be NULL. */
extern char **environ;

// Misc
unsigned int alarm(unsigned int seconds);
unsigned int sleep(unsigned int seconds);
/* Implemented in libc but not previously declared here, so every caller got an
 * implicit declaration — which -Werror=implicit turns into a build failure. */
int usleep(useconds_t usec);
int pause(void);
pid_t vfork(void);
int gethostname(char* name, size_t len);
int sethostname(const char *name, size_t len);
char* getlogin(void);
int getlogin_r(char* buf, size_t bufsize);
int setlogin(const char* name);
int fsync(int fd);
int fdatasync(int fd);
/* Processors online / configured (the sysconf() values, as ints). */
int get_nprocs(void);
int get_nprocs_conf(void);
#define lseek64 lseek
#define ftruncate64 ftruncate
void sync(void);
int ftruncate(int fd, off_t length);
int truncate(const char* path, off_t length);
int fcntl(int fd, int cmd, ...);
int isatty(int fd);
char *ttyname(int fd);
int ttyname_r(int fd, char *buf, size_t len);
int unlink(const char* path);
int unlinkat(int dirfd, const char* pathname, int flags);
int rename(const char* oldpath, const char* newpath);
int mkdir(const char* path, mode_t mode);
int rmdir(const char* path);
int link(const char* oldpath, const char* newpath);
int symlink(const char* target, const char* linkpath);
ssize_t readlink(const char* path, char* buf, size_t bufsiz);
ssize_t readlinkat(int dirfd, const char* path, char* buf, size_t bufsiz);
int chown(const char* path, uid_t owner, gid_t group);
int fchown(int fd, uid_t owner, gid_t group);
int lchown(const char* path, uid_t owner, gid_t group);
int fchownat(int dirfd, const char* path, uid_t owner, gid_t group, int flags);
int linkat(int olddirfd, const char* oldpath, int newdirfd,
	   const char* newpath, int flags);
int symlinkat(const char* target, int newdirfd, const char* linkpath);
int syncfs(int fd);
/* Copy up to `len' bytes between two regular files inside the kernel.  A
 * NULL offset pointer uses and advances the descriptor's position; a given
 * one is used and advanced instead, the position left alone.  `flags' must
 * be 0.  Returns the bytes copied (0 at the end of the input) or -1. */
ssize_t copy_file_range(int fd_in, off_t* off_in, int fd_out, off_t* off_out,
                        size_t len, unsigned int flags);

// Timestamp operations
#include <time.h>
int utimensat(int dirfd, const char* pathname, const struct timespec times[2], int flags);

// getdents wrappers
struct dirent;
int getdents(int fd, struct dirent* dirp, unsigned int count);
int getdents64(int fd, void* dirp, unsigned int count);

/* PTY helpers.
 *
 * POSIX puts these in <stdlib.h>, not here, and that is where the canonical
 * declarations are.  They are repeated here because code in this tree has
 * always found them through <unistd.h> and a header is a promise; but anything
 * probing for them looks in <stdlib.h> -- VTE's configure does exactly that
 * and concluded the system had no grantpt at all. */
int posix_openpt(int flags);
int grantpt(int fd);
int unlockpt(int fd);
char* ptsname(int fd);
int   ptsname_r(int fd, char* buf, size_t buflen);

/* getopt(): POSIX declares it here as well as in <getopt.h>, which is where
 * the GNU getopt_long extension lives.  Code that includes only <unistd.h> —
 * the portable spelling — must still see it. */
int getopt(int argc, char * const argv[], const char *optstring);
extern char *optarg;
extern int optind, opterr, optopt;

// Scheduling
int sched_yield(void);

// Root-only: dump kernel diagnostic tables (TCP/AF_UNIX/PTY/tasks) to the tty.
int debug_dump(void);

// Process operations
pid_t getpid(void);
pid_t getppid(void);
pid_t fork(void);
int execve(const char* pathname, char* const argv[], char* const envp[]);
int execv(const char* pathname, char* const argv[]);
int execvp(const char* file, char* const argv[]);
int execl(const char *pathname, const char *arg, ... /*, (char *)NULL */);
int execlp(const char *file, const char *arg, ... /*, (char *)NULL */);
int execle(const char *pathname, const char *arg, ... /*, (char *)NULL, char *const envp[] */);
/* execvp() with an environment of the caller's choosing. */
int execvpe(const char* file, char* const argv[], char* const envp[]);
/* Execute the program open on `fd' (through /proc/self/fd). */
int fexecve(int fd, char* const argv[], char* const envp[]);
/* Process accounting.  This system keeps no accounting records: ENOSYS. */
int acct(const char* filename);
/* Add `inc' to the nice value; returns the new one (-1 is a valid result:
 * clear errno first to tell it from a failure). */
int nice(int inc);
void _exit(int status) __attribute__((noreturn));
/* Ends THIS thread only; _exit() above ends the whole process (SYS_EXIT_GROUP).
 * Used by pthread_exit() on a joinable thread -- not an application interface. */
void __thread_exit(int status) __attribute__((noreturn));

// Timestamps
int futimens(int fd, const struct timespec times[2]);

// File descriptor operations
int dup(int oldfd);
int dup2(int oldfd, int newfd);
int dup3(int oldfd, int newfd, int flags);

// Memory
void* sbrk(intptr_t increment);
int brk(void* addr);

// System information
struct sysinfo;
int sysinfo(struct sysinfo *info);

// Kernel log
int klogctl(int type, char *bufp, int len);

// pathconf / fpathconf constants
#define PIPE_BUF        4096
#define _PC_MAX_CANON           1
#define _PC_MAX_INPUT           2
#define _PC_PIPE_BUF    4
#define _PC_PATH_MAX    5
#define _PC_NAME_MAX    6
#define _PC_LINK_MAX    7
#define _PC_VDISABLE            8
#define _PC_SYNC_IO             9
#define _PC_ASYNC_IO            10
#define _PC_PRIO_IO             11
#define _PC_FILESIZEBITS        13
#define _PC_REC_INCR_XFER_SIZE  14
#define _PC_REC_MAX_XFER_SIZE   15
#define _PC_REC_MIN_XFER_SIZE   16
#define _PC_REC_XFER_ALIGN      17
#define _PC_ALLOC_SIZE_MIN      18
#define _PC_SYMLINK_MAX         19
#define _PC_2_SYMLINKS          20

long fpathconf(int fd, int name);
long pathconf(const char *path, int name);
long sysconf(int name);

// sysconf constants
#define _SC_PAGESIZE      30
#define _SC_PAGE_SIZE     _SC_PAGESIZE
#define _SC_OPEN_MAX      4
#define _SC_CLK_TCK       2
/* Processor counts.  Values are the reference numbering, like the entries
 * above, so a program that hardcodes them (some configure scripts do) agrees
 * with us. */
#define _SC_NPROCESSORS_CONF  83
#define _SC_NPROCESSORS_ONLN  84
/* Suggested buffer sizes for the reentrant passwd and group lookups.
 *
 * The pattern getpwnam_r imposes is: ask sysconf how big a buffer to bring,
 * allocate that, call, and grow on ERANGE.  A program that does that and gets
 * -1 from sysconf has to invent a size, and several do not bother to check --
 * dbus asks for _SC_GETPW_R_SIZE_MAX and would not compile without it. */
#define _SC_GETPW_R_SIZE_MAX  70
#define _SC_GETGR_R_SIZE_MAX  69
/* Limits a few configure scripts and programs ask about directly. */
#define _SC_ARG_MAX           0
#define _SC_CHILD_MAX         1
#define _SC_NGROUPS_MAX       3
#define _SC_JOB_CONTROL       7
#define _SC_SAVED_IDS         8
#define _SC_VERSION           29
#define _SC_LINE_MAX          43
#define _SC_HOST_NAME_MAX     180
#define _SC_SYMLOOP_MAX       173
#define _SC_PHYS_PAGES        85
#define _SC_AVPHYS_PAGES      86
/* The rest of the conventional numbering.  sysconf() answers every one of
 * them: a limit, an option's version, or -1 for an option this system does
 * not provide (errno untouched, as POSIX says). */
#define _SC_STREAM_MAX                   5
#define _SC_TZNAME_MAX                   6
#define _SC_REALTIME_SIGNALS             9
#define _SC_PRIORITY_SCHEDULING          10
#define _SC_TIMERS                       11
#define _SC_ASYNCHRONOUS_IO              12
#define _SC_PRIORITIZED_IO               13
#define _SC_SYNCHRONIZED_IO              14
#define _SC_FSYNC                        15
#define _SC_MAPPED_FILES                 16
#define _SC_MEMLOCK                      17
#define _SC_MEMLOCK_RANGE                18
#define _SC_MEMORY_PROTECTION            19
#define _SC_MESSAGE_PASSING              20
#define _SC_SEMAPHORES                   21
#define _SC_SHARED_MEMORY_OBJECTS        22
#define _SC_AIO_LISTIO_MAX               23
#define _SC_AIO_MAX                      24
#define _SC_AIO_PRIO_DELTA_MAX           25
#define _SC_DELAYTIMER_MAX               26
#define _SC_MQ_OPEN_MAX                  27
#define _SC_MQ_PRIO_MAX                  28
#define _SC_RTSIG_MAX                    31
#define _SC_SEM_NSEMS_MAX                32
#define _SC_SEM_VALUE_MAX                33
#define _SC_SIGQUEUE_MAX                 34
#define _SC_TIMER_MAX                    35
#define _SC_BC_BASE_MAX                  36
#define _SC_BC_DIM_MAX                   37
#define _SC_BC_SCALE_MAX                 38
#define _SC_BC_STRING_MAX                39
#define _SC_COLL_WEIGHTS_MAX             40
#define _SC_EXPR_NEST_MAX                42
#define _SC_RE_DUP_MAX                   44
#define _SC_2_VERSION                    46
#define _SC_2_C_BIND                     47
#define _SC_2_C_DEV                      48
#define _SC_2_FORT_DEV                   49
#define _SC_2_FORT_RUN                   50
#define _SC_2_SW_DEV                     51
#define _SC_2_LOCALEDEF                  52
#define _SC_IOV_MAX                      60
#define _SC_UIO_MAXIOV                   _SC_IOV_MAX
#define _SC_THREADS                      67
#define _SC_THREAD_SAFE_FUNCTIONS        68
#define _SC_LOGIN_NAME_MAX               71
#define _SC_TTY_NAME_MAX                 72
#define _SC_THREAD_DESTRUCTOR_ITERATIONS 73
#define _SC_THREAD_KEYS_MAX              74
#define _SC_THREAD_STACK_MIN             75
#define _SC_THREAD_THREADS_MAX           76
#define _SC_THREAD_ATTR_STACKADDR        77
#define _SC_THREAD_ATTR_STACKSIZE        78
#define _SC_THREAD_PRIORITY_SCHEDULING   79
#define _SC_THREAD_PRIO_INHERIT          80
#define _SC_THREAD_PRIO_PROTECT          81
#define _SC_THREAD_PROCESS_SHARED        82
#define _SC_ATEXIT_MAX                   87
#define _SC_XOPEN_VERSION                89
#define _SC_XOPEN_UNIX                   91
#define _SC_XOPEN_CRYPT                  92
#define _SC_XOPEN_ENH_I18N               93
#define _SC_XOPEN_SHM                    94
#define _SC_2_CHAR_TERM                  95
#define _SC_2_UPE                        97
#define _SC_XOPEN_LEGACY                 129
#define _SC_XOPEN_REALTIME               130
#define _SC_XOPEN_REALTIME_THREADS       131
#define _SC_ADVISORY_INFO                132
#define _SC_BARRIERS                     133
#define _SC_CLOCK_SELECTION              137
#define _SC_CPUTIME                      138
#define _SC_THREAD_CPUTIME               139
#define _SC_MONOTONIC_CLOCK              149
#define _SC_READER_WRITER_LOCKS          153
#define _SC_SPIN_LOCKS                   154
#define _SC_REGEXP                       155
#define _SC_SHELL                        157
#define _SC_SPAWN                        159
#define _SC_SPORADIC_SERVER              160
#define _SC_THREAD_SPORADIC_SERVER       161
#define _SC_TIMEOUTS                     164
#define _SC_TYPED_MEMORY_OBJECTS         165
#define _SC_2_PBS                        168
#define _SC_2_PBS_ACCOUNTING             169
#define _SC_2_PBS_LOCATE                 170
#define _SC_2_PBS_MESSAGE                171
#define _SC_2_PBS_TRACK                  172
#define _SC_2_PBS_CHECKPOINT             175
#define _SC_V6_ILP32_OFF32               176
#define _SC_V6_ILP32_OFFBIG              177
#define _SC_V6_LP64_OFF64                178
#define _SC_V6_LPBIG_OFFBIG              179
#define _SC_TRACE                        181
#define _SC_TRACE_EVENT_FILTER           182
#define _SC_TRACE_INHERIT                183
#define _SC_TRACE_LOG                    184
#define _SC_IPV6                         235
#define _SC_RAW_SOCKETS                  236
#define _SC_V7_ILP32_OFF32               237
#define _SC_V7_ILP32_OFFBIG              238
#define _SC_V7_LP64_OFF64                239
#define _SC_V7_LPBIG_OFFBIG              240
#define _SC_SS_REPL_MAX                  241
#define _SC_TRACE_EVENT_NAME_MAX         242
#define _SC_TRACE_NAME_MAX               243
#define _SC_TRACE_SYS_MAX                244
#define _SC_TRACE_USER_EVENT_MAX         245
#define _SC_XOPEN_STREAMS                246
#define _SC_THREAD_ROBUST_PRIO_INHERIT   247
#define _SC_THREAD_ROBUST_PRIO_PROTECT   248

/* confstr() names. */
#define _CS_PATH                            0
#define _CS_POSIX_V6_WIDTH_RESTRICTED_ENVS  1
#define _CS_V6_WIDTH_RESTRICTED_ENVS        _CS_POSIX_V6_WIDTH_RESTRICTED_ENVS
#define _CS_POSIX_V5_WIDTH_RESTRICTED_ENVS  4
#define _CS_V5_WIDTH_RESTRICTED_ENVS        _CS_POSIX_V5_WIDTH_RESTRICTED_ENVS
#define _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS  5
#define _CS_V7_WIDTH_RESTRICTED_ENVS        _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS
#define _CS_POSIX_V6_ILP32_OFF32_CFLAGS     1116
#define _CS_POSIX_V6_ILP32_OFF32_LDFLAGS    1117
#define _CS_POSIX_V6_ILP32_OFF32_LIBS       1118
#define _CS_POSIX_V6_ILP32_OFF32_LINTFLAGS  1119
#define _CS_POSIX_V6_ILP32_OFFBIG_CFLAGS    1120
#define _CS_POSIX_V6_ILP32_OFFBIG_LDFLAGS   1121
#define _CS_POSIX_V6_ILP32_OFFBIG_LIBS      1122
#define _CS_POSIX_V6_ILP32_OFFBIG_LINTFLAGS 1123
#define _CS_POSIX_V6_LP64_OFF64_CFLAGS      1124
#define _CS_POSIX_V6_LP64_OFF64_LDFLAGS     1125
#define _CS_POSIX_V6_LP64_OFF64_LIBS        1126
#define _CS_POSIX_V6_LP64_OFF64_LINTFLAGS   1127
#define _CS_POSIX_V6_LPBIG_OFFBIG_CFLAGS    1128
#define _CS_POSIX_V6_LPBIG_OFFBIG_LDFLAGS   1129
#define _CS_POSIX_V6_LPBIG_OFFBIG_LIBS      1130
#define _CS_POSIX_V6_LPBIG_OFFBIG_LINTFLAGS 1131
#define _CS_POSIX_V7_ILP32_OFF32_CFLAGS     1132
#define _CS_POSIX_V7_ILP32_OFF32_LDFLAGS    1133
#define _CS_POSIX_V7_ILP32_OFF32_LIBS       1134
#define _CS_POSIX_V7_ILP32_OFF32_LINTFLAGS  1135
#define _CS_POSIX_V7_ILP32_OFFBIG_CFLAGS    1136
#define _CS_POSIX_V7_ILP32_OFFBIG_LDFLAGS   1137
#define _CS_POSIX_V7_ILP32_OFFBIG_LIBS      1138
#define _CS_POSIX_V7_ILP32_OFFBIG_LINTFLAGS 1139
#define _CS_POSIX_V7_LP64_OFF64_CFLAGS      1140
#define _CS_POSIX_V7_LP64_OFF64_LDFLAGS     1141
#define _CS_POSIX_V7_LP64_OFF64_LIBS        1142
#define _CS_POSIX_V7_LP64_OFF64_LINTFLAGS   1143
#define _CS_POSIX_V7_LPBIG_OFFBIG_CFLAGS    1144
#define _CS_POSIX_V7_LPBIG_OFFBIG_LDFLAGS   1145
#define _CS_POSIX_V7_LPBIG_OFFBIG_LIBS      1146
#define _CS_POSIX_V7_LPBIG_OFFBIG_LINTFLAGS 1147
#define _CS_V6_ENV                          1148
#define _CS_V7_ENV                          1149
/* Copy the string value of configuration variable `name' into buf (at most
 * len bytes, NUL-terminated).  Returns the size the whole value needs,
 * including the NUL, or 0 with errno EINVAL for an unknown name. */
size_t confstr(int name, char* buf, size_t len);

// Entropy
/* flags for getrandom() */
#define GRND_NONBLOCK   0x0001u
#define GRND_RANDOM     0x0002u
#define GRND_INSECURE   0x0004u

ssize_t getrandom(void *buf, size_t buflen, unsigned int flags);
/* Fill buf completely with random bytes or fail; buflen capped at 256.  The
 * POSIX-adopted small-buffer form of the same entropy source. */
int getentropy(void *buf, size_t buflen);

// ELF auxiliary vector
unsigned long getauxval(unsigned long type);

// Generic syscall entry point
long syscall(long number, ...);

/* Prompt on the controlling terminal and read a line with echo off; the
 * result (no newline, at most 128 bytes) is in a static buffer.  Obsolete in
 * POSIX, still how command-line tools ask for a password. */
char *getpass(const char *prompt);

#ifdef __cplusplus
}
#endif

#endif
