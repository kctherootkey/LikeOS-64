/*
 * The numbers of the taskbar's load monitor: user/bin/shell/panel.c, from the
 * text of /proc/stat to the curve.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "panel.h"

static int failed;

#define CHECK(cond)                                                    \
	do {                                                           \
		if (!(cond)) {                                         \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, \
			       #cond);                                 \
			failed = 1;                                    \
		}                                                      \
	} while (0)

static double last(const struct panel_load *m)
{
	return m->nload ? m->load[m->nload - 1] : -1;
}

int main(void)
{
	struct panel_load m;
	unsigned long long busy = 1, all = 1;

	/* What the kernel writes, and a longer line. */
	CHECK(panel_load_times("cpu  30 0 20 950 0 0 0 0 0 0\n"
			       "cpu0 30 0 20 950 0 0 0 0 0 0\n",
			       &busy, &all));
	CHECK(busy == 50 && all == 1000);
	CHECK(panel_load_times("cpu  30 5 20 900 45 6 7 8 30 5\n", &busy,
			       &all));
	CHECK(busy == 76 && all == 1021);
	CHECK(!panel_load_times("", &busy, &all));
	CHECK(!panel_load_times("cpu  1 2 3", &busy, &all));
	CHECK(!panel_load_times("intr 1 2 3 4 5", &busy, &all));

	/* Four processors: 400 hundredths of a second pass each second. */
	memset(&m, 0, sizeof(m));
	m.busy = 10000;
	m.all = 80000;
	/* No time has passed: no sample. */
	panel_load_add(&m, 10000, 80000);
	CHECK(m.nload == 0);
	/* A minute at 70 %, then 2 %: the very next sample shows it. */
	busy = m.busy;
	all = m.all;
	for (int i = 0; i < 60; i++) {
		busy += 280;
		all += 400;
		panel_load_add(&m, busy, all);
		CHECK(fabs(last(&m) - 0.70) < 1e-9);
	}
	CHECK(m.nload == PANEL_LOAD_HISTORY);
	busy += 8;
	all += 400;
	panel_load_add(&m, busy, all);
	CHECK(fabs(last(&m) - 0.02) < 1e-9);
	CHECK(fabs(m.load[PANEL_LOAD_HISTORY - 2] - 0.70) < 1e-9);
	/* Nothing to do, and everything. */
	all += 400;
	panel_load_add(&m, busy, all);
	CHECK(last(&m) == 0);
	busy += 400;
	all += 400;
	panel_load_add(&m, busy, all);
	CHECK(last(&m) == 1);
	/* Readings that went back are left out. */
	panel_load_add(&m, busy - 1, all + 400);
	panel_load_add(&m, busy, all - 1);
	CHECK(last(&m) == 1 && m.busy == busy && m.all == all);

	/* This machine's own. */
	panel_load_init(&m);
	CHECK(m.all > 0 && m.busy <= m.all && m.nload == 0);
	for (int i = 0; i < 3; i++) {
		g_usleep(200000);
		panel_load_sample(&m);
	}
	CHECK(m.nload == 3 && last(&m) >= 0 && last(&m) <= 1);
	CHECK(m.mem > 0 && m.mem < 1);
	if (!failed)
		printf("the load monitor shows what the last second was\n");
	return failed;
}
