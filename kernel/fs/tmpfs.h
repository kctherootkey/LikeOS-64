// LikeOS -- tmpfs: a filesystem kept entirely in RAM.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_TMPFS_H
#define LIKEOS_TMPFS_H

/* Register the "tmpfs" filesystem type with the mount table.  Called once
 * at boot, after vfs_init().  mount(2) makes the instances; anything created
 * in one lives in memory and is gone at the next boot. */
void tmpfs_init(void);

/* The filesystem type mount(2) instantiates for "tmpfs". */
#include <kernel/fs/vfs.h>
extern const vfs_fstype_t tmpfs_fstype;

#endif /* LIKEOS_TMPFS_H */
