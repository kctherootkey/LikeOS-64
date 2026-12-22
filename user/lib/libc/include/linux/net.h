/*
 * <linux/net.h> -- the socketcall() call numbers and the socket states.
 *
 * SYS_SOCKET ... SYS_SENDMMSG number the operations of the multiplexed
 * socketcall() entry point that 32-bit x86 programs use.  They are not
 * system call numbers: LikeOS has no socketcall(), every socket operation
 * is a system call of its own (SYS_socket, SYS_sendmsg ... in
 * <sys/syscall.h>).  The names are kept for code that names them, a
 * system call filter for example.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_NET_H
#define _LIKEOS_UAPI_NET_H

#include <linux/socket.h>

#define NPROTO AF_MAX

#define SYS_SOCKET 1
#define SYS_BIND 2
#define SYS_CONNECT 3
#define SYS_LISTEN 4
#define SYS_ACCEPT 5
#define SYS_GETSOCKNAME 6
#define SYS_GETPEERNAME 7
#define SYS_SOCKETPAIR 8
#define SYS_SEND 9
#define SYS_RECV 10
#define SYS_SENDTO 11
#define SYS_RECVFROM 12
#define SYS_SHUTDOWN 13
#define SYS_SETSOCKOPT 14
#define SYS_GETSOCKOPT 15
#define SYS_SENDMSG 16
#define SYS_RECVMSG 17
#define SYS_ACCEPT4 18
#define SYS_RECVMMSG 19
#define SYS_SENDMMSG 20

typedef enum {
	SS_FREE = 0,
	SS_UNCONNECTED,
	SS_CONNECTING,
	SS_CONNECTED,
	SS_DISCONNECTING
} socket_state;

#define __SO_ACCEPTCON (1 << 16)

#endif /* _LIKEOS_UAPI_NET_H */
