/*
 * LikeOS wireless compat layer -- the ELF identification bytes (elf.h),
 * for firmware loaders that tell ELF images from other formats.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_ELF_H
#define WL_ELF_H

#include <wl/compat.h>

#ifndef ELFMAG
#define ELFMAG "\177ELF"
#endif
#ifndef SELFMAG
#define SELFMAG 4
#endif

#endif /* WL_ELF_H */
