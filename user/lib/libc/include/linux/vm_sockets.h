/*
 * <linux/vm_sockets.h> -- the virtual-machine socket address family.
 *
 * AF_VSOCK is not implemented here: socket(2) refuses it with EAFNOSUPPORT.
 * The address layout and the well-known context IDs are defined for
 * software that uses the family where it exists.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_VM_SOCKETS_H
#define _LINUX_VM_SOCKETS_H

#include <sys/socket.h>

#define VMADDR_CID_ANY        0xFFFFFFFFU
#define VMADDR_CID_HYPERVISOR 0
#define VMADDR_CID_LOCAL      1
#define VMADDR_CID_HOST       2
#define VMADDR_PORT_ANY       0xFFFFFFFFU

#define VMADDR_FLAG_TO_HOST   0x01

struct sockaddr_vm {
	unsigned short svm_family;   /* AF_VSOCK */
	unsigned short svm_reserved1;
	unsigned int svm_port;
	unsigned int svm_cid;
	unsigned char svm_zero[4];   /* sizeof(struct sockaddr) in all */
};

#endif /* _LINUX_VM_SOCKETS_H */
