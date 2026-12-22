// LikeOS TTY/PTY subsystem
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_TTY_H_
#define _KERNEL_TTY_H_

#include <kernel/uapi/types.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/waitq.h> /* struct wait_queue_head, for the poll queue */

// Termios-like types
typedef unsigned int tcflag_t;
typedef unsigned char cc_t;
typedef unsigned int speed_t;

#define NCCS 16

// Input flags
#define ICRNL 0x0001
#define INLCR 0x0002
#define IGNCR 0x0004

// Output flags (must match userland libc <termios.h>)
#define OPOST 0x0001
#define ONLCR 0x0002

// Local flags
#define ISIG 0x0001
#define ICANON 0x0002
#define ECHO 0x0004
#define TOSTOP 0x0008

// Control character indices
#define VINTR 0
#define VQUIT 1
#define VERASE 2
#define VKILL 3
#define VEOF 4
#define VSTART 5
#define VSTOP 6
#define VSUSP 7
#define VMIN 8
#define VTIME 9

// ioctl request codes (the conventional numbers)
#define TCGETS 0x5401
#define TCSETS 0x5402
#define TCSETSW 0x5403
#define TCSETSF 0x5404
#define TCSBRK 0x5409
#define TCFLSH 0x540B
#define TIOCSCTTY 0x540E
#define TIOCGPGRP 0x540F
#define TIOCSPGRP 0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TCSBRKP 0x5425
#define TIOCGPTN 0x80045430
/* TCFLSH arguments. */
#define TCIFLUSH 0
#define TCOFLUSH 1
#define TCIOFLUSH 2
/* LikeOS-private: arm the shell's console prompt guard.  Deliberately
 * outside the conventional 0x54xx tty range — it previously sat on
 * 0x5420, which is TIOCPKT (pty packet mode), so any program enabling
 * packet mode on a pty master silently landed in the guard path. */
#define TIOCSGUARD 0x4C4B0001

struct winsize {
	uint16_t ws_row;
	uint16_t ws_col;
	uint16_t ws_xpixel;
	uint16_t ws_ypixel;
};

typedef struct termios_k {
	tcflag_t c_iflag;
	tcflag_t c_oflag;
	tcflag_t c_cflag;
	tcflag_t c_lflag;
	cc_t c_cc[NCCS];
} termios_k_t;

typedef struct tty {
	int id;
	int is_pty;
	int is_master;
	int fg_pgid;
	/* Session that owns this terminal, or 0 if none does.  A terminal may be
	 * the controlling terminal of exactly one session, which is what stops a
	 * second session from stealing it by opening the device. */
	int sid;
	termios_k_t term;
	struct winsize winsz;

	char canon_buf[256];
	uint16_t canon_len;
	char read_buf[1024];
	uint16_t read_head;
	uint16_t read_tail;
	uint16_t read_count;
	uint8_t eof_pending;

	// Mouse tracking state (DEC private modes)
	uint8_t mouse_tracking; // mode 1000: normal tracking
	uint8_t mouse_btn_event; // mode 1002: button-event tracking
	uint8_t mouse_sgr_mode; // mode 1006: SGR extended coordinates
	uint8_t mouse_last_buttons; // last button state for release detection

	task_t *read_waiters;

	void (*output)(struct tty *tty, char c);
	void *priv; // pty linkage
	/* Who is polling this terminal.  A readiness change wakes only these
	 * tasks -- see <kernel/ke/waitq.h>. */
	struct wait_queue_head poll_wq;
} tty_t;

void tty_init(void);
tty_t *tty_get_console(void);
/* The console's logged-in user (real uid of its live session leader); 0
 * when there is none.  See tty.c. */
int tty_console_uid(uint32_t *uid);
/* The same login's login session id (task_t::login_session) as well, from
 * one lookup; 0 when the leader is no recorded login. */
int tty_console_session(uint32_t *uid, uint32_t *session);
/* /sys/kernel/console_user.  After sysfs_init(). */
void tty_sysfs_init(void);
void tty_console_resize(void); // after a runtime resolution change
tty_t *tty_get_active(void); // active PTY slave (keyboard focus), or console
void tty_reset_termios(tty_t *tty);

// Input from keyboard/pty master
void tty_input_char(tty_t *tty, char c, int ctrl);
void tty_input_char_raw(tty_t *tty, char c);

// Mouse event reporting (called from mouse IRQ handler)
void tty_mouse_report(int pixel_x, int pixel_y, uint8_t buttons,
		      uint8_t prev_buttons);
void tty_mouse_report_scroll(int pixel_x, int pixel_y, int scroll_delta);

// Read/write for tty endpoints
long tty_read(tty_t *tty, void *buf, long count, int nonblock);
long tty_write(tty_t *tty, const void *buf, long count);
// Formatted write to tty, or kprintf if tty is NULL
void tty_printf(tty_t *tty, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
int tty_ioctl(tty_t *tty, unsigned long req, void *argp, task_t *cur);
/* The same, for a request made through an open file of the terminal:
 * `kd_token' is that file's console token (keyboard_console_file_token()),
 * which the console's KD* requests record (0: no file). */
int tty_ioctl_file(tty_t *tty, unsigned long req, void *argp, task_t *cur,
		   uint64_t kd_token);

// PTY helpers
int tty_pty_allocate(int *out_id);
tty_t *tty_get_pty_slave(int id);
int tty_pty_slave_open(int id);
void tty_pty_slave_set_vf(int id, void *vf); // diagnostic (pty dump)
void tty_dump_ptys(tty_t *out); // Ctrl+N diagnostic dump
int tty_pty_is_allocated(int id);
/* Owning uid of pty slave `id' (the user that opened its master), or 0. */
uint32_t tty_pty_owner_uid(int id);
long tty_pty_master_read(int id, void *buf, long count, int nonblock);
long tty_pty_master_write(int id, const void *buf, long count,
			  int nonblock);
int tty_pty_master_close(int id);
int tty_pty_master_poll(int id, int events);
/* The master end's poll wait queue, for poll()/select() to register on.
 * NULL when `id' names no allocated pty. */
struct wait_queue_head *tty_pty_master_pollq(int id);
int tty_pty_slave_close(int id);

#endif
