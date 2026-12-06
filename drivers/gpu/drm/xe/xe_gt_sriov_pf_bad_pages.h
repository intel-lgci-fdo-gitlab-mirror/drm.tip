/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_PF_BAD_PAGES_H_
#define _XE_GT_SRIOV_PF_BAD_PAGES_H_

#include <linux/errno.h>
#include <linux/types.h>

struct xe_bo;
struct xe_device;
struct xe_gt;

#ifdef CONFIG_PCI_IOV
int xe_gt_sriov_pf_bad_pages_init(struct xe_gt *gt);
int xe_gt_sriov_pf_bad_pages_query(struct xe_gt *gt, unsigned int vfid,
				   u32 start, u32 limit, u32 *pfns, u32 *remaining);

bool xe_sriov_pf_bo_is_vf_lmem(struct xe_device *xe, struct xe_bo *bo);
int xe_sriov_pf_handle_vf_bad_page(struct xe_device *xe, struct xe_bo *bo, u64 addr);
#else
static inline bool xe_sriov_pf_bo_is_vf_lmem(struct xe_device *xe, struct xe_bo *bo)
{
	return false;
}

static inline int xe_sriov_pf_handle_vf_bad_page(struct xe_device *xe, struct xe_bo *bo,
						 u64 addr)
{
	return -ENODEV;
}
#endif

#endif
