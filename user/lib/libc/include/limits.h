/*
 * limits.h - implementation limits for LikeOS
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIMITS_H
#define _LIMITS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Number of bits in a char */
#define CHAR_BIT    8

/* Minimum and maximum values a signed char can hold */
#define SCHAR_MIN   (-128)
#define SCHAR_MAX   127

/* Maximum value an unsigned char can hold */
#define UCHAR_MAX   255

/* Minimum and maximum values a char can hold (signed) */
#define CHAR_MIN    SCHAR_MIN
#define CHAR_MAX    SCHAR_MAX

/* Minimum and maximum values a signed short int can hold */
#define SHRT_MIN    (-32768)
#define SHRT_MAX    32767

/* Maximum value an unsigned short int can hold */
#define USHRT_MAX   65535

/* Minimum and maximum values a signed int can hold */
#define INT_MIN     (-2147483647 - 1)
#define INT_MAX     2147483647

/* Maximum value an unsigned int can hold */
#define UINT_MAX    4294967295U

/* Minimum and maximum values a signed long int can hold */
#define LONG_MIN    (-9223372036854775807L - 1L)
#define LONG_MAX    9223372036854775807L

/* Maximum value an unsigned long int can hold */
#define ULONG_MAX   18446744073709551615UL

/* Minimum and maximum values a signed long long int can hold */
#define LLONG_MIN   (-9223372036854775807LL - 1LL)
#define LLONG_MAX   9223372036854775807LL

/* Maximum value an unsigned long long int can hold */
#define ULLONG_MAX  18446744073709551615ULL

/* Bit-width macros (C23 / gnulib compatibility) */
#define CHAR_WIDTH      8
#define SCHAR_WIDTH     8
#define UCHAR_WIDTH     8
#define SHRT_WIDTH      16
#define USHRT_WIDTH     16
#define INT_WIDTH       32
#define UINT_WIDTH      32
#define LONG_WIDTH      64
#define ULONG_WIDTH     64
#define LLONG_WIDTH     64
#define ULLONG_WIDTH    64

/* Maximum bytes in a multibyte character: four, the most UTF-8 uses.
 * <stdlib.h> repeats this under the same guard. */
#ifndef MB_LEN_MAX
#define MB_LEN_MAX  4
#endif

/* POSIX limits */
#define PATH_MAX    4096
#define NAME_MAX    255
#define LINE_MAX    2048
#define PIPE_BUF    4096
/* Descriptors per process.  This is the KERNEL's limit, TASK_MAX_FDS in
 * kernel/ke/sched.h -- the two must agree, and they did not: the
 * kernel has handed out 1024 for a long time while this said 256, so every
 * program that sized an fd table or a poll array by OPEN_MAX, sysconf() or
 * getdtablesize() believed it could hold a quarter of what it really could.
 * Raising it here costs nothing (nothing in libc is dimensioned by it); the
 * kernel side is a fixed array inside every task_t, which is why that number
 * is the one to check before changing this one. */
#define OPEN_MAX    4096
#define ARG_MAX     131072

/* The smallest stack pthread_attr_setstacksize() accepts. */
#ifndef PTHREAD_STACK_MIN
#define PTHREAD_STACK_MIN 16384
#endif

/* POSIX minimum-value constants.  These are NOT this system's limits -- the
 * real ones are above and larger -- they are the floor POSIX guarantees on
 * every conforming system, and portable code sizes conservative buffers with
 * them (LLVM sizes its command-line splitter by _POSIX_ARG_MAX). */
#define _POSIX_ARG_MAX   4096
#define _POSIX_PATH_MAX  256
#define _POSIX_NAME_MAX  14
#define _POSIX_OPEN_MAX  20
#define _POSIX_PIPE_BUF  512
#define NGROUPS_MAX 32
/* The longest hostname gethostname() can return, not counting the NUL, and
 * the number of symbolic links path resolution will follow before giving up
 * with ELOOP.  Both are asked about through sysconf() as well. */
#define HOST_NAME_MAX 64
#define SYMLOOP_MAX 40
#define IOV_MAX     1024

/* The default nice value: setpriority()/nice() move around it, from
 * -NZERO to NZERO - 1. */
#define NZERO 20

/* Further runtime limits, as sysconf() reports them. */
#define LOGIN_NAME_MAX  256
#define TTY_NAME_MAX    32
#define TZNAME_MAX      15      /* the longest zone abbreviation TZ keeps */
#define DELAYTIMER_MAX  2147483647
#define RTSIG_MAX       32      /* SIGRTMIN .. SIGRTMAX */
#define SIGQUEUE_MAX    32      /* signals queued per thread */
#define TIMER_MAX       32      /* POSIX timers, system-wide */
#ifndef MQ_PRIO_MAX
#define MQ_PRIO_MAX     32768
#endif
#define PTHREAD_DESTRUCTOR_ITERATIONS 4
#define CHARCLASS_NAME_MAX 14
#define COLL_WEIGHTS_MAX 255
#define EXPR_NEST_MAX   32
#define BC_BASE_MAX     99
#define BC_DIM_MAX      2048
#define BC_SCALE_MAX    99
#define BC_STRING_MAX   1000
#ifndef RE_DUP_MAX
#define RE_DUP_MAX      0x7fff  /* as <regex.h> */
#endif
#define _POSIX_TZNAME_MAX 6
#define _POSIX_LOGIN_NAME_MAX 9
#define _POSIX_TTY_NAME_MAX 9
#define _POSIX_PATH_MAX  256
#define _POSIX_NAME_MAX  14

/* Size limits.  <stdint.h> defines SIZE_MAX too; whichever header comes
 * second must not redefine it. */
#ifndef SSIZE_MAX
#define SSIZE_MAX   LONG_MAX
#endif
#ifndef SIZE_MAX
#define SIZE_MAX    ULONG_MAX
#endif

#ifdef __cplusplus
}
#endif

#endif /* _LIMITS_H */
