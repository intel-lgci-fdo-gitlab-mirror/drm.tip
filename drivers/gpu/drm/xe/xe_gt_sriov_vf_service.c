// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/bitfield.h>

#include "abi/guc_relay_actions_abi.h"

#include "xe_assert.h"
#include "xe_device.h"
#include "xe_gt_sriov_printk.h"
#include "xe_gt_sriov_vf_bad_pages.h"
#include "xe_gt_sriov_vf_service.h"
#include "xe_sriov.h"

/**
 * xe_gt_sriov_vf_service_process_request() - Process GT level SR-IOV request message from the PF.
 * @gt: the &xe_gt that received the request
 * @msg: request message
 * @msg_len: length of the request message (in dwords)
 * @response: placeholder for the response message
 * @resp_size: length of the response message buffer (in dwords)
 *
 * This function processes `Relay Message`_ request from the PF.
 *
 * This function is for VF use only.
 *
 * Return: length of the response message or a negative error code on failure.
 */
int xe_gt_sriov_vf_service_process_request(struct xe_gt *gt, const u32 *msg, u32 msg_len,
					   u32 *response, u32 resp_size)
{
	u32 action, data __maybe_unused;
	int ret;

	xe_gt_assert(gt, IS_SRIOV_VF(gt_to_xe(gt)));
	xe_gt_assert(gt, msg_len >= GUC_HXG_MSG_MIN_LEN);
	xe_gt_assert(gt, FIELD_GET(GUC_HXG_MSG_0_TYPE, msg[0]) == GUC_HXG_TYPE_REQUEST);

	action = FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, msg[0]);
	data = FIELD_GET(GUC_HXG_REQUEST_MSG_0_DATA0, msg[0]);
	xe_gt_sriov_dbg_verbose(gt, "service action %#x:%u from PF\n", action, data);

	switch (action) {
	case GUC_RELAY_ACTION_PF2VF_OFFLINE_PAGE:
		ret = xe_gt_sriov_vf_bad_pages_process_request(gt, msg, msg_len,
							       response, resp_size);
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

	return ret;
}
