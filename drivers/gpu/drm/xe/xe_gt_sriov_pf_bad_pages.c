// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/bitfield.h>
#include <linux/slab.h>

#include <drm/drm_managed.h>

#include "abi/guc_relay_actions_abi.h"

#include "xe_bo.h"
#include "xe_device.h"
#include "xe_gt_sriov_pf_bad_pages.h"
#include "xe_gt_sriov_printk.h"
#include "xe_res_cursor.h"
#include "xe_sriov_pf_helpers.h"

/* Lockless: @bo is a referenced BO, only its identity is compared. */
static struct xe_gt *pf_lmem_owner(struct xe_device *xe, struct xe_bo *bo,
				   unsigned int *vfid)
{
	unsigned int totalvfs = xe_sriov_pf_get_totalvfs(xe);
	struct xe_tile *tile;
	unsigned int n;
	u8 id;

	for_each_tile(tile, xe, id) {
		struct xe_gt *gt = tile->primary_gt;

		if (!gt || !gt->sriov.pf.vfs)
			continue;

		for (n = 1; n <= totalvfs; n++) {
			if (READ_ONCE(gt->sriov.pf.vfs[n].config.lmem_obj) == bo) {
				*vfid = n;
				return gt;
			}
		}
	}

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

/**
 * xe_sriov_pf_bo_is_vf_lmem() - Check if BO is a VF LMEM object.
 * @xe: the PF &xe_device
 * @bo: the referenced &xe_bo to check
 *
 * Return: true if @bo backs the LMEM of any VF.
 */
bool xe_sriov_pf_bo_is_vf_lmem(struct xe_device *xe, struct xe_bo *bo)
{
	unsigned int vfid;

	if (!IS_SRIOV_PF(xe))
		return false;

	return !!pf_lmem_owner(xe, bo, &vfid);
}

/**
 * xe_sriov_pf_handle_vf_bad_page() - Track a bad page owned by a VF.
 * @xe: the PF &xe_device
 * @bo: the referenced VF LMEM &xe_bo containing the bad page
 * @addr: bad page address, relative to the tile's VRAM region
 *
 * The PF never purges or reserves VF LMEM, it only records the page and
 * reports it to the owning VF, which retires the page on its own.
 *
 * Return: 0 if the page was recorded for the first time, -EEXIST if the page
 * was already recorded (it's now permanently bad), or a negative error code.
 */
int xe_sriov_pf_handle_vf_bad_page(struct xe_device *xe, struct xe_bo *bo, u64 addr)
{
	struct xe_gt_sriov_pf_bad_page *page, *new;
	struct xe_gt_sriov_pf_bad_pages *bp;
	unsigned int vfid;
	struct xe_gt *gt;
	u64 offset;
	int err;

	gt = pf_lmem_owner(xe, bo, &vfid);
	if (!gt)
		return -ENOENT;

	err = pf_lmem_offset(bo, addr, &offset);
	if (err)
		return err;

	new = kzalloc_obj(*new);
	if (!new)
		return -ENOMEM;

	new->addr = addr;
	new->vfid = vfid;
	new->vf_pfn = offset >> PAGE_SHIFT;
	new->status = VFPF_PAGE_STATUS_PENDING;

	bp = &gt->sriov.pf.bad_pages;
	scoped_guard(mutex, &bp->lock) {
		list_for_each_entry(page, &bp->list, link) {
			if (page->addr != addr)
				continue;

			page->permanent = true;
			kfree(new);
			xe_gt_sriov_notice(gt, "VF%u bad page %#x reported again\n",
					   page->vfid, page->vf_pfn);
			return -EEXIST;
		}
		list_add_tail(&new->link, &bp->list);
	}

	xe_gt_sriov_notice(gt, "VF%u bad page %#x at %#llx\n", vfid, new->vf_pfn, addr);

	return 0;
}

/**
 * xe_gt_sriov_pf_bad_pages_query() - Get bad pages in the VF's LMEM.
 * @gt: the primary &xe_gt of the tile
 * @vfid: the VF identifier
 * @start: index of the first requested entry
 * @limit: maximum number of entries to copy
 * @pfns: placeholder for VF-relative PFNs
 * @remaining: placeholder for the number of entries left after this batch
 *
 * This function can only be called on PF.
 *
 * Return: number of copied entries or a negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_query(struct xe_gt *gt, unsigned int vfid,
				   u32 start, u32 limit, u32 *pfns, u32 *remaining)
{
	struct xe_gt_sriov_pf_bad_pages *bp = &gt->sriov.pf.bad_pages;
	struct xe_gt_sriov_pf_bad_page *page;
	u32 count = 0, index = 0, left = 0;

	scoped_guard(mutex, &bp->lock) {
		list_for_each_entry(page, &bp->list, link) {
			if (page->vfid != vfid)
				continue;
			if (index++ < start)
				continue;
			if (count < limit)
				pfns[count++] = page->vf_pfn;
			else
				left++;
		}
	}

	if (start > index)
		return -ERANGE;

	*remaining = left;
	return count;
}

static void pf_bad_pages_fini(struct drm_device *drm, void *arg)
{
	struct xe_gt_sriov_pf_bad_pages *bp = arg;
	struct xe_gt_sriov_pf_bad_page *page, *next;

	list_for_each_entry_safe(page, next, &bp->list, link) {
		list_del(&page->link);
		kfree(page);
	}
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
	struct xe_gt_sriov_pf_bad_pages *bp = &gt->sriov.pf.bad_pages;
	struct xe_device *xe = gt_to_xe(gt);
	int err;

	err = drmm_mutex_init(&xe->drm, &bp->lock);
	if (err)
		return err;

	INIT_LIST_HEAD(&bp->list);

	return drmm_add_action_or_reset(&xe->drm, pf_bad_pages_fini, bp);
}
