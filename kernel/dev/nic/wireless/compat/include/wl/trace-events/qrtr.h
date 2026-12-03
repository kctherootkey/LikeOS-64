/* LikeOS wireless compat layer -- the QRTR name service trace events.
 * There is no tracing here: the calls compile away (see wl/tracepoint.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_TRACE_EVENTS_QRTR_H
#define WL_TRACE_EVENTS_QRTR_H

#include <wl/tracepoint.h>

TRACE_EVENT(qrtr_ns_service_announce_new,
	TP_PROTO(unsigned int service, unsigned int instance,
		 unsigned int node, unsigned int port),
	TP_ARGS(service, instance, node, port), , , );
TRACE_EVENT(qrtr_ns_service_announce_del,
	TP_PROTO(unsigned int service, unsigned int instance,
		 unsigned int node, unsigned int port),
	TP_ARGS(service, instance, node, port), , , );
TRACE_EVENT(qrtr_ns_server_add,
	TP_PROTO(unsigned int service, unsigned int instance,
		 unsigned int node, unsigned int port),
	TP_ARGS(service, instance, node, port), , , );
TRACE_EVENT(qrtr_ns_message,
	TP_PROTO(const char * const ctrl_pkt_str, __u32 sq_node, __u32 sq_port),
	TP_ARGS(ctrl_pkt_str, sq_node, sq_port), , , );

#endif /* WL_TRACE_EVENTS_QRTR_H */
