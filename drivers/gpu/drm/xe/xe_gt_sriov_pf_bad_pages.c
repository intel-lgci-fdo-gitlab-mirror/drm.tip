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
#include "xe_gt.h"
#include "xe_gt_sriov_pf_bad_pages.h"
#include "xe_gt_sriov_pf_config.h"
#include "xe_gt_sriov_pf_helpers.h"
#include "xe_gt_sriov_printk.h"
#include "xe_guc_relay.h"
#include "xe_pm.h"
#include "xe_res_cursor.h"
#include "xe_sriov_pf_service.h"
#include "xe_ttm_vram_mgr.h"
#include "xe_vram_types.h"

#define PF_BAD_PAGES_RETRY_DELAY	HZ

static const char *status_to_string(u32 status)
{
	switch (status) {
	case GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED:
		return "retired";
	case GUC_RELAY_OFFLINE_PAGE_STATUS_PENDING:
		return "pending";
	case GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED:
		return "failed";
	case GUC_RELAY_OFFLINE_PAGE_STATUS_RESTORED:
		return "restored";
	default:
		return "<invalid>";
	}
}

static struct list_head *pf_bad_pages_list(struct xe_gt *gt, unsigned int vfid)
{
	return &gt->sriov.pf.vfs[vfid].bad_pages.list;
}

static struct xe_ttm_vram_mgr *pf_vram_mgr(struct xe_gt *gt)
{
	return &gt_to_tile(gt)->mem.vram->ttm;
}

static unsigned long pf_decay_interval(struct xe_gt *gt)
{
	return READ_ONCE(pf_vram_mgr(gt)->decay_interval_jiffies);
}

