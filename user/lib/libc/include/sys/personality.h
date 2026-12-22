/*
 * <sys/personality.h> -- the process execution domain.
 *
 * This system has one: the native one, PER_LINUX (0), with no personality
 * flags.  personality(0xffffffff) reports it, personality(PER_LINUX) sets it
 * (and returns the previous value, also PER_LINUX); any other persona or flag
 * fails with EINVAL.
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

#define PER_LINUX   0x0000
#define PER_LINUX32 0x0008
#define PER_MASK    0x00ff

int personality(unsigned long persona);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_PERSONALITY_H */
