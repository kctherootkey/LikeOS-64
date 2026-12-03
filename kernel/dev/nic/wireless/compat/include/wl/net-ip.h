/* LikeOS wireless compat layer -- served by wl/compat.h.  Segmentation
 * offload (TSO/GSO) does not exist in the network stack here: drivers
 * build their offload paths only under CONFIG_INET, which is off for
 * them, so only the common definitions are needed.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
