/* LikeOS wireless compat layer -- device tree graphs (of_graph.h): there
 * is no device tree here, every lookup finds nothing.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_OF_GRAPH_H
#define WL_OF_GRAPH_H

#include <wl/compat.h>

#define of_graph_get_endpoint_by_regs(n, port, ep)                       \
	((void)(n), (struct device_node *)NULL)
#define of_graph_get_remote_endpoint(n) ((void)(n), (struct device_node *)NULL)
#define of_graph_get_port_parent(n) ((void)(n), (struct device_node *)NULL)
#define of_graph_get_remote_port_parent(n) ((void)(n), (struct device_node *)NULL)
#define of_graph_get_endpoint_count(n) ((void)(n), 0)

#endif /* WL_OF_GRAPH_H */
