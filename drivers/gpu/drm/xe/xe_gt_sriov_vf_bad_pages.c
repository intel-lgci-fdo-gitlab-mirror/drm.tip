// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/bitfield.h>

#include <drm/drm_drv.h>

#include "abi/guc_relay_actions_abi.h"

#include "xe_assert.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_gt.h"
#include "xe_gt_sriov_printk.h"
#include "xe_gt_sriov_vf.h"
#include "xe_gt_sriov_vf_bad_pages.h"
#include "xe_guc_relay.h"
#include "xe_sriov.h"
#include "xe_sriov_vf.h"
#include "xe_tile_sriov_printk.h"
#include "xe_ttm_vram_mgr.h"
#include "xe_vram_types.h"

static bool vf_is_valid_pfn(struct xe_tile *tile, u32 pfn)
{
	return ((u64)pfn << XE_PTE_SHIFT) < tile->mem.vram->usable_size;
}

/* Return: 0 on success, also if the page was already reserved, or a negative error code. */
static int vf_reserve_bad_page(struct xe_tile *tile, u32 pfn)
{
	struct xe_vram_region *vram = tile->mem.vram;
	u64 offset = (u64)pfn << XE_PTE_SHIFT;
	int err;

	xe_tile_assert(tile, vf_is_valid_pfn(tile, pfn));
	xe_tile_sriov_dbg_verbose(tile, "Reserving bad page %#x\n", pfn);

	err = xe_ttm_vram_handle_addr_fault(tile_to_xe(tile),
					    vram->dpa_base + ALIGN_DOWN(offset, PAGE_SIZE), true);
	if (!err || err == -EEXIST)
		return 0;

	/*
	 * TODO: on -EIO or -ENOMEM trigger VF reset and reserve the known
	 * bad pages on reinit, before any allocation
	 */
	xe_tile_sriov_notice(tile, "Failed to reserve bad page %#x (%pe)\n",
			     pfn, ERR_PTR(err));
	return err;
}

/* Return: 0 on success, also if the page was not reserved, or a negative error code. */
static int vf_restore_bad_page(struct xe_tile *tile, u32 pfn)
{
	struct xe_vram_region *vram = tile->mem.vram;
	u64 offset = (u64)pfn << XE_PTE_SHIFT;
	int err;

	xe_tile_assert(tile, vf_is_valid_pfn(tile, pfn));
	xe_tile_sriov_dbg_verbose(tile, "Restoring bad page %#x\n", pfn);

	err = xe_ttm_vram_restore_page(tile_to_xe(tile),
				       vram->dpa_base + ALIGN_DOWN(offset, PAGE_SIZE));
	if (unlikely(err))
		xe_tile_sriov_notice(tile, "Failed to restore bad page %#x (%pe)\n",
				     pfn, ERR_PTR(err));
	return err;
}

/* Return: 0 on success or a negative error code on failure. */
static int vf_send_page_offline_done(struct xe_gt *gt, u32 pfn, u32 status)
{
	u32 msg[VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_LEN];

	xe_gt_assert(gt, IS_SRIOV_VF(gt_to_xe(gt)));

	/* this is part of the 1.1 PF/VF ABI */
	if (!xe_sriov_vf_is_negotiated(gt_to_xe(gt), 1, 1))
		return -ENOPKG;

	msg[0] = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		 FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_EVENT) |
		 FIELD_PREP(GUC_HXG_EVENT_MSG_0_ACTION,
			    GUC_RELAY_ACTION_VF2PF_PAGE_OFFLINE_DONE) |
		 FIELD_PREP(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_0_STATUS, status);
	msg[1] = FIELD_PREP(VF2PF_PAGE_OFFLINE_DONE_EVENT_MSG_1_VF_PFN, pfn);

	return xe_guc_relay_send_to_pf(&gt->uc.guc.relay, msg, ARRAY_SIZE(msg), NULL, 0);
}

