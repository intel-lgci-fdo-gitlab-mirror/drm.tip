/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_VF_SERVICE_H_
#define _XE_GT_SRIOV_VF_SERVICE_H_

#include <linux/types.h>

struct xe_gt;

int xe_gt_sriov_vf_service_process_request(struct xe_gt *gt, const u32 *msg, u32 msg_len,
					   u32 *response, u32 resp_size);

#endif
