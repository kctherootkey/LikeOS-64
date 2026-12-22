/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _TERMIOS_H
#define _TERMIOS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

typedef unsigned int tcflag_t;
typedef unsigned char cc_t;
typedef unsigned int speed_t;

#define NCCS 16

// Input flags
#define ICRNL   0x0001
#define INLCR   0x0002
#define IGNCR   0x0004
#define IXON    0x0008
#define IXOFF   0x0010
#define IXANY   0x0020
#define ISTRIP  0x0040
#define INPCK   0x0080
#define IGNBRK  0x0100
#define BRKINT  0x0200
#define IMAXBEL 0x0400
#define IUTF8   0x0800
#define PARMRK  0x1000
#define IUCLC   0x2000
#define IGNPAR  0x4000 /* ignore chars with parity errors */

// Output flags
#define OPOST   0x0001
#define ONLCR   0x0002
#define OCRNL   0x0004
#define ONOCR   0x0008
#define ONLRET  0x0010
#define OLCUC   0x0020
#define OFILL   0x0040
#define OFDEL   0x0080

/* Output delays.  Each *DLY name is a MASK selecting a field, and the values
 * that go in that field are the numbered names beside it -- so a test is
 * written `(c_oflag & TABDLY) == TAB3`, never `c_oflag & TAB3`.
 *
 * The values were missing entirely: only the masks were defined, which is
 * enough to compile a test and not enough to write one.  xterm asks for TAB3
 * (tabs expanded to spaces by the driver) when setting up a pty.
 *
 * OLCUC moved to 0x0020 above, because it had been given the same bit as
 * NLDLY.  Nothing in the tree read it -- the one user is a table in the SSH
 * port that only checks whether the name is defined -- so the collision had
 * gone unnoticed, but it made the two settings impossible to tell apart.
 *
 * The driver does not implement the delays themselves: it acts on OPOST and
 * ONLCR and ignores the rest, which is normal (they date from mechanical
 * terminals that needed time to move the carriage).  They round-trip through
 * tcgetattr/tcsetattr faithfully, which is what programs actually depend on. */
#define NLDLY   0x0100
#define NL0     0x0000
#define NL1     0x0100

#define CRDLY   0x0600
#define CR0     0x0000
#define CR1     0x0200
#define CR2     0x0400
#define CR3     0x0600

#define TABDLY  0x1800
#define TAB0    0x0000
#define TAB1    0x0800
#define TAB2    0x1000
#define TAB3    0x1800
#define XTABS   TAB3    /* the BSD name for TAB3 */

#define BSDLY   0x2000
#define BS0     0x0000
#define BS1     0x2000

#define VTDLY   0x4000
#define VT0     0x0000
#define VT1     0x4000

#define FFDLY   0x8000
#define FF0     0x0000
#define FF1     0x8000

// Local flags
#define ISIG    0x0001
#define ICANON  0x0002
#define ECHO    0x0004
#define TOSTOP  0x0008
#define IEXTEN  0x0010
#define ECHOE   0x0020
#define ECHOK   0x0040
#define ECHONL  0x0080
#define NOFLSH  0x0100
#define ECHOCTL 0x0200
#define ECHOKE  0x0400

// Control flags
#define CSIZE   0x0030
#define CS5     0x0000
#define CS6     0x0010
#define CS7     0x0020
#define CS8     0x0030
#define CSTOPB  0x0040
#define CREAD   0x0080
#define PARENB  0x0100
#define PARODD  0x0200
#define HUPCL   0x0400
#define CLOCAL  0x0800
// Mark/space parity and RTS/CTS hardware flow control (serial lines; the
// console ignores them).
#define CMSPAR  0x40000000
#define CRTSCTS 0x80000000

// Control character indices
#define VINTR   0
#define VQUIT   1
#define VERASE  2
#define VKILL   3
#define VEOF    4
#define VSTART  5
#define VSTOP   6
#define VSUSP   7
#define VMIN    8
#define VTIME   9
/* POSIX/conventional control characters the line discipline does not act on
 * yet; programs (readline, etc.) still save/restore these slots.  All fit
 * within NCCS (16), so the kernel/libc termios ABI is unchanged. */
#define VEOL      10
#define VREPRINT  11
#define VDISCARD  12
#define VWERASE   13
#define VLNEXT    14
#define VEOL2     15

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_cc[NCCS];
};

/* Guarded because <sys/ioctl.h> carries the same definition: TIOCGWINSZ is
 * that header's ioctl, and the conventional Unix arrangement is that
 * including it alone suffices to use the ioctl -- SQLite's shell was the
 * first program to include only it and fail on the struct. */
#ifndef __likeos_winsize_defined
#define __likeos_winsize_defined
struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};
#endif

int tcgetattr(int fd, struct termios* termios_p);
speed_t cfgetispeed(const struct termios *t);
speed_t cfgetospeed(const struct termios *t);
int cfsetispeed(struct termios *t, speed_t s);
int cfsetospeed(struct termios *t, speed_t s);
/* Both speeds at once. */
int cfsetspeed(struct termios *t, speed_t s);
int tcsetattr(int fd, int optional_actions, const struct termios* termios_p);
void cfmakeraw(struct termios* termios_p);

/*
 * Baud-rate constants (c_cflag / cfsetspeed).  Standard encoding: the low
 * rates are small integers, the extended rates carry the CBAUDEX bit.  These
 * are the tokens terminal software (ssh, stty, getty) expects to exist even
 * when the underlying line is a pty with no real bit rate.
 */
#define B0        0000000
#define B50       0000001
#define B75       0000002
#define B110      0000003
#define B134      0000004
#define B150      0000005
#define B200      0000006
#define B300      0000007
#define B600      0000010
#define B1200     0000011
#define B1800     0000012
#define B2400     0000013
#define B4800     0000014
#define B9600     0000015
#define B19200    0000016
#define B38400    0000017
#define CBAUD     0010017
#define CBAUDEX   0010000
#define B57600    0010001
#define B115200   0010002
#define B230400   0010003
#define B460800   0010004
#define B500000   0010005
#define B576000   0010006
#define B921600   0010007
#define B1000000  0010010
#define B1152000  0010011
#define B1500000  0010012
#define B2000000  0010013
#define B2500000  0010014
#define B3000000  0010015
#define B3500000  0010016
#define B4000000  0010017

// tcsetattr actions
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

/* "Disabled" sentinel for c_cc[] entries (POSIX). */
#ifndef _POSIX_VDISABLE
#define _POSIX_VDISABLE '\377'
#endif

// tcflush queue selectors
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

// tcflow actions
#define TCOOFF    0
#define TCOON     1
#define TCIOFF    2
#define TCION     3

int tcflush(int fd, int queue_selector);
int tcdrain(int fd);
int tcflow(int fd, int action);
int tcsendbreak(int fd, int duration);
pid_t tcgetsid(int fd);

#ifdef __cplusplus
}
#endif

#endif
