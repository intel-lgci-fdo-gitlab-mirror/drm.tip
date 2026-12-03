/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright © 2024 Intel Corporation */

#ifndef _XE_VSEC_H_
#define _XE_VSEC_H_

#include <linux/types.h>

struct device;
struct xe_device;

/**
 * enum xe_pmt_sample - PMT telemetry samples read by xe
 * @XE_PMT_SAMPLE_COUNT: number of samples
 *
 * Each sample is XE_PMT_ and its name in the PMT definition of the PUNIT
 * telemetry, in upper case, like XE_PMT_FAN1_PWM for FAN1_PWM. The samples are
 * read with xe_pmt_read_sample().
 */
enum xe_pmt_sample {
	XE_PMT_SAMPLE_COUNT,
};

/**
 * enum xe_pmt_record - PMT record a region belongs to
 * @XE_PMT_PUNIT: PUNIT
 * @XE_PMT_OOBMSM_0: first OOBMSM
 * @XE_PMT_OOBMSM_1: second OOBMSM
 *
 * The values match the Record-ID field of the PMT GUID.
 */
enum xe_pmt_record {
	XE_PMT_PUNIT,
	XE_PMT_OOBMSM_0,
	XE_PMT_OOBMSM_1,
};

void xe_vsec_init(struct xe_device *xe);
void xe_vsec_remove(struct xe_device *xe);
int xe_pmt_telem_read(struct device *dev, u32 guid, u64 *data, loff_t user_offset, u32 count);
int xe_pmt_read(struct xe_device *xe, enum xe_pmt_record record, u32 instance,
		u32 offset, u64 *data, u32 count);
int xe_pmt_read_sample(struct xe_device *xe, enum xe_pmt_sample sample, u64 *val);

#endif
