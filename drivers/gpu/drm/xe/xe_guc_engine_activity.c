// SPDX-License-Identifier: MIT
/*
 * Copyright © 2025 Intel Corporation
 */

#include <drm/drm_managed.h>

#include "abi/guc_actions_abi.h"
#include "regs/xe_gt_regs.h"

#include "xe_bo.h"
#include "xe_force_wake.h"
#include "xe_gt_printk.h"
#include "xe_guc.h"
#include "xe_guc_engine_activity.h"
#include "xe_guc_ct.h"
#include "xe_hw_engine.h"
#include "xe_map.h"
#include "xe_mmio.h"
#include "xe_sriov_pf_helpers.h"
#include "xe_trace_guc.h"

#define TOTAL_QUANTA 0x8000

/*
 * With no VFs, function 0 reads the device-wide buffer. With VFs enabled, it
 * reads the PF entry of the function buffer. These are independent counters, so
 * each source has its own software cache. Always select buffer and cache with
 * this helper, under engine_activity->lock.
 */
static bool use_device_source(struct xe_guc_engine_activity *engine_activity,
			      unsigned int index)
{
	return !index && !engine_activity->num_functions;
}

static struct iosys_map engine_activity_map(struct xe_guc *guc, struct xe_hw_engine *hwe,
					    unsigned int index)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct engine_activity_buffer *buffer;
	u16 guc_class = xe_hwe_to_guc_class(hwe);
	u16 guc_logical_instance = xe_hwe_guc_logical_instance(hwe);
	size_t offset;

	if (use_device_source(engine_activity, index)) {
		buffer = &engine_activity->device_buffer;
		offset = 0;
	} else {
		buffer = &engine_activity->function_buffer;
		offset = sizeof(struct guc_engine_activity_data) * index;
	}

	offset += offsetof(struct guc_engine_activity_data,
			  engine_activity[guc_class][guc_logical_instance]);

	return IOSYS_MAP_INIT_OFFSET(&buffer->activity_bo->vmap, offset);
}

static struct iosys_map engine_metadata_map(struct xe_guc *guc,
					    unsigned int index)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct engine_activity_buffer *buffer;
	size_t offset;

	if (use_device_source(engine_activity, index)) {
		buffer = &engine_activity->device_buffer;
		offset = 0;
	} else {
		buffer = &engine_activity->function_buffer;
		offset = sizeof(struct guc_engine_activity_metadata) * index;
	}

	return IOSYS_MAP_INIT_OFFSET(&buffer->metadata_bo->vmap, offset);
}

static int allocate_engine_activity_group(struct xe_guc *guc)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct xe_device *xe = guc_to_xe(guc);
	u32 num_activity_group, num_groups;

	/*
	 * An additional activity group is allocated for PF
	 */
	num_activity_group = IS_SRIOV_PF(xe) ? xe_sriov_pf_get_totalvfs(xe) + 1 : 1;

	/*
	 * On a PF one more trailing group holds the device-wide source, independent
	 * of the function ones. Otherwise group 0 is only ever used for it.
	 */
	num_groups = IS_SRIOV_PF(xe) ? num_activity_group + 1 : 1;

	engine_activity->eag  = drmm_kcalloc(&xe->drm, num_groups,
					     sizeof(struct engine_activity_group), GFP_KERNEL);

	if (!engine_activity->eag)
		return -ENOMEM;

	engine_activity->num_activity_group = num_activity_group;
	engine_activity->device_eag = &engine_activity->eag[num_groups - 1];

	return 0;
}

static int allocate_engine_activity_buffers(struct xe_guc *guc,
					    struct engine_activity_buffer *buffer,
					    int count)
{
	u32 metadata_size = sizeof(struct guc_engine_activity_metadata) * count;
	u32 size = sizeof(struct guc_engine_activity_data) * count;
	struct xe_gt *gt = guc_to_gt(guc);
	struct xe_tile *tile = gt_to_tile(gt);
	struct xe_bo *bo, *metadata_bo;

	metadata_bo = xe_bo_create_pin_map_novm(gt_to_xe(gt), tile, PAGE_ALIGN(metadata_size),
						ttm_bo_type_kernel, XE_BO_FLAG_SYSTEM |
						XE_BO_FLAG_GGTT | XE_BO_FLAG_GGTT_INVALIDATE |
						xe_guc_bo_wa_flags(gt),
						false);

	if (IS_ERR(metadata_bo))
		return PTR_ERR(metadata_bo);

	bo = xe_bo_create_pin_map_novm(gt_to_xe(gt), tile, PAGE_ALIGN(size),
				       ttm_bo_type_kernel, XE_BO_FLAG_VRAM_IF_DGFX(tile) |
				       XE_BO_FLAG_GGTT | XE_BO_FLAG_GGTT_INVALIDATE |
				       xe_guc_bo_wa_flags(gt), false);

	if (IS_ERR(bo)) {
		xe_bo_unpin_map_no_vm(metadata_bo);
		return PTR_ERR(bo);
	}

	buffer->metadata_bo = metadata_bo;
	buffer->activity_bo = bo;
	return 0;
}

