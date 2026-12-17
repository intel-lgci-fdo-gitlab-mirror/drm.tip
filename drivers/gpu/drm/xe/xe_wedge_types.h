/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_WEDGE_TYPES_H_
#define _XE_WEDGE_TYPES_H_

#include <linux/completion.h>
#include <linux/spinlock_types.h>
#include <linux/types.h>
#include <linux/workqueue_types.h>

/**
 * enum xe_wedged_mode - Possible wedge modes
 * @XE_WEDGED_MODE_NEVER: Device will never be declared wedged.
 * @XE_WEDGED_MODE_UPON_CRITICAL_ERROR: Device will be declared wedged only
 *	when critical error occurs like GT reset failure or firmware failure.
 *	This is the default mode.
 * @XE_WEDGED_MODE_UPON_ANY_HANG_NO_RESET: Device will be declared wedged on
 *	any hang. In this mode, engine resets are disabled to avoid automatic
 *	recovery attempts. This mode is primarily intended for debugging hangs.
 */
enum xe_wedged_mode {
	XE_WEDGED_MODE_NEVER = 0,
	XE_WEDGED_MODE_UPON_CRITICAL_ERROR = 1,
	XE_WEDGED_MODE_UPON_ANY_HANG_NO_RESET = 2,
};

enum xe_wedge_state {
	XE_WEDGE_ACTIVE,
	XE_WEDGE_AER,
	XE_WEDGE_PERMANENT,
};

enum xe_wedge_pm_state {
	XE_WEDGE_PM_ACTIVE,
	XE_WEDGE_PM_SUSPENDED,
	XE_WEDGE_PM_PCI_ONLY,
};

/**
 * struct xe_wedge - Struct to control Wedged States and mode
 */
struct xe_wedge {
	/**
	 * @ref: Refcount for wedged device, blocks critical path execution. Used for
	 * driver internal usecases which require temporarily blocking userspace access
	 * to the device during autonomous recovery, like PCIe FLR and bus reset.
	 */
	atomic_t ref;
	/** @state: Owner of the wedge reference held until device release. */
	atomic_t state;
	/** @mode: Mode controlled by kernel parameter and debugfs */
	enum xe_wedged_mode mode;
	/** @method: Recovery method to be sent in the drm device wedged uevent */
	unsigned long method;
	/** @inconsistent_reset: Inconsistent reset policy state between GTs */
	bool inconsistent_reset;
	/** @lock: Serializes declaration admission, activation and teardown. */
	spinlock_t lock;
	/** @ready: Isolation work can be queued after probe or system sleep. */
	bool ready;
	/** @prepared: The first declaration has published its recovery method. */
	struct completion prepared;
	/** @stopping: Teardown has closed admission. */
	bool stopping;
	/** @pm_state: Hardware accessible to isolation after system sleep. */
	enum xe_wedge_pm_state pm_state;
	/** @resumed_gt_mask: GTs restored before a system resume failure. */
	unsigned long resumed_gt_mask;
	/** @deferred_gt: The first declaration left GT recovery to the worker. */
	bool deferred_gt;
	/** @work: Worker to defer non-atomic calls */
	struct work_struct work;
};

#endif