static void vf_report_page_offline_done(struct xe_gt *gt, u32 pfn, u32 status)
{
	int err;

	xe_gt_assert(gt, xe_gt_is_main_type(gt));

	err = vf_send_page_offline_done(gt, pfn, status);
	if (unlikely(err))
		xe_gt_sriov_notice(gt, "Failed to report page %#x status %u (%pe)\n",
				   pfn, status, ERR_PTR(err));
}

/* Return: 0 on success or a negative error code on failure. */
static int vf_query_and_reserve_bad_pages(struct xe_gt *gt)
{
	struct xe_tile *tile = gt_to_tile(gt);
	u64 max_pages = tile->mem.vram->usable_size >> XE_PTE_SHIFT;
	u64 next;
	u32 request[VF2PF_QUERY_BAD_PAGES_REQUEST_MSG_LEN];
	u32 response[VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_MIN_LEN + 32];
	u32 limit = ARRAY_SIZE(response) - VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_MIN_LEN;
	u32 *pfns = response + VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_MIN_LEN;
	u32 count, remaining, num, i;
	u32 start = 0;
	int ret, err;

	xe_gt_assert(gt, IS_SRIOV_VF(gt_to_xe(gt)));
	xe_gt_assert(gt, limit);

	/* this is part of the 1.1 PF/VF ABI */
	if (!xe_sriov_vf_is_negotiated(gt_to_xe(gt), 1, 1))
		return -ENOPKG;

	request[0] = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		     FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
		     FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION,
				GUC_RELAY_ACTION_VF2PF_QUERY_BAD_PAGES) |
		     FIELD_PREP(VF2PF_QUERY_BAD_PAGES_REQUEST_MSG_0_LIMIT, limit);

repeat:
	request[1] = FIELD_PREP(VF2PF_QUERY_BAD_PAGES_REQUEST_MSG_1_START, start);
	ret = xe_guc_relay_send_to_pf(&gt->uc.guc.relay,
				      request, ARRAY_SIZE(request),
				      response, ARRAY_SIZE(response));
	if (unlikely(ret < 0))
		return ret;

	if (unlikely(ret < VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_MIN_LEN))
		return -EPROTO;

	num = ret - VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_MIN_LEN;
	count = FIELD_GET(VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_0_COUNT, response[0]);
	remaining = FIELD_GET(VF2PF_QUERY_BAD_PAGES_RESPONSE_MSG_1_REMAINING, response[1]);

	xe_gt_sriov_dbg_verbose(gt, "bad pages count=%u start=%u remaining=%u\n",
				count, start, remaining);

	if (unlikely(count != num))
		return -EPROTO;

	for (i = 0, next = start; i < num; i++) {
		if (unlikely(!vf_is_valid_pfn(tile, pfns[i])))
			return -ERANGE;
		/* PFNs must be ascending and not lower than START */
		if (unlikely(pfns[i] < next))
			return -EPROTO;
		next = (u64)pfns[i] + 1;
	}

	if (unlikely(next + remaining > max_pages))
		return -EPROTO;

	for (i = 0; i < num; i++) {
		err = vf_reserve_bad_page(tile, pfns[i]);
		if (err)
			vf_report_page_offline_done(gt, pfns[i],
						    GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED);
	}

	if (remaining) {
		/* PF must make progress, otherwise we would loop forever */
		if (unlikely(!num))
			return -EPROTO;
		start = next;
		goto repeat;
	}

	return 0;
}

/**
 * xe_gt_sriov_vf_bad_pages_query_and_reserve() - Query and reserve bad LMEM pages.
 * @gt: the &xe_gt
 *
 * Query the PF for the bad pages of the VF's LMEM on the tile associated with
 * the @gt and reserve them in the VRAM manager to prevent the VF from
 * allocating them. This is best effort, any failure is only logged.
 *
 * This function is for VF use only.
 */
