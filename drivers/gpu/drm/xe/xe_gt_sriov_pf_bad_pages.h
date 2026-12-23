/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_PF_BAD_PAGES_H_
#define _XE_GT_SRIOV_PF_BAD_PAGES_H_

#include <linux/errno.h>
#include <linux/types.h>

struct xe_bo;
struct xe_gt;

#ifdef CONFIG_PCI_IOV
int xe_gt_sriov_pf_bad_pages_init(struct xe_gt *gt);
void xe_gt_sriov_pf_bad_pages_stop(struct xe_gt *gt);
int xe_gt_sriov_pf_bad_pages_add(struct xe_gt *gt, struct xe_bo *bo, u64 addr,
				 bool permanent);
void xe_gt_sriov_pf_bad_pages_release(struct xe_gt *gt, unsigned int vfid);
int xe_gt_sriov_pf_bad_pages_query(struct xe_gt *gt, unsigned int vfid,
				   u32 start, u32 limit, u32 *pfns, u32 *remaining);
int xe_gt_sriov_pf_bad_pages_process_done(struct xe_gt *gt, u32 origin,
					  const u32 *msg, u32 msg_len);
#else
static inline int xe_gt_sriov_pf_bad_pages_add(struct xe_gt *gt, struct xe_bo *bo, u64 addr,
					       bool permanent)
{
	return -ENODEV;
}
#endif

#endif
