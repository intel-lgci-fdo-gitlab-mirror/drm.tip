/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_WEDGE_H_
#define _XE_WEDGE_H_

#include <linux/atomic.h>
#include <linux/types.h>

#include "xe_device_types.h"
#include "xe_wedge_types.h"

static inline bool xe_wedged(struct xe_device *xe)
{
	return atomic_read(&xe->wedged.ref);
}

/*
 * Do not abuse this. Prefer xe_wedged() where possible. Only use this
 * as a last resort where xe_wedged() is problematic.
 */
static inline bool xe_wedged_permanent(struct xe_device *xe)
{
	return atomic_read(&xe->wedged.state) == XE_WEDGE_PERMANENT;
}

/* The old AER instance cannot resume I/O. FLR reuses the instance. */
static inline bool xe_device_io_blocked(struct xe_device *xe)
{
	return atomic_read(&xe->wedged.state) != XE_WEDGE_ACTIVE;
}

static inline bool xe_wedge_mode_is_no_reset(struct xe_device *xe)
{
	return xe->wedged.mode == XE_WEDGED_MODE_UPON_ANY_HANG_NO_RESET;
}

void xe_wedge_declare(struct xe_device *xe, unsigned long method);
int xe_wedge_init(struct xe_device *xe);
void xe_wedge_start(struct xe_device *xe);
void xe_wedge_stop(struct xe_device *xe);
void xe_wedge_wait(struct xe_device *xe);
void xe_wedge_suspend(struct xe_device *xe);
void xe_wedge_resume(struct xe_device *xe, enum xe_wedge_pm_state state,
		     unsigned long resumed_gt_mask);
int xe_wedge_set_mode(struct xe_device *xe, enum xe_wedged_mode mode);
void xe_wedge_get(struct xe_device *xe);
void xe_wedge_put(struct xe_device *xe);

#endif
