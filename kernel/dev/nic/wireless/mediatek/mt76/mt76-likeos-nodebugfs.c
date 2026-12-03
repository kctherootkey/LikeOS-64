// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * LikeOS -- the debugfs entry points of the MediaTek drivers, for a
 * system without debugfs.  The drivers' debugfs files (debugfs.c,
 * mt76x02_debugfs.c, mt792x_debugfs.c, mt7915/7921/7925 debugfs.c) are
 * not built; these are the functions the rest of the drivers call into
 * them.  The prototypes are the ones of the drivers' headers (mt76x02.h,
 * mt7915/mt7915.h, mt7921/mt7921.h, mt7925/mt7925.h), repeated here as
 * those headers cannot share one file.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/unaligned.h>

struct mt76x02_dev;
struct mt7915_phy;
struct mt7915_dev;
struct mt792x_dev;

void mt76x02_init_debugfs(struct mt76x02_dev *dev);
int mt7915_init_debugfs(struct mt7915_phy *phy);
void mt7915_debugfs_rx_fw_monitor(struct mt7915_dev *dev, const void *data,
				  int len);
bool mt7915_debugfs_rx_log(struct mt7915_dev *dev, const void *data, int len);
int mt7921_init_debugfs(struct mt792x_dev *dev);
int mt7925_init_debugfs(struct mt792x_dev *dev);

void mt76x02_init_debugfs(struct mt76x02_dev *dev)
{
}

int mt7915_init_debugfs(struct mt7915_phy *phy)
{
	return 0;
}

/* Firmware monitor frames are only kept for the debugfs relay. */
void mt7915_debugfs_rx_fw_monitor(struct mt7915_dev *dev, const void *data,
				  int len)
{
}

/* A binary firmware log frame (the magic of mt7915/debugfs.c) is consumed
 * here, as there: without the debugfs relay it is dropped. */
#define MT7915_FW_BIN_LOG_MAGIC 0x44e98caf
bool mt7915_debugfs_rx_log(struct mt7915_dev *dev, const void *data, int len)
{
	if (len < 4)
		return false;
	return get_unaligned_le32(data) == MT7915_FW_BIN_LOG_MAGIC;
}

int mt7921_init_debugfs(struct mt792x_dev *dev)
{
	return 0;
}

int mt7925_init_debugfs(struct mt792x_dev *dev)
{
	return 0;
}
