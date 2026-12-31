/*
 * <sys/personality.h> -- the process execution domain.
 *
 * personality(0xffffffff) reports the persona of the calling process, any
 * other value sets it; both return the previous one.  A persona is a
 * personality type in the low byte and flags above it.  Children inherit it
 * and exec keeps it, except that the flags in PER_CLEAR_ON_SETID are dropped
 * when a program gains privileges.
 *
 * ADDR_NO_RANDOMIZE is the flag to know: the programs executed with it get
 * the same addresses every time.
 *
 * On a kernel without the call only the native persona PER_LINUX (0) exists;
 * setting another one fails with EINVAL.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_PERSONALITY_H
#define _SYS_PERSONALITY_H

#ifdef __cplusplus
extern "C" {
#endif

/* Flags a persona may carry. */
#define UNAME26            0x0020000
#define ADDR_NO_RANDOMIZE  0x0040000
#define FDPIC_FUNCPTRS     0x0080000
#define MMAP_PAGE_ZERO     0x0100000
#define ADDR_COMPAT_LAYOUT 0x0200000
#define READ_IMPLIES_EXEC  0x0400000
#define ADDR_LIMIT_32BIT   0x0800000
#define SHORT_INODE        0x1000000
#define WHOLE_SECONDS      0x2000000
#define STICKY_TIMEOUTS    0x4000000
#define ADDR_LIMIT_3GB     0x8000000

/* The flags a set-ID program does not take over from its caller. */
#define PER_CLEAR_ON_SETID                                                     \
	(READ_IMPLIES_EXEC | ADDR_NO_RANDOMIZE | ADDR_COMPAT_LAYOUT |          \
	 MMAP_PAGE_ZERO)

/* Personality types. */
#define PER_LINUX       0x0000
#define PER_LINUX_32BIT (0x0000 | ADDR_LIMIT_32BIT)
#define PER_LINUX_FDPIC (0x0000 | FDPIC_FUNCPTRS)
#define PER_SVR4        (0x0001 | STICKY_TIMEOUTS | MMAP_PAGE_ZERO)
#define PER_SVR3        (0x0002 | STICKY_TIMEOUTS | SHORT_INODE)
#define PER_SCOSVR3     (0x0003 | STICKY_TIMEOUTS | WHOLE_SECONDS | SHORT_INODE)
#define PER_OSR5        (0x0003 | STICKY_TIMEOUTS | WHOLE_SECONDS)
#define PER_WYSEV386    (0x0004 | STICKY_TIMEOUTS | SHORT_INODE)
#define PER_ISCR4       (0x0005 | STICKY_TIMEOUTS)
#define PER_BSD         0x0006
#define PER_SUNOS       (0x0006 | STICKY_TIMEOUTS)
#define PER_XENIX       (0x0007 | STICKY_TIMEOUTS | SHORT_INODE)
#define PER_LINUX32     0x0008
#define PER_LINUX32_3GB (0x0008 | ADDR_LIMIT_3GB)
#define PER_IRIX32      (0x0009 | STICKY_TIMEOUTS)
#define PER_IRIXN32     (0x000a | STICKY_TIMEOUTS)
#define PER_IRIX64      (0x000b | STICKY_TIMEOUTS)
#define PER_RISCOS      0x000c
#define PER_SOLARIS     (0x000d | STICKY_TIMEOUTS)
#define PER_UW7         (0x000e | STICKY_TIMEOUTS | MMAP_PAGE_ZERO)
#define PER_OSF4        0x000f
#define PER_HPUX        0x0010
#define PER_MASK        0x00ff

int personality(unsigned long persona);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_PERSONALITY_H */
