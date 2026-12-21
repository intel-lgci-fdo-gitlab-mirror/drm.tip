/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_VF_BAD_PAGES_H_
#define _XE_GT_SRIOV_VF_BAD_PAGES_H_

#include <linux/types.h>

struct xe_gt;

void xe_gt_sriov_vf_bad_pages_query_and_reserve(struct xe_gt *gt);
int xe_gt_sriov_vf_bad_pages_process_request(struct xe_gt *gt, const u32 *msg, u32 msg_len,
					     u32 *response, u32 resp_size);

#endif