static void pf_arm_decay(struct xe_gt *gt)
{
	queue_delayed_work(gt_to_xe(gt)->sriov.wq, &gt->sriov.pf.workers.bad_pages_decay,
			   xe_ttm_vram_decay_gc_period(pf_vram_mgr(gt)));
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

static enum drm_ras_retired_page_status pf_ras_status(u32 status)
{
	switch (status) {
	case GUC_RELAY_OFFLINE_PAGE_STATUS_PENDING:
		return DRM_RAS_RETIRED_PAGE_STATUS_PENDING;
	case GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED:
		return DRM_RAS_RETIRED_PAGE_STATUS_FAILED;
	default:
		return DRM_RAS_RETIRED_PAGE_STATUS_RETIRED;
	}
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
	/* not retired until the VF knows about it */
	new->status = GUC_RELAY_OFFLINE_PAGE_STATUS_PENDING;
	new->last_seen = jiffies;

	page = pf_find_bad_page(gt, vfid, new->vf_pfn);
	if (page) {
		page->permanent = true;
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
 * @permanent: the page is already known to be permanently bad
 *
 * The PF never purges or reserves VF LMEM, it only records the page and
 * reports it to the owning VF, which retires the page on its own. Unless
 * @permanent, the page is restored to the VF if it is not reported again
 * within the soft-offline decay interval.
 *
 * This function can only be called on PF.
 *
 * Return: 0 if the page was recorded for the first time, -EEXIST if the page
 * was already recorded, -ENOENT if @bo no longer backs any VF LMEM, or a
 * negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_add(struct xe_gt *gt, struct xe_bo *bo, u64 addr,
				 bool permanent)
{
	struct xe_gt_sriov_pf_bad_page *new;
	int err;

	xe_gt_assert(gt, IS_SRIOV_PF(gt_to_xe(gt)));
	xe_gt_assert(gt, xe_device_has_vram_page_offline(gt_to_xe(gt)));
	xe_gt_assert(gt, xe_gt_is_main_type(gt));

	new = kzalloc_obj(*new);
	if (!new)
		return -ENOMEM;
	new->permanent = permanent;

	scoped_guard(mutex, xe_gt_sriov_pf_master_mutex(gt))
		err = pf_add_bad_page(gt, bo, addr, new);

	if (err) {
		kfree(new);
		return err;
	}

	mod_delayed_work(gt_to_xe(gt)->sriov.wq, &gt->sriov.pf.workers.bad_pages, 0);
	if (!permanent && pf_decay_interval(gt))
		pf_arm_decay(gt);

	return 0;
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
		err = xe_ttm_vram_reserve_vf_page(gt_to_tile(gt), page->addr, page->permanent);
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
 * The VF retires the returned pages at init and reports only failures with
 * VF2PF_PAGE_OFFLINE_DONE, so they are considered retired and the VF is not
 * notified about them again.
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
		if (count < limit) {
			page->status = GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED;
			page->notified = true;
			pfns[count++] = page->vf_pfn;
		} else {
			left++;
		}
	}

	*remaining = left;
	return count;
}

/* See PF2VF_OFFLINE_PAGE for the statuses the VF may reply with. */
static bool pf_is_valid_offline_status(u32 flags, u32 status)
{
	switch (status) {
	case GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED:
	case GUC_RELAY_OFFLINE_PAGE_STATUS_PENDING:
		return flags == PF2VF_OFFLINE_PAGE_FLAG_RESERVE;
	case GUC_RELAY_OFFLINE_PAGE_STATUS_RESTORED:
		return flags == PF2VF_OFFLINE_PAGE_FLAG_RESTORE;
	case GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED:
		return true;
	default:
		return false;
	}
}

/* Return: page status reported by the VF or a negative error code on failure. */
static int pf_send_offline_page(struct xe_gt *gt, unsigned int vfid, u32 vf_pfn, u32 flags,
				bool *sent)
{
	u32 request[PF2VF_OFFLINE_PAGE_REQUEST_MSG_LEN];
	u32 response[PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN];
	u32 status;
	int ret;

	lockdep_assert_held(xe_gt_sriov_pf_master_mutex(gt));

	if (sent)
		*sent = false;

	/* VF is not running or doesn't support it, it will query us at init */
	if (!xe_sriov_pf_service_is_negotiated(gt_to_xe(gt), vfid, 1, 1))
		return -ENOLINK;

	request[0] = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		     FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
		     FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION,
				GUC_RELAY_ACTION_PF2VF_OFFLINE_PAGE) |
		     FIELD_PREP(PF2VF_OFFLINE_PAGE_REQUEST_MSG_0_FLAGS, flags);
	request[1] = FIELD_PREP(PF2VF_OFFLINE_PAGE_REQUEST_MSG_1_VF_PFN, vf_pfn);

	ret = xe_guc_relay_send_to_vf_sent(&gt->uc.guc.relay, vfid,
					   request, ARRAY_SIZE(request),
					   response, ARRAY_SIZE(response), sent);
	if (ret < 0)
		return ret;
	if (ret != PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN)
		return -EPROTO;

	status = FIELD_GET(PF2VF_OFFLINE_PAGE_RESPONSE_MSG_0_STATUS, response[0]);
	if (!pf_is_valid_offline_status(flags, status))
		return -EPROTO;

	return status;
}

/* Return: true if the VF has to be notified again later. */
static bool pf_notify_vf(struct xe_gt *gt, unsigned int vfid)
{
	struct xe_gt_sriov_pf_bad_page *page;
	int ret;

	/* held while sending, so the VF LMEM can't be reprovisioned meanwhile */
	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	list_for_each_entry(page, pf_bad_pages_list(gt, vfid), link) {
		if (page->notified)
			continue;

		ret = pf_send_offline_page(gt, vfid, page->vf_pfn, PF2VF_OFFLINE_PAGE_FLAG_RESERVE,
					   NULL);
		if (ret == -ENOLINK) {
			/* the VF will query the page at its next init */
			page->notified = true;
			continue;
		}
		if (ret < 0) {
			xe_gt_sriov_dbg(gt, "Failed to notify VF%u about bad page %#x (%pe)\n",
					vfid, page->vf_pfn, ERR_PTR(ret));
			return true;
		}

		page->notified = true;
		page->status = ret;
		xe_gt_sriov_info(gt, "VF%u bad page %#x %s\n",
				 vfid, page->vf_pfn, status_to_string(ret));
	}

	return false;
}

static void pf_bad_pages_notify_func(struct work_struct *w)
{
	struct xe_gt *gt = container_of(to_delayed_work(w), typeof(*gt),
					sriov.pf.workers.bad_pages);
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);
	bool retry = false;

	guard(xe_pm_runtime)(gt_to_xe(gt));

	for (n = 1; n <= totalvfs; n++)
		retry |= pf_notify_vf(gt, n);

	/* e.g. the VF didn't reply in time or the GuC is being reset */
	if (retry)
		queue_delayed_work(gt_to_xe(gt)->sriov.wq, &gt->sriov.pf.workers.bad_pages,
				   PF_BAD_PAGES_RETRY_DELAY);
}