void xe_gt_sriov_vf_bad_pages_query_and_reserve(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);
	int err;

	if (!xe_device_has_vram_page_offline(xe) || !xe_gt_is_main_type(gt))
		return;

	err = vf_query_and_reserve_bad_pages(gt);
	if (err == -ENOPKG)
		xe_gt_sriov_dbg(gt, "Bad pages query not supported by negotiated VF/PF ABI\n");
	else if (unlikely(err))
		xe_gt_sriov_err(gt, "Failed to query bad pages (%pe), continuing without it\n",
				ERR_PTR(err));
}

/**
 * xe_gt_sriov_vf_bad_pages_process_request() - Handle PF2VF_OFFLINE_PAGE.
 * @gt: the &xe_gt that received the request
 * @msg: the PF2VF_OFFLINE_PAGE request message
 * @msg_len: length of the request message (in dwords)
 * @response: placeholder for the response message
 * @resp_size: length of the response message buffer (in dwords)
 *
 * Depending on the request flags, either reserve the bad page reported by the
 * PF and reply with the page retirement status, or release the page and reply
 * with the page restore status.
 *
 * This function is for VF use only.
 *
 * Return: length of the response message or a negative error code on failure.
 */
int xe_gt_sriov_vf_bad_pages_process_request(struct xe_gt *gt, const u32 *msg, u32 msg_len,
					     u32 *response, u32 resp_size)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 status;
	u32 flags;
	u32 pfn;
	int err;
	int idx;

	/* this action is available from ABI 1.1 */
	if (!xe_sriov_vf_is_negotiated(xe, 1, 1))
		return -EACCES;

	if (unlikely(!xe_device_has_vram_page_offline(xe)))
		return -EOPNOTSUPP;

	if (unlikely(!xe_gt_is_main_type(gt)))
		return -EPROTO;

	if (unlikely(msg_len > PF2VF_OFFLINE_PAGE_REQUEST_MSG_LEN))
		return -EMSGSIZE;
	if (unlikely(msg_len < PF2VF_OFFLINE_PAGE_REQUEST_MSG_LEN))
		return -EPROTO;
	if (unlikely(resp_size < PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN))
		return -EINVAL;

	flags = FIELD_GET(PF2VF_OFFLINE_PAGE_REQUEST_MSG_0_FLAGS, msg[0]);
	if (unlikely(flags & ~(PF2VF_OFFLINE_PAGE_FLAG_RESERVE |
			       PF2VF_OFFLINE_PAGE_FLAG_RESTORE)))
		return -EPFNOSUPPORT;
	if (unlikely(flags != PF2VF_OFFLINE_PAGE_FLAG_RESERVE &&
		     flags != PF2VF_OFFLINE_PAGE_FLAG_RESTORE))
		return -EPROTO;

	pfn = FIELD_GET(PF2VF_OFFLINE_PAGE_REQUEST_MSG_1_VF_PFN, msg[1]);
	if (unlikely(!vf_is_valid_pfn(gt_to_tile(gt), pfn)))
		return -ERANGE;

	if (!drm_dev_enter(&xe->drm, &idx))
		return -ENODEV;

	if (flags == PF2VF_OFFLINE_PAGE_FLAG_RESERVE) {
		err = vf_reserve_bad_page(gt_to_tile(gt), pfn);
		status = err ? GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED :
			       GUC_RELAY_OFFLINE_PAGE_STATUS_RETIRED;
	} else {
		err = vf_restore_bad_page(gt_to_tile(gt), pfn);
		status = err ? GUC_RELAY_OFFLINE_PAGE_STATUS_FAILED :
			       GUC_RELAY_OFFLINE_PAGE_STATUS_RESTORED;
	}

	drm_dev_exit(idx);

	response[0] = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		      FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_RESPONSE_SUCCESS) |
		      FIELD_PREP(PF2VF_OFFLINE_PAGE_RESPONSE_MSG_0_STATUS, status);

	return PF2VF_OFFLINE_PAGE_RESPONSE_MSG_LEN;
}
