/*
 * <linux/kdev_t.h> -- MAJOR(), MINOR() and MKDEV() for device numbers.
 *
 * They take and give the dev_t of stat()'s st_dev and st_rdev, the same
 * encoding as major(), minor() and makedev() of <sys/sysmacros.h>, so a
 * major or minor number of any size comes out whole.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_KDEV_T_H
#define _LINUX_KDEV_T_H

#include <sys/sysmacros.h>

#define MAJOR(dev)        gnu_dev_major(dev)
#define MINOR(dev)        gnu_dev_minor(dev)
#define MKDEV(ma, mi)     gnu_dev_makedev((ma), (mi))

#endif /* _LINUX_KDEV_T_H */
