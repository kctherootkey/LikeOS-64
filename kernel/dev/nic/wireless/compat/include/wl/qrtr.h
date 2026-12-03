/*
 * LikeOS wireless API header -- the Qualcomm IPC router (QRTR) addresses,
 * packet types and control packet (reproduced so that the router, its
 * name service and the QMI helpers compile unchanged).
 *
 * The family number exists only inside the kernel: the router is reached
 * through the kernel-internal sockets of wl/net-sock.h (sock_create_kern),
 * never through the socket system calls.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_QRTR_H
#define WL_QRTR_H

#include <wl/types.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#ifndef PF_QIPCRTR
#define PF_QIPCRTR AF_QIPCRTR
#endif

#define QRTR_NODE_BCAST	0xffffffffu
#define QRTR_PORT_CTRL	0xfffffffeu

#ifndef WL_KERNEL_SA_FAMILY_T
#define WL_KERNEL_SA_FAMILY_T
typedef sa_family_t __kernel_sa_family_t;
#endif

struct sockaddr_qrtr {
	__kernel_sa_family_t sq_family;
	__u32 sq_node;
	__u32 sq_port;
};

enum qrtr_pkt_type {
	QRTR_TYPE_DATA		= 1,
	QRTR_TYPE_HELLO		= 2,
	QRTR_TYPE_BYE		= 3,
	QRTR_TYPE_NEW_SERVER	= 4,
	QRTR_TYPE_DEL_SERVER	= 5,
	QRTR_TYPE_DEL_CLIENT	= 6,
	QRTR_TYPE_RESUME_TX	= 7,
	QRTR_TYPE_EXIT          = 8,
	QRTR_TYPE_PING          = 9,
	QRTR_TYPE_NEW_LOOKUP	= 10,
	QRTR_TYPE_DEL_LOOKUP	= 11,
};

struct qrtr_ctrl_pkt {
	__le32 cmd;

	union {
		struct {
			__le32 service;
			__le32 instance;
			__le32 node;
			__le32 port;
		} server;

		struct {
			__le32 node;
			__le32 port;
		} client;
	};
} __packed;

#endif /* WL_QRTR_H */
