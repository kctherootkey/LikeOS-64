/*
 * <asm/ioctl.h> -- the ioctl request encoding: _IO, _IOR, _IOW, _IOWR and
 * the fields they pack.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _ASM_IOCTL_H
#define _ASM_IOCTL_H

/* The conventional ioctl request encoding: direction, size and type packed
 * into the request number.  This system's own requests (TIOC*) predate these
 * macros and keep their historical values; the macros exist for PORTED code
 * that mints its own request numbers with _IO/_IOR/_IOW/_IOWR (Mesa's
 * bundled sync-fence and DRM headers do, even in a build where no such
 * device exists -- the headers must still parse).  The encoding matches the
 * one every conventional Unix uses, so numbers computed here agree with the
 * values ported code was compiled against elsewhere. */
#define _IOC_NRBITS   8
#define _IOC_TYPEBITS 8
#define _IOC_SIZEBITS 14
#define _IOC_DIRBITS  2

#define _IOC_NRSHIFT   0
#define _IOC_TYPESHIFT (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT  (_IOC_SIZESHIFT + _IOC_SIZEBITS)

#define _IOC_NONE  0U
#define _IOC_WRITE 1U
#define _IOC_READ  2U

#define _IOC(dir, type, nr, size)                                      \
	(((dir) << _IOC_DIRSHIFT) | ((type) << _IOC_TYPESHIFT) |       \
	 ((nr) << _IOC_NRSHIFT) | ((size) << _IOC_SIZESHIFT))

#define _IO(type, nr)         _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, argt)  _IOC(_IOC_READ, (type), (nr), sizeof(argt))
#define _IOW(type, nr, argt)  _IOC(_IOC_WRITE, (type), (nr), sizeof(argt))
#define _IOWR(type, nr, argt) \
	_IOC(_IOC_READ | _IOC_WRITE, (type), (nr), sizeof(argt))

#define _IOC_DIR(nr)  (((nr) >> _IOC_DIRSHIFT) & ((1 << _IOC_DIRBITS) - 1))
#define _IOC_TYPE(nr) (((nr) >> _IOC_TYPESHIFT) & ((1 << _IOC_TYPEBITS) - 1))
#define _IOC_NR(nr)   (((nr) >> _IOC_NRSHIFT) & ((1 << _IOC_NRBITS) - 1))
#define _IOC_SIZE(nr) (((nr) >> _IOC_SIZESHIFT) & ((1 << _IOC_SIZEBITS) - 1))

#endif /* _ASM_IOCTL_H */
