// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/slab.h>

#include <drm/drm_managed.h>

#include "xe_bo.h"
#include "xe_device.h"
#include "xe_gt.h"
#include "xe_gt_sriov_pf_bad_pages.h"
#include "xe_gt_sriov_pf_config.h"
#include "xe_gt_sriov_pf_helpers.h"
#include "xe_gt_sriov_printk.h"
#include "xe_res_cursor.h"
#include "xe_ttm_vram_mgr.h"

static struct list_head *pf_bad_pages_list(struct xe_gt *gt, unsigned int vfid)
{
	return &gt->sriov.pf.vfs[vfid].bad_pages.list;
}

static struct xe_gt_sriov_pf_bad_page *pf_find_bad_page(struct xe_gt *gt, unsigned int vfid,
							u32 vf_pfn)
{
	struct xe_gt_sriov_pf_bad_page *page;

	lockdep_assert_held(xe_gt_sriov_pf_master_mutex(gt));

	list_for_each_entry(page, pf_bad_pages_list(gt, vfid), link)
		if (page->vf_pfn == vf_pfn)
			return page;

	return NULL;
}

/* @addr is relative to the tile's VRAM region, like the BO's buddy blocks. */
static int pf_lmem_offset(struct xe_bo *bo, u64 addr, u64 *offset)
{
	struct xe_res_cursor cur;
	u64 base = 0;

	xe_res_first(bo->ttm.resource, 0, xe_bo_size(bo), &cur);
	while (cur.remaining) {
		u64 start = xe_res_dma(&cur);

		if (addr >= start && addr < start + cur.size) {
			*offset = base + addr - start;
			return 0;
		}

		base += cur.size;
		xe_res_next(&cur, cur.size);
	}

	return -ENXIO;
}

static int pf_add_bad_page(struct xe_gt *gt, struct xe_bo *bo, u64 addr,
			   struct xe_gt_sriov_pf_bad_page *new)
{
	struct xe_gt_sriov_pf_bad_page *page;
	unsigned int vfid;
	u64 offset;
	int err;

	lockdep_assert_held(xe_gt_sriov_pf_master_mutex(gt));

	vfid = xe_gt_sriov_pf_config_find_lmem_owner(gt, bo);
	if (!vfid)
		return -ENOENT;

	err = pf_lmem_offset(bo, addr, &offset);
	if (err)
		return err;

	new->vf_pfn = offset >> XE_PTE_SHIFT;
	new->addr = addr;

	if (pf_find_bad_page(gt, vfid, new->vf_pfn)) {
		xe_gt_sriov_notice(gt, "VF%u bad page %#x reported again\n", vfid, new->vf_pfn);
		return -EEXIST;
	}

	/* VF2PF_QUERY_BAD_PAGES reports PFNs in ascending order */
	list_for_each_entry(page, pf_bad_pages_list(gt, vfid), link)
		if (page->vf_pfn > new->vf_pfn)
			break;
	list_add_tail(&new->link, &page->link);
	xe_gt_sriov_notice(gt, "VF%u bad page %#x at %#llx\n", vfid, new->vf_pfn, addr);

	return 0;
}