static void free_engine_activity_buffers(struct engine_activity_buffer *buffer)
{
	xe_bo_unpin_map_no_vm(buffer->metadata_bo);
	xe_bo_unpin_map_no_vm(buffer->activity_bo);
}

static bool is_engine_activity_supported(struct xe_guc *guc)
{
	struct xe_uc_fw_version *version = &guc->fw.versions.found[XE_UC_FW_VER_COMPATIBILITY];
	struct xe_uc_fw_version required = { .major = 1, .minor = 14, .patch = 1 };
	struct xe_gt *gt = guc_to_gt(guc);

	if (IS_SRIOV_VF(gt_to_xe(gt))) {
		xe_gt_info(gt, "engine activity stats not supported on VFs\n");
		return false;
	}

	/* engine activity stats is supported from GuC interface version (1.14.1) */
	if (GUC_SUBMIT_VER(guc) < MAKE_GUC_VER_STRUCT(required)) {
		xe_gt_info(gt,
			   "engine activity stats unsupported in GuC interface v%u.%u.%u, need v%u.%u.%u or higher\n",
			   version->major, version->minor, version->patch, required.major,
			   required.minor, required.patch);
		return false;
	}

	return true;
}

static struct engine_activity_group *
engine_activity_group(struct xe_guc_engine_activity *engine_activity, unsigned int index)
{
	return use_device_source(engine_activity, index) ?
		engine_activity->device_eag : &engine_activity->eag[index];
}

static struct engine_activity *engine_activity_get(struct engine_activity_group *eag,
						   struct xe_hw_engine *hwe)
{
	u16 guc_class = xe_hwe_to_guc_class(hwe);
	u16 guc_logical_instance = xe_hwe_guc_logical_instance(hwe);

	return &eag->engine[guc_class][guc_logical_instance];
}

static struct engine_activity *hw_engine_to_engine_activity(struct xe_hw_engine *hwe,
							    unsigned int index)
{
	struct engine_activity_group *eag =
		engine_activity_group(&hwe->gt->uc.guc.engine_activity, index);

	return engine_activity_get(eag, hwe);
}

static u64 cpu_ns_to_guc_tsc_tick(ktime_t ns, u32 freq)
{
	return mul_u64_u32_div(ns, freq, NSEC_PER_SEC);
}

#define read_engine_activity_record(xe_, map_, field_) \
	xe_map_rd_field(xe_, map_, 0, struct guc_engine_activity, field_)

#define read_metadata_record(xe_, map_, field_) \
	xe_map_rd_field(xe_, map_, 0, struct guc_engine_activity_metadata, field_)

static u64 get_engine_active_ticks(struct xe_guc *guc, struct xe_hw_engine *hwe,
				   unsigned int index)
{
	struct engine_activity *ea = hw_engine_to_engine_activity(hwe, index);
	struct guc_engine_activity *cached_activity = &ea->activity;
	struct guc_engine_activity_metadata *cached_metadata = &ea->metadata;
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct iosys_map activity_map, metadata_map;
	struct xe_device *xe =  guc_to_xe(guc);
	struct xe_gt *gt = guc_to_gt(guc);
	u32 last_update_tick, global_change_num;
	u64 active_ticks, gpm_ts;
	u16 change_num;

	activity_map = engine_activity_map(guc, hwe, index);
	metadata_map = engine_metadata_map(guc, index);
	global_change_num = read_metadata_record(xe, &metadata_map, global_change_num);

	/* GuC has not initialized activity data yet, return 0 */
	if (!global_change_num)
		goto update;

	if (global_change_num == cached_metadata->global_change_num)
		goto update;

	cached_metadata->global_change_num = global_change_num;
	change_num = read_engine_activity_record(xe, &activity_map, change_num);

	if (!change_num || change_num == cached_activity->change_num)
		goto update;

	/* read engine activity values */
	last_update_tick = read_engine_activity_record(xe, &activity_map, last_update_tick);
	active_ticks = read_engine_activity_record(xe, &activity_map, active_ticks);

	/* activity calculations */
	ea->running = !!last_update_tick;
	ea->total += active_ticks - cached_activity->active_ticks;
	ea->active = 0;

	/* cache the counter */
	cached_activity->change_num = change_num;
	cached_activity->last_update_tick = last_update_tick;
	cached_activity->active_ticks = active_ticks;

update:
	if (ea->running) {
		gpm_ts = xe_mmio_read64_2x32(&gt->mmio, MISC_STATUS_0) >>
			 engine_activity->gpm_timestamp_shift;
		ea->active = lower_32_bits(gpm_ts) - cached_activity->last_update_tick;
	}

	trace_xe_guc_engine_activity(xe, ea, hwe->name, hwe->instance);

	return ea->total + ea->active;
}

