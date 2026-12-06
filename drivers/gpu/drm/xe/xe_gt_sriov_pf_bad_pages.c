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
#include "xe_guc_relay.h"
#include "xe_pm.h"
#include "xe_res_cursor.h"
#include "xe_sriov_pf_helpers.h"
#include "xe_sriov_pf_service.h"

static const char *status_to_string(u32 status)
{
	switch (status) {
	case VFPF_PAGE_STATUS_RETIRED:
		return "retired";
	case VFPF_PAGE_STATUS_PENDING:
		return "pending";
	case VFPF_PAGE_STATUS_FAILED:
		return "failed";
	default:
		return "<invalid>";
	}
}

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
 * relays it to the owning VF, which retires the page on its own.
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
	queue_work(xe->sriov.wq, &bp->notify_worker);

	return 0;
}

/* Return: page status reported by the VF or a negative error code on failure. */
static int pf_send_offline_page(struct xe_gt *gt, u32 vfid, u32 vf_pfn)
{
	u32 request[PF2VF_OFFLINE_PAGE_REQUEST_MSG_LEN];
	u32 response[PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN];
	struct xe_device *xe = gt_to_xe(gt);
	u32 status;
	int ret;

	/* VF is not running or doesn't support it, it will query us at init */
	if (!xe_sriov_pf_service_is_negotiated(xe, vfid, 1, 1))
		return -ENODEV;

	request[0] = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		     FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
		     FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION,
				GUC_RELAY_ACTION_PF2VF_OFFLINE_PAGE) |
		     FIELD_PREP(PF2VF_OFFLINE_PAGE_REQUEST_MSG_0_FLAGS, 0);
	request[1] = FIELD_PREP(PF2VF_OFFLINE_PAGE_REQUEST_MSG_1_TILE, gt_to_tile(gt)->id);
	request[2] = FIELD_PREP(PF2VF_OFFLINE_PAGE_REQUEST_MSG_2_VF_PFN, vf_pfn);

	ret = xe_guc_relay_send_to_vf(&gt->uc.guc.relay, vfid,
				      request, ARRAY_SIZE(request),
				      response, ARRAY_SIZE(response));
	if (ret < 0)
		return ret;
	if (ret != PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN)
		return -EPROTO;

	status = FIELD_GET(PF2VF_OFFLINE_PAGE_RESPONSE_MSG_0_STATUS, response[0]);
	if (status > VFPF_PAGE_STATUS_FAILED)
		return -EPROTO;

	return status;
}

static struct xe_gt_sriov_pf_bad_page *pf_next_to_notify(struct xe_gt_sriov_pf_bad_pages *bp)
{
	struct xe_gt_sriov_pf_bad_page *page;

	guard(mutex)(&bp->lock);
	list_for_each_entry(page, &bp->list, link) {
		if (page->notified)
			continue;
		page->notified = true;
		return page;
	}

	return NULL;
}

static void pf_bad_pages_notify_func(struct work_struct *w)
{
	struct xe_gt *gt = container_of(w, typeof(*gt), sriov.pf.bad_pages.notify_worker);
	struct xe_gt_sriov_pf_bad_pages *bp = &gt->sriov.pf.bad_pages;
	struct xe_gt_sriov_pf_bad_page *page;
	int ret;

	guard(xe_pm_runtime)(gt_to_xe(gt));

	/* entries are never removed before the worker is disabled */
	while ((page = pf_next_to_notify(bp))) {
		ret = pf_send_offline_page(gt, page->vfid, page->vf_pfn);
		if (ret < 0) {
			xe_gt_sriov_dbg(gt, "VF%u not notified about bad page %#x (%pe)\n",
					page->vfid, page->vf_pfn, ERR_PTR(ret));
			continue;
		}

		scoped_guard(mutex, &bp->lock) {
			if (page->status == VFPF_PAGE_STATUS_PENDING)
				page->status = ret;
		}

		xe_gt_sriov_info(gt, "VF%u bad page %#x %s\n",
				 page->vfid, page->vf_pfn, status_to_string(ret));
	}
}

static struct xe_gt_sriov_pf_bad_pages *pf_pick_tile_bad_pages(struct xe_gt *gt, u32 tile_id)
{
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_tile *tile;

	if (tile_id >= xe->info.tile_count)
		return NULL;

	tile = &xe->tiles[tile_id];
	if (!tile->primary_gt)
		return NULL;

	return &tile->primary_gt->sriov.pf.bad_pages;
}

/**
 * xe_gt_sriov_pf_bad_pages_process_done() - Handle VF2PF_PAGE_OFFLINE_DONE.
 * @gt: the &xe_gt that received the event
 * @origin: VF number that sent the event
 * @msg: event message
 * @msg_len: length of the event message (in dwords)
 *
 * The reported status is used for telemetry only, as the VF is not trusted.
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_process_done(struct xe_gt *gt, u32 origin,
					  const u32 *msg, u32 msg_len)
{
	struct xe_gt_sriov_pf_bad_pages *bp;
	struct xe_gt_sriov_pf_bad_page *page;
	u32 status, tile_id, vf_pfn;

	if (!xe_sriov_pf_service_is_negotiated(gt_to_xe(gt), origin, 1, 1))
		return -EACCES;

	if (unlikely(msg_len != VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_LEN))
		return -EPROTO;
	if (unlikely(FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_1_MBZ, msg[1])))
		return -EPFNOSUPPORT;

	status = FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_0_STATUS, msg[0]);
	tile_id = FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_1_TILE, msg[1]);
	vf_pfn = FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_2_VF_PFN, msg[2]);

	if (status != VFPF_PAGE_STATUS_RETIRED && status != VFPF_PAGE_STATUS_FAILED)
		return -EINVAL;

	bp = pf_pick_tile_bad_pages(gt, tile_id);
	if (!bp)
		return -EINVAL;

	guard(mutex)(&bp->lock);
	list_for_each_entry(page, &bp->list, link) {
		if (page->vfid != origin || page->vf_pfn != vf_pfn)
			continue;

		/* only a pending page can become retired, any page can fail */
		if (status == VFPF_PAGE_STATUS_RETIRED &&
		    page->status != VFPF_PAGE_STATUS_PENDING)
			return 0;

		page->status = status;
		xe_gt_sriov_info(gt, "VF%u bad page %#x %s\n",
				 origin, vf_pfn, status_to_string(status));
		return 0;
	}

	xe_gt_sriov_dbg(gt, "VF%u reported unknown bad page %#x\n", origin, vf_pfn);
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
	INIT_WORK(&bp->notify_worker, pf_bad_pages_notify_func);

	return drmm_add_action_or_reset(&xe->drm, pf_bad_pages_fini, bp);
}

/**
 * xe_gt_sriov_pf_bad_pages_stop() - Stop pushing bad pages to VFs.
 * @gt: the &xe_gt
 *
 * This function can only be called on PF.
 */
void xe_gt_sriov_pf_bad_pages_stop(struct xe_gt *gt)
{
	disable_work_sync(&gt->sriov.pf.bad_pages.notify_worker);
}
