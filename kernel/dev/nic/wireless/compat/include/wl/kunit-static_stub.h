/* LikeOS wireless compat layer -- <kunit/static_stub.h>: no unit test
 * builds here, the redirection hooks are empty.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_KUNIT_STATIC_STUB_H
#define WL_KUNIT_STATIC_STUB_H
#include <wl/compat.h>
#define KUNIT_STATIC_STUB_REDIRECT(real_fn_name, args...) do { } while (0)
#endif
