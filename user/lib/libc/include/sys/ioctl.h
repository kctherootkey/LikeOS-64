/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

// ioctl request codes (the conventional numbers)
#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
/* Line control: send a break, start/stop output, flush queues.  The
 * terminals here do not implement them (ioctl() fails with ENOTTY); the
 * <termios.h> functions tcsendbreak(), tcflow() and tcflush() are the way
 * to ask. */
#define TCGETA     0x5405
#define TCSETA     0x5406
#define TCSETAW    0x5407
#define TCSETAF    0x5408
#define TCSBRK     0x5409
#define TCXONC     0x540A
#define TCFLSH     0x540B
#define TCSBRKP    0x5425
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414

/* The struct those two ioctls take.  Defined HERE as well as in <termios.h>
 * (one guard shared between the two) because the conventional arrangement is
 * that <sys/ioctl.h> alone suffices to call the window-size ioctls -- and
 * programs rely on it: SQLite's shell includes nothing else for its
 * screen-width probe. */
#ifndef __likeos_winsize_defined
#define __likeos_winsize_defined
struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};
#endif
#define TIOCGPTN   0x80045430
/* LikeOS-private: arm the shell's console prompt guard.  Deliberately
 * outside the conventional 0x54xx tty range — it previously sat on
 * 0x5420, which is TIOCPKT (pty packet mode), so any program enabling
 * packet mode on a pty master silently landed in the guard path. */
#define TIOCSGUARD 0x4C4B0001
#define TIOCLINUX  0x541C
#define FIONREAD   0x541B
/* Socket queues: bytes readable (= FIONREAD), sent and not acknowledged,
 * not yet sent; and whether the next byte read is the urgent one. */
#define SIOCINQ     FIONREAD
#define SIOCOUTQ    0x5411
#define SIOCOUTQNSD 0x894B
#define SIOCATMARK  0x8905
/* The same two queue questions under their terminal-ioctl names (the
 * established aliases: the requests share their numbers). */
#define TIOCINQ     FIONREAD
#define TIOCOUTQ    SIOCOUTQ
#define FIONBIO    0x5421
#define FIOCLEX    0x5451
#define FIONCLEX   0x5450
#define FIOASYNC   0x5452
#define TIOCNOTTY  0x5422
#define TIOCSTI    0x5412
#define TIOCEXCL   0x540C
#define TIOCNXCL   0x540D
#define TIOCGETD   0x5424
#define TIOCSETD   0x5423
#define TIOCMGET   0x5415
#define TIOCMSET   0x5418
#define TIOCMBIC   0x5417
#define TIOCMBIS   0x5416

// Network interface ioctls (the conventional numbers)
#define SIOCGIFCONF     0x8912
#define SIOCGIFFLAGS    0x8913
#define SIOCSIFFLAGS    0x8914
#define SIOCGIFADDR     0x8915
#define SIOCSIFADDR     0x8916
#define SIOCGIFDSTADDR  0x8917
#define SIOCSIFDSTADDR  0x8918
#define SIOCGIFBRDADDR  0x8919
#define SIOCSIFBRDADDR  0x891A
#define SIOCGIFNETMASK  0x891B
#define SIOCSIFNETMASK  0x891C
#define SIOCGIFMETRIC   0x891D
#define SIOCSIFMETRIC   0x891E
#define SIOCGIFMTU      0x8921
#define SIOCSIFMTU      0x8922
#define SIOCSIFHWADDR   0x8924
#define SIOCGIFHWADDR   0x8927
#define SIOCGIFINDEX    0x8933
#define SIOCGIFNAME     0x8910
#define SIOCGIFCOUNT    0x8938
#define SIOCGIFTXQLEN   0x8942
#define SIOCSIFTXQLEN   0x8943

// ARP ioctls
#define SIOCGARP        0x8954
#define SIOCSARP        0x8955
#define SIOCDARP        0x8953

// Routing ioctls
#define SIOCADDRT       0x890B
#define SIOCDELRT       0x890C
#define SIOCRTMSG       0x890D

/* The request ranges reserved for socket families and for devices.  Their
 * meaning belongs to the protocol or driver; programs derive their own
 * request numbers from these bases (the MCTP tag requests are
 * SIOCPROTOPRIVATE + 0 and + 1). */
#define SIOCPROTOPRIVATE 0x89E0
#define SIOCDEVPRIVATE   0x89F0

/* Variadic, as POSIX specifies and as every other C library declares it.
 *
 * The third argument is whatever the particular request wants -- a pointer to
 * a struct for TIOCGWINSZ, a plain int for TIOCSCTTY, nothing at all for
 * TIOCNOTTY -- and there is no one type that covers them.  Declared as void*
 * it appeared to work, because C converts an integer constant 0 to a null
 * pointer and warns about the rest; in C++ there is no such conversion and
 * `ioctl(fd, TIOCSCTTY, fd)' simply does not compile. */
int ioctl(int fd, unsigned long request, ...);

/* The conventional ioctl request encoding, _IO/_IOR/_IOW/_IOWR: see
 * <asm/ioctl.h>. */
#include <asm/ioctl.h>

#ifdef __cplusplus
}
#endif

#endif