/* Return: true if there are soft-offlined pages left to restore later. */
static bool pf_restore_vf(struct xe_gt *gt, unsigned int vfid, unsigned long decay)
{
	struct xe_gt_sriov_pf_bad_page *page, *next;
	bool rearm = false;
	bool sent;
	int ret;

	/* held while sending, against the notify worker and LMEM reprovisioning */
	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	list_for_each_entry_safe(page, next, pf_bad_pages_list(gt, vfid), link) {
		if (page->permanent)
			continue;
		if (time_before(jiffies, page->last_seen + decay)) {
			rearm = true;
			continue;
		}

		/* only a running VF that knows about the page holds it */
		ret = -ENOLINK;
		sent = false;
		if (page->notified)
			ret = pf_send_offline_page(gt, vfid, page->vf_pfn,
						   PF2VF_OFFLINE_PAGE_FLAG_RESTORE, &sent);
		if (ret != -ENOLINK && !sent) {
			xe_gt_sriov_dbg(gt, "Failed to send restore of VF%u bad page %#x (%pe)\n",
					vfid, page->vf_pfn, ERR_PTR(ret));
			rearm = true;
			continue;
		}

		/* the reply, or its absence, doesn't change the PF tracking */
		xe_gt_sriov_info(gt, "VF%u bad page %#x decayed, restore %s\n", vfid, page->vf_pfn,
				 ret == -ENOLINK ? "not needed" :
				 ret < 0 ? "not acknowledged" : status_to_string(ret));
		list_del(&page->link);
		kfree(page);
	}

	return rearm;
}

static void pf_bad_pages_decay_func(struct work_struct *w)
{
	struct xe_gt *gt = container_of(to_delayed_work(w), typeof(*gt),
					sriov.pf.workers.bad_pages_decay);
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);
	unsigned long decay = pf_decay_interval(gt);
	bool rearm = false;

	if (!decay)
		return;

	guard(xe_pm_runtime)(gt_to_xe(gt));

	for (n = 1; n <= totalvfs; n++)
		rearm |= pf_restore_vf(gt, n, decay);

	if (rearm)
		pf_arm_decay(gt);
}