/**
 * xe_gt_sriov_pf_bad_pages_add() - Track a bad page in the VF's LMEM.
 * @gt: the primary &xe_gt of the tile
 * @bo: the referenced VF LMEM &xe_bo containing the bad page
 * @addr: bad page address, relative to the tile's VRAM region
 *
 * The PF never purges or reserves VF LMEM, it only records the page and
 * reports it to the owning VF, which retires the page on its own.
 *
 * This function can only be called on PF.
 *
 * Return: 0 if the page was recorded for the first time, -EEXIST if the page
 * was already recorded, -ENOENT if @bo no longer backs any VF LMEM, or a
 * negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_add(struct xe_gt *gt, struct xe_bo *bo, u64 addr)
{
	struct xe_gt_sriov_pf_bad_page *new;
	int err;

	xe_gt_assert(gt, IS_SRIOV_PF(gt_to_xe(gt)));
	xe_gt_assert(gt, xe_device_has_vram_page_offline(gt_to_xe(gt)));
	xe_gt_assert(gt, xe_gt_is_main_type(gt));

	new = kzalloc_obj(*new);
	if (!new)
		return -ENOMEM;

	scoped_guard(mutex, xe_gt_sriov_pf_master_mutex(gt))
		err = pf_add_bad_page(gt, bo, addr, new);

	if (err)
		kfree(new);

	return err;
}

static void pf_free_bad_pages(struct xe_gt *gt, unsigned int vfid)
{
	struct xe_gt_sriov_pf_bad_page *page, *next;

	list_for_each_entry_safe(page, next, pf_bad_pages_list(gt, vfid), link) {
		list_del(&page->link);
		kfree(page);
	}
}

/**
 * xe_gt_sriov_pf_bad_pages_release() - Hand bad pages of the released VF LMEM over to the PF.
 * @gt: the primary &xe_gt of the tile
 * @vfid: the VF identifier
 *
 * Once the VF LMEM object is released, its bad pages would return to the PF
 * VRAM manager as free memory, so reserve them there like any other bad page.
 * The VF PFNs are only valid for the LMEM object they were computed for, so
 * the per-VF records are dropped.
 *
 * This function can only be called on PF with the master mutex held, after
 * the VF LMEM object was released.
 */
void xe_gt_sriov_pf_bad_pages_release(struct xe_gt *gt, unsigned int vfid)
{
	struct xe_gt_sriov_pf_bad_page *page;
	int err;

	lockdep_assert_held(xe_gt_sriov_pf_master_mutex(gt));

	list_for_each_entry(page, pf_bad_pages_list(gt, vfid), link) {
		err = xe_ttm_vram_reserve_vf_page(gt_to_tile(gt), page->addr, false);
		if (err && err != -EEXIST)
			xe_gt_sriov_notice(gt, "Failed to reserve VF%u bad page at %#llx (%pe)\n",
					   vfid, page->addr, ERR_PTR(err));
	}

	pf_free_bad_pages(gt, vfid);
}

/**
 * xe_gt_sriov_pf_bad_pages_query() - Get bad pages in the VF's LMEM.
 * @gt: the primary &xe_gt of the tile
 * @vfid: the VF identifier
 * @start: lowest VF PFN to report (in 4K units)
 * @limit: maximum number of entries to copy
 * @pfns: placeholder for VF-relative PFNs (in 4K units), in ascending order
 * @remaining: placeholder for the number of pages above the last copied one
 *
 * This function can only be called on PF.
 *
 * Return: number of copied entries.
 */
int xe_gt_sriov_pf_bad_pages_query(struct xe_gt *gt, unsigned int vfid,
				   u32 start, u32 limit, u32 *pfns, u32 *remaining)
{
	struct xe_gt_sriov_pf_bad_page *page;
	u32 count = 0, left = 0;

	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	list_for_each_entry(page, pf_bad_pages_list(gt, vfid), link) {
		if (page->vf_pfn < start)
			continue;
		if (count < limit)
			pfns[count++] = page->vf_pfn;
		else
			left++;
	}

	*remaining = left;
	return count;
}

static void pf_bad_pages_fini(struct drm_device *drm, void *arg)
{
	struct xe_gt *gt = arg;
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);

	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	for (n = 1; n <= totalvfs; n++)
		pf_free_bad_pages(gt, n);
}

/**
 * xe_gt_sriov_pf_bad_pages_init() - Initialize PF data for VF-owned bad pages.
 * @gt: the &xe_gt
 *
 * This function can only be called on PF.
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_init(struct xe_gt *gt)
{
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);

	for (n = 1; n <= totalvfs; n++)
		INIT_LIST_HEAD(pf_bad_pages_list(gt, n));

	return drmm_add_action_or_reset(&gt_to_xe(gt)->drm, pf_bad_pages_fini, gt);
}
