/*
 * The profiler calls cubeb makes, doing nothing, for host tests.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef STUB_MICRO_GECKO_PROFILER_H
#define STUB_MICRO_GECKO_PROFILER_H

#define uprofiler_register_thread(name, stacktop) \
	((void)(name), (void)(stacktop))
#define uprofiler_unregister_thread() ((void)0)
#define uprofiler_simple_event_marker(name, category, phase, n, names, types) \
	((void)(name), (void)(phase))

#endif
