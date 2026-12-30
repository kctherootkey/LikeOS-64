/*
 * The one macro cubeb takes from Mozilla's Assertions.h, for host tests.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef STUB_MOZILLA_ASSERTIONS_H
#define STUB_MOZILLA_ASSERTIONS_H

#include <stdio.h>
#include <stdlib.h>

#define MOZ_RELEASE_ASSERT(expr)                                        \
	do {                                                            \
		if (!(expr)) {                                          \
			fprintf(stderr, "assertion failed: %s\n", #expr); \
			abort();                                        \
		}                                                       \
	} while (0)

#endif
