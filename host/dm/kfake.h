// LikeOS - device-mapper host tests: controls of the fake block devices
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_DM_TESTS_KFAKE_H
#define LIKEOS_DM_TESTS_KFAKE_H

#include "kshim.h"

#define KFAKE_NDEV 8
#define KFAKE_MARK 8192 /* sectors whose ranged ops are counted */

struct kfake_dev {
	struct gendisk disk;
	uint8_t *data;
	uint64_t size; /* bytes */
	int defer; /* complete on the pump, not inline */
	int fail_sync; /* blk_submit returns this (0: accepts) */
	int full; /* no room: NOWAIT requests refused with -EAGAIN, any
		   * other request fails the test (it would wait) */
	int again_end; /* end this many NOWAIT requests with -EAGAIN */
	long refused; /* refused or ended with -EAGAIN for want of room */
	long nowait_missing; /* requests without BLK_REQ_NOWAIT */
	uint64_t fail_lba, fail_count; /* reads/writes touching fail */
	long submits[8]; /* per op */
	int links; /* holder links to it */
	unsigned short ranged[KFAKE_MARK]; /* discard/zeroes per sector */
};

extern struct kfake_dev g_fake[KFAKE_NDEV];
extern int g_kfake_identity, g_kfake_change_events, g_kfake_syncs;
/* Calls of a mapped device's ->submit through blk_submit: nesting now,
 * deepest seen; submissions made while the task had a plug. */
extern int g_kfake_dm_depth, g_kfake_dm_depth_max;
extern long g_kfake_plugged_submits;
/* Run once from blk_bdev_open (then cleared): a test's hook into the
 * middle of a table load. */
extern void (*g_kfake_open_hook)(void);
extern int g_kshim_verbose;
extern char g_kshim_lastlog[512];

/* Fake device i: "fake<i>", 8:(16*i), `sectors' blocks of `sector_size'. */
void kfake_setup(int i, uint32_t sector_size, uint64_t sectors);
/* Every fake device must be unused; frees them. */
void kfake_teardown(void);
int kfake_deferred_count(void);
void kfake_complete_all(void);
int kfake_system_work_pending(void);
int kfake_links(void);
long kfake_live_requests(void);

#endif /* LIKEOS_DM_TESTS_KFAKE_H */
