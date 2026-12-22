/*
 * <asm-generic/ioctls.h> -- the terminal request numbers: everything
 * <sys/ioctl.h> has, plus the serial-line requests (break on/off, the
 * termios2 calls with arbitrary bit rates, serial port settings and line
 * counters) and the modem line bits TIOCMGET/TIOCMSET/TIOCMBIS/TIOCMBIC
 * work with.
 *
 * LikeOS has no serial ports a program could open, so the serial requests
 * are only names here; the numbers are fixed by the established interface
 * and must never change.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_ASM_GENERIC_IOCTLS_H
#define _LIKEOS_ASM_GENERIC_IOCTLS_H

#include <asm/ioctl.h>
#include <sys/ioctl.h>

#ifndef TIOCGSERIAL
#define TIOCGSERIAL 0x541E
#define TIOCSSERIAL 0x541F
#endif
#ifndef TIOCSBRK
#define TIOCSBRK 0x5427
#define TIOCCBRK 0x5428
#endif
/* struct termios2 is the caller's (it conflicts with <termios.h>). */
#ifndef TCGETS2
#define TCGETS2 _IOR('T', 0x2A, struct termios2)
#define TCSETS2 _IOW('T', 0x2B, struct termios2)
#define TCSETSW2 _IOW('T', 0x2C, struct termios2)
#define TCSETSF2 _IOW('T', 0x2D, struct termios2)
#endif
#ifndef TIOCSERGETLSR
#define TIOCSERGETLSR 0x5459
#define TIOCSER_TEMT 0x01
#endif
#ifndef TIOCMIWAIT
#define TIOCMIWAIT 0x545C
#define TIOCGICOUNT 0x545D
#endif

/* Modem lines (TIOCMGET and friends). */
#ifndef TIOCM_LE
#define TIOCM_LE 0x001
#define TIOCM_DTR 0x002
#define TIOCM_RTS 0x004
#define TIOCM_ST 0x008
#define TIOCM_SR 0x010
#define TIOCM_CTS 0x020
#define TIOCM_CAR 0x040
#define TIOCM_RNG 0x080
#define TIOCM_DSR 0x100
#define TIOCM_CD TIOCM_CAR
#define TIOCM_RI TIOCM_RNG
#define TIOCM_OUT1 0x2000
#define TIOCM_OUT2 0x4000
#define TIOCM_LOOP 0x8000
#endif

#endif /* _LIKEOS_ASM_GENERIC_IOCTLS_H */