static u64 get_engine_total_ticks(struct xe_guc *guc, struct xe_hw_engine *hwe, unsigned int index)
{
	struct engine_activity *ea = hw_engine_to_engine_activity(hwe, index);
	struct guc_engine_activity_metadata *cached_metadata = &ea->metadata;
	struct guc_engine_activity *cached_activity = &ea->activity;
	struct iosys_map activity_map, metadata_map;
	struct xe_device *xe = guc_to_xe(guc);
	ktime_t now, cpu_delta;
	u64 numerator;
	u16 quanta_ratio;

	activity_map = engine_activity_map(guc, hwe, index);
	metadata_map = engine_metadata_map(guc, index);

	if (!cached_metadata->guc_tsc_frequency_hz)
		cached_metadata->guc_tsc_frequency_hz = read_metadata_record(xe, &metadata_map,
									     guc_tsc_frequency_hz);

	quanta_ratio = read_engine_activity_record(xe, &activity_map, quanta_ratio);
	cached_activity->quanta_ratio = quanta_ratio;

	/* Total ticks calculations */
	now = ktime_get();
	cpu_delta = now - ea->last_cpu_ts;
	ea->last_cpu_ts = now;
	numerator = (ea->quanta_remainder_ns + cpu_delta) * cached_activity->quanta_ratio;
	ea->quanta_ns += numerator / TOTAL_QUANTA;
	ea->quanta_remainder_ns = numerator % TOTAL_QUANTA;
	ea->quanta = cpu_ns_to_guc_tsc_tick(ea->quanta_ns, cached_metadata->guc_tsc_frequency_hz);

	trace_xe_guc_engine_activity(xe, ea, hwe->name, hwe->instance);

	return ea->quanta;
}

static int enable_engine_activity_stats(struct xe_guc *guc)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct engine_activity_buffer *buffer = &engine_activity->device_buffer;
	u32 action[] = {
		XE_GUC_ACTION_SET_DEVICE_ENGINE_ACTIVITY_BUFFER,
		xe_bo_ggtt_addr(buffer->metadata_bo),
		0,
		xe_bo_ggtt_addr(buffer->activity_bo),
		0,
	};

	/* Blocking here to ensure the buffers are ready before reading them */
	return xe_guc_ct_send_block(&guc->ct, action, ARRAY_SIZE(action));
}

static int enable_function_engine_activity_stats(struct xe_guc *guc, u32 num_functions)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	u32 metadata_ggtt_addr = 0, ggtt_addr = 0;
	struct engine_activity_buffer *buffer = &engine_activity->function_buffer;
	u32 action[6];
	int len = 0;

	if (num_functions) {
		metadata_ggtt_addr = xe_bo_ggtt_addr(buffer->metadata_bo);
		ggtt_addr = xe_bo_ggtt_addr(buffer->activity_bo);
	}

	action[len++] = XE_GUC_ACTION_SET_FUNCTION_ENGINE_ACTIVITY_BUFFER;
	action[len++] = num_functions;
	action[len++] = metadata_ggtt_addr;
	action[len++] = 0;
	action[len++] = ggtt_addr;
	action[len++] = 0;

	/* Blocking here to ensure the buffers are ready before reading them */
	return xe_guc_ct_send_block(&guc->ct, action, ARRAY_SIZE(action));
}

static void engine_activity_set_cpu_ts(struct xe_guc *guc, struct engine_activity_group *eag)
{
	struct xe_hw_engine *hwe;
	enum xe_hw_engine_id id;
	ktime_t now = ktime_get();

	for_each_hw_engine(hwe, guc_to_gt(guc), id)
		engine_activity_get(eag, hwe)->last_cpu_ts = now;
}

/*
 * A newly registered function buffer is a new counter epoch: drop everything
 * cached from the previous one, otherwise stale change numbers can suppress
 * updates and stale counters produce bogus deltas. What was already reported
 * (the in-flight estimate included) is folded into the software accumulators,
 * which are kept so they stay monotonic.
 */
