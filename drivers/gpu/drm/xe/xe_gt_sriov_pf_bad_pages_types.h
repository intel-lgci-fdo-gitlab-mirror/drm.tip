/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_PF_BAD_PAGES_TYPES_H_
#define _XE_GT_SRIOV_PF_BAD_PAGES_TYPES_H_

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/**
 * struct xe_gt_sriov_pf_bad_page - VF-owned bad page tracked by the PF.
 *
 * The PF only does accounting for these pages, it never reserves them in
 * its own VRAM manager. Retirement is done by the VF owning the page.
 */
struct xe_gt_sriov_pf_bad_page {
	/** @link: link into &xe_gt_sriov_pf_bad_pages.list */
	struct list_head link;
	/** @addr: host VRAM offset of the page, relative to the tile's region */
	u64 addr;
	/** @vfid: VF that owns the page */
	u32 vfid;
	/** @vf_pfn: VF-relative page frame number within the VF's tile LMEM */
	u32 vf_pfn;
	/** @status: last status reported by the VF (VFPF_PAGE_STATUS_*) */
	u32 status;
	/** @permanent: page was reported again and is permanently offlined */
	bool permanent;
	/** @notified: runtime notification to the VF was already attempted */
	bool notified;
};

/**
 * struct xe_gt_sriov_pf_bad_pages - PF data for VF-owned bad pages.
 */
struct xe_gt_sriov_pf_bad_pages {
	/** @lock: protects @list and the entries */
	struct mutex lock;
	/** @list: list of &xe_gt_sriov_pf_bad_page */
	struct list_head list;
	/** @notify_worker: pushes new bad pages to the owning VFs */
	struct work_struct notify_worker;
};

#endif