/**
 * xe_gt_sriov_pf_bad_pages_process_done() - Handle VF2PF_PAGE_OFFLINE_DONE.
 * @gt: the &xe_gt that received the event
 * @origin: VF number that sent the event
 * @msg: event message
 * @msg_len: length of the event message (in dwords)
 *
 * The event shall be relayed by the primary GuC of the tile. Only a pending
 * page can become retired, while any page can fail. The reported status is
 * used for telemetry only, as the VF is not trusted.
 *
 * This function can only be called on PF.
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_gt_sriov_pf_bad_pages_process_done(struct xe_gt *gt, u32 origin,
					  const u32 *msg, u32 msg_len)
{
	struct xe_gt_sriov_pf_bad_page *page;
	u32 status, vf_pfn;

	if (!xe_sriov_pf_service_is_negotiated(gt_to_xe(gt), origin, 1, 1))
		return -EACCES;

	if (unlikely(!xe_device_has_vram_page_offline(gt_to_xe(gt))))
		return -EOPNOTSUPP;

	if (unlikely(!xe_gt_is_main_type(gt)))
		return -EPROTO;

	if (unlikely(msg_len > VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_LEN))
		return -EMSGSIZE;
	if (unlikely(msg_len < VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_LEN))
		return -EPROTO;

	status = FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_0_STATUS, msg[0]);
	vf_pfn = FIELD_GET(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_1_VF_PFN, msg[1]);

	if (status != GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED &&
	    status != GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED)
		return -EPROTO;

	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	page = pf_find_bad_page(gt, origin, vf_pfn);
	if (!page) {
		xe_gt_sriov_dbg(gt, "VF%u reported unknown bad page %#x\n",
				origin, vf_pfn);
		return 0;
	}

	if (status == GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED &&
	    page->status != GUC_RELAY_OFFLINE_PAGE_STATUS_PENDING)
		return 0;

	page->status = status;
	xe_gt_sriov_info(gt, "VF%u bad page %#x %s\n",
			 origin, vf_pfn, status_to_string(status));

	return 0;
}

/**
 * xe_gt_sriov_pf_bad_pages_walk() - Walk the bad pages tracked in VF LMEM.
 * @gt: the primary &xe_gt of the tile
 * @dpa_base: device physical address of the tile's VRAM region
 * @fn: callback invoked for each page, with its last known retirement status
 * @arg: argument passed to @fn
 *
 * The pages are reported in PAGE_SIZE units, like the pages offlined by the PF.
 *
 * This function can only be called on PF, without the VRAM manager lock held.
 *
 * Return: 0 on success or the first error returned by @fn.
 */
int xe_gt_sriov_pf_bad_pages_walk(struct xe_gt *gt, u64 dpa_base,
				  xe_gt_sriov_pf_bad_page_fn fn, void *arg)
{
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);
	struct xe_gt_sriov_pf_bad_page *page;
	int err;

	guard(mutex)(xe_gt_sriov_pf_master_mutex(gt));

	for (n = 1; n <= totalvfs; n++) {
		list_for_each_entry(page, pf_bad_pages_list(gt, n), link) {
			err = fn(arg, dpa_base + ALIGN_DOWN(page->addr, PAGE_SIZE), PAGE_SIZE,
				 pf_ras_status(page->status));
			if (err)
				return err;
		}
	}

	return 0;
}

static void pf_bad_pages_fini(struct drm_device *drm, void *arg)
{
	struct xe_gt *gt = arg;
	unsigned int n, totalvfs = xe_gt_sriov_pf_get_totalvfs(gt);

	/* pf_fini_workers() is not registered yet if the probe fails early */
	xe_gt_sriov_pf_bad_pages_stop(gt);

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

	INIT_DELAYED_WORK(&gt->sriov.pf.workers.bad_pages, pf_bad_pages_notify_func);
	INIT_DELAYED_WORK(&gt->sriov.pf.workers.bad_pages_decay, pf_bad_pages_decay_func);

	return drmm_add_action_or_reset(&gt_to_xe(gt)->drm, pf_bad_pages_fini, gt);
}

/**
 * xe_gt_sriov_pf_bad_pages_stop() - Stop the VF bad pages workers.
 * @gt: the &xe_gt
 *
 * This function can only be called on PF.
 */
void xe_gt_sriov_pf_bad_pages_stop(struct xe_gt *gt)
{
	disable_delayed_work_sync(&gt->sriov.pf.workers.bad_pages);
	disable_delayed_work_sync(&gt->sriov.pf.workers.bad_pages_decay);
}