static void engine_activity_reset(struct engine_activity *ea, ktime_t now)
{
	u32 tsc_freq_hz = ea->metadata.guc_tsc_frequency_hz;

	ea->total += ea->active;
	ea->active = 0;
	ea->running = false;
	ea->quanta_remainder_ns = 0;
	ea->last_cpu_ts = now;
	memset(&ea->activity, 0, sizeof(ea->activity));
	memset(&ea->metadata, 0, sizeof(ea->metadata));

	/* The TSC frequency is a device constant, the quanta depend on it */
	ea->metadata.guc_tsc_frequency_hz = tsc_freq_hz;
}

static void engine_activity_reset_function_caches(struct xe_guc *guc, unsigned int count)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct xe_hw_engine *hwe;
	enum xe_hw_engine_id id;
	ktime_t now = ktime_get();
	unsigned int n;

	for_each_hw_engine(hwe, guc_to_gt(guc), id)
		for (n = 0; n < count; n++)
			engine_activity_reset(engine_activity_get(&engine_activity->eag[n], hwe),
					      now);
}

static u32 gpm_timestamp_shift(struct xe_gt *gt)
{
	u32 reg;

	reg = xe_mmio_read32(&gt->mmio, RPM_CONFIG0);

	return 3 - REG_FIELD_GET(RPM_CONFIG0_CTC_SHIFT_PARAMETER_MASK, reg);
}

static bool is_function_valid(struct xe_guc *guc, unsigned int fn_id)
{
	struct xe_device *xe = guc_to_xe(guc);
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;

	if (!IS_SRIOV_PF(xe) && fn_id)
		return false;

	if (fn_id >= engine_activity->num_activity_group)
		return false;

	return true;
}

/* VFs beyond the registered functions have no entry in the function buffer */
static bool function_inactive(struct xe_guc_engine_activity *engine_activity, unsigned int fn_id)
{
	return fn_id && fn_id >= engine_activity->num_functions;
}

static int engine_activity_disable_function_stats(struct xe_guc *guc)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct engine_activity_buffer *buffer = &engine_activity->function_buffer;
	unsigned long flags;
	int ret;

	if (!engine_activity->num_functions)
		return 0;

	ret = enable_function_engine_activity_stats(guc, 0);
	if (ret)
		return ret;

	/* Unpublish before freeing: readers map the buffers only under the lock */
	raw_spin_lock_irqsave(&engine_activity->lock, flags);
	engine_activity->num_functions = 0;
	engine_activity_set_cpu_ts(guc, engine_activity->device_eag);
	raw_spin_unlock_irqrestore(&engine_activity->lock, flags);

	free_engine_activity_buffers(buffer);

	return 0;
}

static int engine_activity_enable_function_stats(struct xe_guc *guc, int num_vfs)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct engine_activity_buffer *buffer = &engine_activity->function_buffer;
	unsigned int num_functions;
	unsigned long flags;
	int ret;

	if (!num_vfs)
		return 0;

	if (engine_activity->num_functions)
		return -EBUSY;

	/* This includes 1 PF and num_vfs */
	num_functions = num_vfs + 1;

	ret = allocate_engine_activity_buffers(guc, buffer, num_functions);
	if (ret)
		return ret;

	ret = enable_function_engine_activity_stats(guc, num_functions);
	if (ret) {
		free_engine_activity_buffers(buffer);
		return ret;
	}

	/* Start a fresh epoch for all functions, then publish the buffer */
	raw_spin_lock_irqsave(&engine_activity->lock, flags);
	engine_activity_reset_function_caches(guc, num_functions);
	engine_activity->num_functions = num_functions;
	raw_spin_unlock_irqrestore(&engine_activity->lock, flags);

	return 0;
}

/**
 * xe_guc_engine_activity_active_ticks - Get engine active ticks
 * @guc: The GuC object
 * @hwe: The hw_engine object
 * @fn_id: function id to report on
 *
 * Return: accumulated ticks @hwe was active since engine activity stats were enabled.
 */
u64 xe_guc_engine_activity_active_ticks(struct xe_guc *guc, struct xe_hw_engine *hwe,
					unsigned int fn_id)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	unsigned long flags;
	u64 ticks = 0;

	if (!xe_guc_engine_activity_supported(guc))
		return 0;

	raw_spin_lock_irqsave(&engine_activity->lock, flags);
	if (is_function_valid(guc, fn_id)) {
		if (function_inactive(engine_activity, fn_id)) {
			struct engine_activity *ea = hw_engine_to_engine_activity(hwe, fn_id);

			ticks = ea->total + ea->active;
		} else {
			ticks = get_engine_active_ticks(guc, hwe, fn_id);
		}
	}
	raw_spin_unlock_irqrestore(&engine_activity->lock, flags);

	return ticks;
}

