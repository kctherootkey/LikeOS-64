/*
 * The vDSO and its vvar page: built into the kernel (vdso_blob.S), mapped
 * into every process by the ELF loader.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_KE_VDSO_H
#define _KERNEL_KE_VDSO_H

#include <kernel/uapi/types.h>
#include <kernel/ke/vdso_data.h>

struct task;

/* Copy the image out of the kernel and set up the vvar page.  Once, at
 * boot, before the first process. */
void vdso_init(void);
/* True once vdso_init() has succeeded: the loader announces the image
 * (AT_SYSINFO_EHDR) only then. */
bool vdso_available(void);
/* Record the vvar page, at `va', and the image, which follows it, in `t's
 * address space (demand mapped, never writable).  0 or -1. */
int vdso_map(struct task *t, uint64_t va);
/* Publish the clock's parameters (the caller serialises; see
 * kernel/ke/timer.c).  Before vdso_init() it does nothing. */
void vdso_publish_time(const struct vdso_time *t);
/* Program IA32_TSC_AUX with this processor's number, where the processor
 * has the instructions that read it.  On every processor, as it comes
 * up. */
void vdso_cpu_init(uint32_t cpu_id);
/* The name /proc/<pid>/maps gives a record that is one of the vDSO's
 * ("[vvar]", "[vdso]"), or NULL: by its device object and its offset. */
const char *vdso_region_name(const void *dev_obj, uint64_t offset);

#endif /* _KERNEL_KE_VDSO_H */
