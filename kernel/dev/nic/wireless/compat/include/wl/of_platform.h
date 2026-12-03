/* LikeOS wireless compat layer -- device-tree platform helpers.  There
 * is no device tree on this platform (see the firmware node stubs in
 * wl/device.h): interrupt lookups fail, nothing is populated, DMA set-up
 * from a node is a no-op.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_OF_PLATFORM_H
#define WL_OF_PLATFORM_H

#include <wl/compat.h>

#define MAX_PHANDLE_ARGS 16
struct of_phandle_args {
	struct device_node *np;
	int args_count;
	u32 args[MAX_PHANDLE_ARGS];
};

static inline int of_irq_parse_one(struct device_node *n, int i,
				   struct of_phandle_args *out)
{
	(void)n;
	(void)i;
	(void)out;
	return -EINVAL;
}
static inline int of_irq_parse_raw(const __be32 *addr,
				   struct of_phandle_args *out)
{
	(void)addr;
	(void)out;
	return -EINVAL;
}
static inline unsigned int irq_create_of_mapping(struct of_phandle_args *a)
{
	(void)a;
	return 0;
}
static inline int of_dma_configure(struct device *dev, struct device_node *np,
				   bool force)
{
	(void)dev;
	(void)np;
	(void)force;
	return 0;
}
static inline int of_platform_populate(struct device_node *n,
				       const struct of_device_id *m,
				       const void *l, struct device *p)
{
	(void)n;
	(void)m;
	(void)l;
	(void)p;
	return -ENODEV;
}
static inline int of_platform_default_populate(struct device_node *n,
					       const void *l, struct device *p)
{
	(void)n;
	(void)l;
	(void)p;
	return -ENODEV;
}
static inline struct platform_device *of_find_device_by_node(struct device_node *n)
{
	(void)n;
	return NULL;
}

#endif /* WL_OF_PLATFORM_H */
