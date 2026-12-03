/* LikeOS wireless compat layer -- the socket trace events used by the
 * kernel-internal sockets (wl/net-sock.h).  There is no tracing here: the
 * calls compile away (see wl/tracepoint.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_TRACE_EVENTS_SOCK_H
#define WL_TRACE_EVENTS_SOCK_H

#include <wl/tracepoint.h>

struct sock;
TRACE_EVENT(sk_data_ready,
	TP_PROTO(const struct sock *sk),
	TP_ARGS(sk), , , );

#endif /* WL_TRACE_EVENTS_SOCK_H */
