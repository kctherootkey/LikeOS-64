/*
 * <linux/socket.h> -- the kernel interface's socket address storage.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_SOCKET_H
#define _LIKEOS_UAPI_SOCKET_H

#include <sys/socket.h>

#define _K_SS_MAXSIZE 128

#ifndef __kernel_sa_family_t_defined
#define __kernel_sa_family_t_defined
typedef unsigned short __kernel_sa_family_t;
#endif

struct __kernel_sockaddr_storage {
	union {
		struct {
			__kernel_sa_family_t ss_family;
			char __data[_K_SS_MAXSIZE - sizeof(unsigned short)];
		};
		void *__align;
	};
};

#define SOCK_SNDBUF_LOCK 1
#define SOCK_RCVBUF_LOCK 2
#define SOCK_BUF_LOCK_MASK (SOCK_SNDBUF_LOCK | SOCK_RCVBUF_LOCK)
#define SOCK_TXREHASH_DEFAULT 255
#define SOCK_TXREHASH_DISABLED 0
#define SOCK_TXREHASH_ENABLED 1

#endif /* _LIKEOS_UAPI_SOCKET_H */
