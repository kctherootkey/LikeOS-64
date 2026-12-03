/* LikeOS wireless compat layer -- everything at once.
 *
 * Every conventional header name a driver includes (rewritten to
 * <wl/X.h>) is served by this one: the conventional headers include
 * each other freely, and drivers rely on that.  The topic headers below
 * hold the definitions.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_COMPAT_H
#define WL_COMPAT_H

#include <wl/types.h>
#include <wl/bitops.h>
#include <wl/byteorder.h>
#include <wl/atomic.h>
#include <wl/list.h>
#include <wl/string.h>
#include <wl/printk.h>
#include <wl/slab.h>
#include <wl/spinlock.h>
#include <wl/rcupdate.h>
#include <wl/jiffies.h>
#include <wl/workqueue.h>
#include <wl/device.h>
#include <wl/pci.h>
#include <wl/dma-mapping.h>
#ifndef WL_HOST_NO_NET
#include <wl/skbuff.h>
#endif
#include <wl/idr.h>
#include <wl/rhashtable.h>
#include <wl/misc.h>
#include <wl/module.h>
#include <wl/scatterlist.h>
#ifndef WL_HOST_NO_NET
#include <wl/netdev_ops.h>
#endif

#endif /* WL_COMPAT_H */