/**
 * xe_guc_engine_activity_total_ticks - Get engine total ticks
 * @guc: The GuC object
 * @hwe: The hw_engine object
 * @fn_id: function id to report on
 *
 * Return: accumulated quanta of ticks allocated for the engine
 */
u64 xe_guc_engine_activity_total_ticks(struct xe_guc *guc, struct xe_hw_engine *hwe,
				       unsigned int fn_id)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	unsigned long flags;
	u64 ticks = 0;

	if (!xe_guc_engine_activity_supported(guc))
		return 0;

	raw_spin_lock_irqsave(&engine_activity->lock, flags);
	if (is_function_valid(guc, fn_id)) {
		if (function_inactive(engine_activity, fn_id))
			ticks = hw_engine_to_engine_activity(hwe, fn_id)->quanta;
		else
			ticks = get_engine_total_ticks(guc, hwe, fn_id);
	}
	raw_spin_unlock_irqrestore(&engine_activity->lock, flags);

	return ticks;
}

/**
 * xe_guc_engine_activity_supported - Check support for engine activity stats
 * @guc: The GuC object
 *
 * Engine activity stats is supported from GuC interface version (1.14.1)
 *
 * Return: true if engine activity stats supported, false otherwise
 */
bool xe_guc_engine_activity_supported(struct xe_guc *guc)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;

	return engine_activity->supported;
}

/**
 * xe_guc_engine_activity_function_stats - Enable/Disable per-function engine activity stats
 * @guc: The GuC object
 * @num_vfs: number of vfs
 * @enable: true to enable, false otherwise
 *
 * Return: 0 on success, negative error code otherwise
 */
int xe_guc_engine_activity_function_stats(struct xe_guc *guc, int num_vfs, bool enable)
{
	if (!xe_guc_engine_activity_supported(guc))
		return 0;

	if (enable)
		return engine_activity_enable_function_stats(guc, num_vfs);

	return engine_activity_disable_function_stats(guc);
}

/**
 * xe_guc_engine_activity_enable_stats - Enable engine activity stats
 * @guc: The GuC object
 *
 * Enable engine activity stats and set initial timestamps
 */
void xe_guc_engine_activity_enable_stats(struct xe_guc *guc)
{
	unsigned long flags;
	int ret;

	if (!xe_guc_engine_activity_supported(guc))
		return;

	ret = enable_engine_activity_stats(guc);
	if (ret) {
		xe_gt_err(guc_to_gt(guc), "failed to enable activity stats: %pe\n", ERR_PTR(ret));
	} else {
		raw_spin_lock_irqsave(&guc->engine_activity.lock, flags);
		engine_activity_set_cpu_ts(guc, guc->engine_activity.device_eag);
		raw_spin_unlock_irqrestore(&guc->engine_activity.lock, flags);
	}
}

static void engine_activity_fini(void *arg)
{
	struct xe_guc_engine_activity *engine_activity = arg;
	struct engine_activity_buffer *buffer = &engine_activity->device_buffer;

	free_engine_activity_buffers(buffer);
}

/**
 * xe_guc_engine_activity_init - Initialize the engine activity data
 * @guc: The GuC object
 *
 * Return: 0 on success, negative error code otherwise.
 */
int xe_guc_engine_activity_init(struct xe_guc *guc)
{
	struct xe_guc_engine_activity *engine_activity = &guc->engine_activity;
	struct xe_gt *gt = guc_to_gt(guc);
	int ret;

	raw_spin_lock_init(&engine_activity->lock);

	engine_activity->supported = is_engine_activity_supported(guc);
	if (!engine_activity->supported)
		return 0;

	ret = allocate_engine_activity_group(guc);
	if (ret) {
		xe_gt_err(gt, "failed to allocate engine activity group (%pe)\n", ERR_PTR(ret));
		return ret;
	}

	ret = allocate_engine_activity_buffers(guc, &engine_activity->device_buffer, 1);
	if (ret) {
		xe_gt_err(gt, "failed to allocate engine activity buffers (%pe)\n", ERR_PTR(ret));
		return ret;
	}

	engine_activity->gpm_timestamp_shift = gpm_timestamp_shift(gt);

	return devm_add_action_or_reset(gt_to_xe(gt)->drm.dev, engine_activity_fini,
					engine_activity);
}

#if IS_BUILTIN(CONFIG_DRM_XE_KUNIT_TEST)
#include "tests/xe_guc_engine_activity_kunit.c"
#endif
