/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_GT_SRIOV_PF_BAD_PAGES_TYPES_H_
#define _XE_GT_SRIOV_PF_BAD_PAGES_TYPES_H_

#include <linux/list.h>
#include <linux/types.h>

/**
 * struct xe_gt_sriov_pf_bad_page - VF-owned bad page tracked by the PF.
 *
 * While the VF LMEM is provisioned, the PF only does accounting for these
 * pages and never reserves them in its own VRAM manager. Retirement is done
 * by the VF owning the page.
 */
struct xe_gt_sriov_pf_bad_page {
	/** @link: link into &xe_gt_sriov_pf_bad_pages.list */
	struct list_head link;
	/** @addr: page address, relative to the tile's VRAM region */
	u64 addr;
	/** @vf_pfn: 4K page number within the VF's LMEM on this tile */
	u32 vf_pfn;
	/** @status: last known retirement status (see GUC_RELAY_OFFLINE_PAGE_STATUS) */
	u32 status;
	/** @last_seen: jiffies of the report that recorded the page */
	unsigned long last_seen;
	/** @notified: the VF was notified or will learn about the page at its init */
	bool notified;
	/** @permanent: reported again or permanently bad, never restored by decay */
	bool permanent;
};

/**
 * struct xe_gt_sriov_pf_bad_pages - Per-VF bad pages in the VF's LMEM.
 */
struct xe_gt_sriov_pf_bad_pages {
	/**
	 * @list: list of &xe_gt_sriov_pf_bad_page sorted by VF PFN, protected
	 * by the PF master mutex
	 */
	struct list_head list;
};

#endif
