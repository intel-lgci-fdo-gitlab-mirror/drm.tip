/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2025 Intel Corporation
 */

#ifndef _XE_PMU_TYPES_H_
#define _XE_PMU_TYPES_H_

#include <linux/mutex_types.h>
#include <linux/perf_event.h>
#include <linux/spinlock_types.h>

/* XE_MAX_TILES_PER_DEVICE * XE_MAX_GT_PER_TILE */
#define XE_PMU_MAX_GT 4

/**
 * struct xe_pmu - PMU related data per Xe device
 *
 * Stores per device PMU info that includes event/perf attributes and sampling
 * counters across all GTs for this device.
 */
struct xe_pmu {
	/**
	 * @base: PMU base.
	 */
	struct pmu base;
	/**
	 * @registered: PMU is registered and not in the unregistering process.
	 */
	bool registered;
	/**
	 * @name: Name as registered with perf core.
	 */
	const char *name;
	/**
	 * @supported_events: Bitmap of supported events, indexed by event id
	 */
	u64 supported_events;
	/**
	 * @fw_lock: Protects @fw_count and @fw_ref.
	 */
	struct mutex fw_lock;
	/**
	 * @fw_count: Number of events that need forcewake, per GT.
	 */
	unsigned int fw_count[XE_PMU_MAX_GT];
	/**
	 * @fw_ref: Forcewake reference shared by those events, per GT. Zero
	 * while the device is suspended.
	 */
	unsigned int fw_ref[XE_PMU_MAX_GT];
};

#endif
