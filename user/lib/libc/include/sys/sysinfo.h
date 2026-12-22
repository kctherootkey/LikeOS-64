/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_SYSINFO_H
#define _SYS_SYSINFO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* loads[] are fixed point: divide by 1 << SI_LOAD_SHIFT. */
#define SI_LOAD_SHIFT 16

struct sysinfo {
    long     uptime;          /* Seconds since boot */
    unsigned long loads[3];   /* 1, 5, 15 minute load averages (fixed-point << 16) */
    unsigned long totalram;   /* Total usable main memory in bytes */
    unsigned long freeram;    /* Available memory in bytes */
    unsigned long sharedram;  /* Shared memory */
    unsigned long bufferram;  /* Memory used by buffers */
    unsigned long totalswap;  /* Total swap space (0) */
    unsigned long freeswap;   /* Free swap space (0) */
    unsigned short procs;     /* Number of current processes */
    unsigned long totalhigh;  /* Total high memory (0) */
    unsigned long freehigh;   /* Free high memory (0) */
    unsigned int  mem_unit;   /* Memory unit size in bytes */
    unsigned long cached;     /* Cache memory */
    unsigned long available;  /* Estimated available memory */
};

int sysinfo(struct sysinfo *info);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_SYSINFO_H */
