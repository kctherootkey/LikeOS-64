/* LikeOS wireless compat layer -- the common clock interface.  There is
 * no clock framework here: no device has a clock to look up (only on-chip
 * variants of some drivers do, and those are not built), so every lookup
 * fails cleanly with NULL and a NULL clock is accepted everywhere, as the
 * conventional "optional clock" convention allows.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_CLK_H
#define WL_CLK_H

#include <wl/compat.h>

struct clk;

static inline struct clk *clk_get_sys(const char *dev_id, const char *con_id)
{
	(void)dev_id;
	(void)con_id;
	return NULL;
}
static inline struct clk *clk_get(struct device *dev, const char *id)
{
	(void)dev;
	(void)id;
	return NULL;
}
static inline struct clk *devm_clk_get_optional(struct device *dev,
						const char *id)
{
	(void)dev;
	(void)id;
	return NULL;
}
static inline void clk_put(struct clk *clk)
{
	(void)clk;
}
static inline unsigned long clk_get_rate(struct clk *clk)
{
	(void)clk;
	return 0;
}
static inline int clk_prepare_enable(struct clk *clk)
{
	(void)clk;
	return 0;
}
static inline void clk_disable_unprepare(struct clk *clk)
{
	(void)clk;
}

#endif /* WL_CLK_H */
