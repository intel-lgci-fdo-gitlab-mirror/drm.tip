// SPDX-License-Identifier: MIT
/*
 * Copyright © 2020-2022 Intel Corporation
 */

#include <kunit/test.h>
#include <kunit/visibility.h>

#include <linux/prandom.h>

#include <drm/drm_cache.h>

#include "tests/xe_kunit_helpers.h"
#include "tests/xe_pci_test.h"

#include "xe_migrate.h"
#include "xe_pat.h"
#include "xe_pci.h"
#include "xe_pm.h"
#include "xe_wa.h"

static bool sanity_fence_failed(struct xe_device *xe, struct dma_fence *fence,
				const char *str, struct kunit *test)
{
	long ret;

	if (IS_ERR(fence)) {
		KUNIT_FAIL(test, "Failed to create fence for %s: %li\n", str,
			   PTR_ERR(fence));
		return true;
	}
	if (!fence)
		return true;

	ret = dma_fence_wait_timeout(fence, false, 5 * HZ);
	if (ret <= 0) {
		KUNIT_FAIL(test, "Fence timed out for %s: %li\n", str, ret);
		return true;
	}

	return false;
}

static int run_sanity_job(struct xe_migrate *m, struct xe_device *xe,
			  struct xe_bb *bb, u32 second_idx, const char *str,
			  struct kunit *test)
{
	u64 batch_base = xe_migrate_batch_base(m, xe->info.has_usm);
	struct xe_sched_job *job = xe_bb_create_migration_job(m->q, bb,
							      batch_base,
							      second_idx);
	struct dma_fence *fence;

	if (IS_ERR(job)) {
		KUNIT_FAIL(test, "Failed to allocate fake pt: %li\n",
			   PTR_ERR(job));
		return PTR_ERR(job);
	}

	xe_sched_job_arm(job);
	fence = dma_fence_get(&job->drm.s_fence->finished);
	xe_sched_job_push(job);

	if (sanity_fence_failed(xe, fence, str, test))
		return -ETIMEDOUT;

	dma_fence_put(fence);
	kunit_info(test, "%s: Job completed\n", str);
	return 0;
}

#define check(_retval, _expected, str, _test)				\
	do { if ((_retval) != (_expected)) {				\
			KUNIT_FAIL(_test, "Sanity check failed: " str	\
				   " expected %llx, got %llx\n",	\
				   (u64)(_expected), (u64)(_retval));	\
		} } while (0)

static void test_copy(struct xe_migrate *m, struct xe_bo *bo,
		      struct kunit *test, u32 region, struct drm_exec *exec)
{
	struct xe_device *xe = tile_to_xe(m->tile);
	u64 retval, expected = 0;
	bool big = xe_bo_size(bo) >= SZ_2M;
	struct dma_fence *fence;
	const char *str = big ? "Copying big bo" : "Copying small bo";
	int err;

	struct xe_bo *remote = xe_bo_create_locked(xe, m->tile, NULL,
						   xe_bo_size(bo),
						   ttm_bo_type_kernel,
						   region |
						   XE_BO_FLAG_NEEDS_CPU_ACCESS |
						   XE_BO_FLAG_PINNED,
						   exec);
	if (IS_ERR(remote)) {
		KUNIT_FAIL(test, "Failed to allocate remote bo for %s: %pe\n",
			   str, remote);
		return;
	}

	err = xe_bo_validate(remote, NULL, false, exec);
	if (err) {
		KUNIT_FAIL(test, "Failed to validate system bo for %s: %i\n",
			   str, err);
		goto out_unlock;
	}

	err = xe_bo_vmap(remote);
	if (err) {
		KUNIT_FAIL(test, "Failed to vmap system bo for %s: %i\n",
			   str, err);
		goto out_unlock;
	}

	xe_map_memset(xe, &remote->vmap, 0, 0xd0, xe_bo_size(remote));
	fence = xe_migrate_clear(m, remote, remote->ttm.resource,
				 XE_MIGRATE_CLEAR_FLAG_FULL, false);
	if (!sanity_fence_failed(xe, fence, big ? "Clearing remote big bo" :
				 "Clearing remote small bo", test)) {
		retval = xe_map_rd(xe, &remote->vmap, 0, u64);
		check(retval, expected, "remote first offset should be cleared",
		      test);
		retval = xe_map_rd(xe, &remote->vmap, xe_bo_size(remote) - 8, u64);
		check(retval, expected, "remote last offset should be cleared",
		      test);
	}
	dma_fence_put(fence);

	/* Try to copy 0xc0 from remote to vram with 2MB or 64KiB/4KiB pages */
	xe_map_memset(xe, &remote->vmap, 0, 0xc0, xe_bo_size(remote));
	xe_map_memset(xe, &bo->vmap, 0, 0xd0, xe_bo_size(bo));

	expected = 0xc0c0c0c0c0c0c0c0;
	fence = xe_migrate_copy(m, remote, bo, remote->ttm.resource,
				bo->ttm.resource, false, false);
	if (!sanity_fence_failed(xe, fence, big ? "Copying big bo remote -> vram" :
				 "Copying small bo remote -> vram", test)) {
		retval = xe_map_rd(xe, &bo->vmap, 0, u64);
		check(retval, expected,
		      "remote -> vram bo first offset should be copied", test);
		retval = xe_map_rd(xe, &bo->vmap, xe_bo_size(bo) - 8, u64);
		check(retval, expected,
		      "remote -> vram bo offset should be copied", test);
	}
	dma_fence_put(fence);

	/* And other way around.. slightly hacky.. */
	xe_map_memset(xe, &remote->vmap, 0, 0xd0, xe_bo_size(remote));
	xe_map_memset(xe, &bo->vmap, 0, 0xc0, xe_bo_size(bo));

	fence = xe_migrate_copy(m, bo, remote, bo->ttm.resource,
				remote->ttm.resource, false, false);
	if (!sanity_fence_failed(xe, fence, big ? "Copying big bo vram -> remote" :
				 "Copying small bo vram -> remote", test)) {
		retval = xe_map_rd(xe, &remote->vmap, 0, u64);
		check(retval, expected,
		      "vram -> remote bo first offset should be copied", test);
		retval = xe_map_rd(xe, &remote->vmap, xe_bo_size(bo) - 8, u64);
		check(retval, expected,
		      "vram -> remote bo last offset should be copied", test);
	}
	dma_fence_put(fence);

	xe_bo_vunmap(remote);
out_unlock:
	xe_bo_unlock(remote);
	xe_bo_put(remote);
}

static void test_copy_sysmem(struct xe_migrate *m, struct xe_bo *bo,
			     struct drm_exec *exec, struct kunit *test)
{
	test_copy(m, bo, test, XE_BO_FLAG_SYSTEM, exec);
}

static void test_copy_vram(struct xe_migrate *m, struct xe_bo *bo,
			   struct drm_exec *exec, struct kunit *test)
{
	u32 region;

	if (bo->ttm.resource->mem_type == XE_PL_SYSTEM)
		return;

	if (bo->ttm.resource->mem_type == XE_PL_VRAM0)
		region = XE_BO_FLAG_VRAM1;
	else
		region = XE_BO_FLAG_VRAM0;
	test_copy(m, bo, test, region, exec);
}

static void xe_migrate_sanity_test(struct xe_migrate *m, struct kunit *test,
				   struct drm_exec *exec)
{
	struct xe_tile *tile = m->tile;
	struct xe_device *xe = tile_to_xe(tile);
	struct xe_bo *pt, *bo = m->pt_bo, *big, *tiny;
	struct xe_res_cursor src_it;
	struct dma_fence *fence;
	u64 retval, expected;
	struct xe_bb *bb;
	int err;
	u8 id = tile->id;

	err = xe_bo_vmap(bo);
	if (err) {
		KUNIT_FAIL(test, "Failed to vmap our pagetables: %d\n", err);
		return;
	}

	big = xe_bo_create_pin_map(xe, tile, m->q->vm, SZ_4M,
				   ttm_bo_type_kernel,
				   XE_BO_FLAG_VRAM_IF_DGFX(tile),
				   exec);
	if (IS_ERR(big)) {
		KUNIT_FAIL(test, "Failed to allocate bo: %li\n", PTR_ERR(big));
		goto vunmap;
	}

	pt = xe_bo_create_pin_map(xe, tile, m->q->vm, XE_PAGE_SIZE,
				  ttm_bo_type_kernel,
				  XE_BO_FLAG_VRAM_IF_DGFX(tile),
				  exec);
	if (IS_ERR(pt)) {
		KUNIT_FAIL(test, "Failed to allocate fake pt: %li\n",
			   PTR_ERR(pt));
		goto free_big;
	}

	tiny = xe_bo_create_pin_map(xe, tile, m->q->vm,
				    2 * SZ_4K,
				    ttm_bo_type_kernel,
				    XE_BO_FLAG_VRAM_IF_DGFX(tile),
				    exec);
	if (IS_ERR(tiny)) {
		KUNIT_FAIL(test, "Failed to allocate tiny fake pt: %li\n",
			   PTR_ERR(tiny));
		goto free_pt;
	}

	bb = xe_bb_new(tile->primary_gt, 32, xe->info.has_usm);
	if (IS_ERR(bb)) {
		KUNIT_FAIL(test, "Failed to create batchbuffer: %li\n",
			   PTR_ERR(bb));
		goto free_tiny;
	}

	kunit_info(test, "Starting tests, top level PT addr: %lx, special pagetable base addr: %lx\n",
		   (unsigned long)xe_bo_main_addr(m->q->vm->pt_root[id]->bo, XE_PAGE_SIZE),
		   (unsigned long)xe_bo_main_addr(m->pt_bo, XE_PAGE_SIZE));

	/* First part of the test, are we updating our pagetable bo with a new entry? */
	xe_map_wr(xe, &bo->vmap, XE_PAGE_SIZE * (NUM_KERNEL_PDE - 1), u64,
		  0xdeaddeadbeefbeef);
	expected = m->q->vm->pt_ops->pte_encode_bo(pt, 0, xe_cache_pat_idx(xe, XE_CACHE_WB), 0);
	if (m->q->vm->flags & XE_VM_FLAG_64K)
		expected |= XE_PTE_PS64;
	if (xe_bo_is_vram(pt))
		xe_res_first(pt->ttm.resource, 0, xe_bo_size(pt), &src_it);
	else
		xe_res_first_sg(xe_bo_sg(pt), 0, xe_bo_size(pt), &src_it);

	emit_pte(m, bb, NUM_KERNEL_PDE - 1, xe_bo_is_vram(pt), false,
		 &src_it, XE_PAGE_SIZE, pt->ttm.resource);

	run_sanity_job(m, xe, bb, bb->len, "Writing PTE for our fake PT", test);

	retval = xe_map_rd(xe, &bo->vmap, XE_PAGE_SIZE * (NUM_KERNEL_PDE - 1),
			   u64);
	check(retval, expected, "PTE entry write", test);

	/* Now try to write data to our newly mapped 'pagetable', see if it succeeds */
	bb->len = 0;
	bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
	xe_map_wr(xe, &pt->vmap, 0, u32, 0xdeaddead);
	expected = 0;

	emit_clear(tile->primary_gt, bb, xe_migrate_vm_addr(NUM_KERNEL_PDE - 1, 0), 4, 4,
		   IS_DGFX(xe));
	run_sanity_job(m, xe, bb, 1, "Writing to our newly mapped pagetable",
		       test);

	retval = xe_map_rd(xe, &pt->vmap, 0, u32);
	check(retval, expected, "Write to PT after adding PTE", test);

	/* Sanity checks passed, try the full ones! */

	/* Clear a small bo */
	kunit_info(test, "Clearing small buffer object\n");
	xe_map_memset(xe, &tiny->vmap, 0, 0x22, xe_bo_size(tiny));
	expected = 0;
	fence = xe_migrate_clear(m, tiny, tiny->ttm.resource,
				 XE_MIGRATE_CLEAR_FLAG_FULL, false);
	if (sanity_fence_failed(xe, fence, "Clearing small bo", test))
		goto out;

	dma_fence_put(fence);
	retval = xe_map_rd(xe, &tiny->vmap, 0, u32);
	check(retval, expected, "Command clear small first value", test);
	retval = xe_map_rd(xe, &tiny->vmap, xe_bo_size(tiny) - 4, u32);
	check(retval, expected, "Command clear small last value", test);

	kunit_info(test, "Copying small buffer object to system\n");
	test_copy_sysmem(m, tiny, exec, test);
	if (xe->info.tile_count > 1) {
		kunit_info(test, "Copying small buffer object to other vram\n");
		test_copy_vram(m, tiny, exec, test);
	}

	/* Clear a big bo */
	kunit_info(test, "Clearing big buffer object\n");
	xe_map_memset(xe, &big->vmap, 0, 0x11, xe_bo_size(big));
	expected = 0;
	fence = xe_migrate_clear(m, big, big->ttm.resource,
				 XE_MIGRATE_CLEAR_FLAG_FULL, false);
	if (sanity_fence_failed(xe, fence, "Clearing big bo", test))
		goto out;

	dma_fence_put(fence);
	retval = xe_map_rd(xe, &big->vmap, 0, u32);
	check(retval, expected, "Command clear big first value", test);
	retval = xe_map_rd(xe, &big->vmap, xe_bo_size(big) - 4, u32);
	check(retval, expected, "Command clear big last value", test);

	kunit_info(test, "Copying big buffer object to system\n");
	test_copy_sysmem(m, big, exec, test);
	if (xe->info.tile_count > 1) {
		kunit_info(test, "Copying big buffer object to other vram\n");
		test_copy_vram(m, big, exec, test);
	}

out:
	xe_bb_free(bb, NULL);
free_tiny:
	xe_bo_unpin(tiny);
	xe_bo_put(tiny);
free_pt:
	xe_bo_unpin(pt);
	xe_bo_put(pt);
free_big:
	xe_bo_unpin(big);
	xe_bo_put(big);
vunmap:
	xe_bo_vunmap(m->pt_bo);
}

static int migrate_test_run_device(struct xe_device *xe)
{
	struct kunit *test = kunit_get_current_test();
	struct xe_tile *tile;
	int id;

	guard(xe_pm_runtime)(xe);
	for_each_tile(tile, xe, id) {
		struct xe_migrate *m = tile->migrate;
		struct drm_exec *exec = XE_VALIDATION_OPT_OUT;

		kunit_info(test, "Testing tile id %d.\n", id);
		xe_vm_lock(m->q->vm, false);
		xe_migrate_sanity_test(m, test, exec);
		xe_vm_unlock(m->q->vm);
	}

	return 0;
}

static void xe_migrate_sanity_kunit(struct kunit *test)
{
	struct xe_device *xe = test->priv;

	migrate_test_run_device(xe);
}

static struct dma_fence *blt_copy(struct xe_tile *tile,
				  struct xe_bo *src_bo, struct xe_bo *dst_bo,
				  bool copy_only_ccs, const char *str, struct kunit *test)
{
	struct xe_gt *gt = tile->primary_gt;
	struct xe_migrate *m = tile->migrate;
	struct xe_device *xe = gt_to_xe(gt);
	struct dma_fence *fence = NULL;
	u64 size = xe_bo_size(src_bo);
	struct xe_res_cursor src_it, dst_it;
	struct ttm_resource *src = src_bo->ttm.resource, *dst = dst_bo->ttm.resource;
	u64 src_L0_ofs, dst_L0_ofs;
	u32 src_L0_pt, dst_L0_pt;
	u64 src_L0, dst_L0;
	int err;
	bool src_is_vram = mem_type_is_vram(src->mem_type);
	bool dst_is_vram = mem_type_is_vram(dst->mem_type);

	if (!src_is_vram)
		xe_res_first_sg(xe_bo_sg(src_bo), 0, size, &src_it);
	else
		xe_res_first(src, 0, size, &src_it);

	if (!dst_is_vram)
		xe_res_first_sg(xe_bo_sg(dst_bo), 0, size, &dst_it);
	else
		xe_res_first(dst, 0, size, &dst_it);

	while (size) {
		u32 batch_size = 2; /* arb_clear() + MI_BATCH_BUFFER_END */
		struct xe_sched_job *job;
		struct xe_bb *bb;
		u32 flush_flags = 0;
		u32 update_idx;
		u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;
		u32 pte_flags;

		src_L0 = xe_migrate_res_sizes(m, &src_it);
		dst_L0 = xe_migrate_res_sizes(m, &dst_it);

		src_L0 = min(src_L0, dst_L0);

		pte_flags = src_is_vram ? (PTE_UPDATE_FLAG_IS_VRAM |
					   PTE_UPDATE_FLAG_IS_COMP_PTE) : 0;
		batch_size += pte_update_size(m, pte_flags, src, &src_it, &src_L0,
					      &src_L0_ofs, &src_L0_pt, 0, 0,
					      avail_pts);

		pte_flags = dst_is_vram ? (PTE_UPDATE_FLAG_IS_VRAM |
					   PTE_UPDATE_FLAG_IS_COMP_PTE) : 0;
		batch_size += pte_update_size(m, pte_flags, dst, &dst_it, &src_L0,
					      &dst_L0_ofs, &dst_L0_pt, 0,
					      avail_pts, avail_pts);

		/* Add copy commands size here */
		batch_size += ((copy_only_ccs) ? 0 : emit_copy_cmd_len(xe)) +
			((xe_device_has_flat_ccs(xe) && copy_only_ccs) ? EMIT_COPY_CCS_DW : 0);

		bb = xe_bb_new(gt, batch_size, xe->info.has_usm);
		if (IS_ERR(bb)) {
			err = PTR_ERR(bb);
			goto err_sync;
		}

		if (src_is_vram)
			xe_res_next(&src_it, src_L0);
		else
			emit_pte(m, bb, src_L0_pt, src_is_vram, false,
				 &src_it, src_L0, src);

		if (dst_is_vram)
			xe_res_next(&dst_it, src_L0);
		else
			emit_pte(m, bb, dst_L0_pt, dst_is_vram, false,
				 &dst_it, src_L0, dst);

		bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
		update_idx = bb->len;
		if (!copy_only_ccs)
			emit_copy(gt, bb, src_L0_ofs, dst_L0_ofs, src_L0, XE_PAGE_SIZE);

		if (copy_only_ccs)
			flush_flags = xe_migrate_ccs_copy(m, bb, src_L0_ofs,
							  src_is_vram, dst_L0_ofs,
							  dst_is_vram, src_L0, dst_L0_ofs,
							  copy_only_ccs);

		job = xe_bb_create_migration_job(m->q, bb,
						 xe_migrate_batch_base(m, xe->info.has_usm),
						 update_idx);
		if (IS_ERR(job)) {
			err = PTR_ERR(job);
			goto err;
		}

		xe_sched_job_add_migrate_flush(job, flush_flags);

		mutex_lock(&m->job_mutex);
		xe_sched_job_arm(job);
		dma_fence_put(fence);
		fence = dma_fence_get(&job->drm.s_fence->finished);
		xe_sched_job_push(job);

		dma_fence_put(m->fence);
		m->fence = dma_fence_get(fence);

		mutex_unlock(&m->job_mutex);

		xe_bb_free(bb, fence);
		size -= src_L0;
		continue;

err:
		xe_bb_free(bb, NULL);

err_sync:
		if (fence) {
			dma_fence_wait(fence, false);
			dma_fence_put(fence);
		}
		return ERR_PTR(err);
	}

	return fence;
}

static void test_migrate(struct xe_device *xe, struct xe_tile *tile,
			 struct xe_bo *sys_bo, struct xe_bo *vram_bo, struct xe_bo *ccs_bo,
			 struct drm_exec *exec, struct kunit *test)
{
	struct dma_fence *fence;
	u64 expected, retval;
	long timeout;
	long ret;

	expected = 0xd0d0d0d0d0d0d0d0;
	xe_map_memset(xe, &sys_bo->vmap, 0, 0xd0, xe_bo_size(sys_bo));

	fence = blt_copy(tile, sys_bo, vram_bo, false, "Blit copy from sysmem to vram", test);
	if (!sanity_fence_failed(xe, fence, "Blit copy from sysmem to vram", test)) {
		retval = xe_map_rd(xe, &vram_bo->vmap, 0, u64);
		if (retval == expected)
			KUNIT_FAIL(test, "Sanity check failed: VRAM must have compressed value\n");
	}
	dma_fence_put(fence);

	kunit_info(test, "Evict vram buffer object\n");
	ret = xe_bo_evict(vram_bo, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to evict bo.\n");
		return;
	}

	ret = xe_bo_vmap(vram_bo);
	if (ret) {
		KUNIT_FAIL(test, "Failed to vmap vram bo: %li\n", ret);
		return;
	}

	retval = xe_map_rd(xe, &vram_bo->vmap, 0, u64);
	check(retval, expected, "Clear evicted vram data first value", test);
	retval = xe_map_rd(xe, &vram_bo->vmap, xe_bo_size(vram_bo) - 8, u64);
	check(retval, expected, "Clear evicted vram data last value", test);

	fence = blt_copy(tile, vram_bo, ccs_bo,
			 true, "Blit surf copy from vram to sysmem", test);
	if (!sanity_fence_failed(xe, fence, "Clear ccs buffer data", test)) {
		retval = xe_map_rd(xe, &ccs_bo->vmap, 0, u64);
		check(retval, 0, "Clear ccs data first value", test);

		retval = xe_map_rd(xe, &ccs_bo->vmap, xe_bo_size(ccs_bo) - 8, u64);
		check(retval, 0, "Clear ccs data last value", test);
	}
	dma_fence_put(fence);

	kunit_info(test, "Restore vram buffer object\n");
	ret = xe_bo_validate(vram_bo, NULL, false, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to validate vram bo for: %li\n", ret);
		return;
	}

	/* Sync all migration blits */
	timeout = dma_resv_wait_timeout(vram_bo->ttm.base.resv,
					DMA_RESV_USAGE_KERNEL,
					true,
					5 * HZ);
	if (timeout <= 0) {
		KUNIT_FAIL(test, "Failed to sync bo eviction.\n");
		return;
	}

	ret = xe_bo_vmap(vram_bo);
	if (ret) {
		KUNIT_FAIL(test, "Failed to vmap vram bo: %li\n", ret);
		return;
	}

	retval = xe_map_rd(xe, &vram_bo->vmap, 0, u64);
	check(retval, expected, "Restored value must be equal to initial value", test);
	retval = xe_map_rd(xe, &vram_bo->vmap, xe_bo_size(vram_bo) - 8, u64);
	check(retval, expected, "Restored value must be equal to initial value", test);

	fence = blt_copy(tile, vram_bo, ccs_bo,
			 true, "Blit surf copy from vram to sysmem", test);
	if (!sanity_fence_failed(xe, fence, "Clear ccs buffer data", test)) {
		retval = xe_map_rd(xe, &ccs_bo->vmap, 0, u64);
		check(retval, 0, "Clear ccs data first value", test);
		retval = xe_map_rd(xe, &ccs_bo->vmap, xe_bo_size(ccs_bo) - 8, u64);
		check(retval, 0, "Clear ccs data last value", test);
	}
	dma_fence_put(fence);
}

static void test_clear(struct xe_device *xe, struct xe_tile *tile,
		       struct xe_bo *sys_bo, struct xe_bo *vram_bo, struct kunit *test)
{
	struct dma_fence *fence;
	u64 expected, retval;

	expected = 0xd0d0d0d0d0d0d0d0;
	xe_map_memset(xe, &sys_bo->vmap, 0, 0xd0, xe_bo_size(sys_bo));

	fence = blt_copy(tile, sys_bo, vram_bo, false, "Blit copy from sysmem to vram", test);
	if (!sanity_fence_failed(xe, fence, "Blit copy from sysmem to vram", test)) {
		retval = xe_map_rd(xe, &vram_bo->vmap, 0, u64);
		if (retval == expected)
			KUNIT_FAIL(test, "Sanity check failed: VRAM must have compressed value\n");
	}
	dma_fence_put(fence);

	fence = blt_copy(tile, vram_bo, sys_bo, false, "Blit copy from vram to sysmem", test);
	if (!sanity_fence_failed(xe, fence, "Blit copy from vram to sysmem", test)) {
		retval = xe_map_rd(xe, &sys_bo->vmap, 0, u64);
		check(retval, expected, "Decompressed value must be equal to initial value", test);
		retval = xe_map_rd(xe, &sys_bo->vmap, xe_bo_size(sys_bo) - 8, u64);
		check(retval, expected, "Decompressed value must be equal to initial value", test);
	}
	dma_fence_put(fence);

	kunit_info(test, "Clear vram buffer object\n");
	expected = 0x0000000000000000;
	fence = xe_migrate_clear(tile->migrate, vram_bo, vram_bo->ttm.resource,
				 XE_MIGRATE_CLEAR_FLAG_FULL, false);
	if (sanity_fence_failed(xe, fence, "Clear vram_bo", test))
		return;
	dma_fence_put(fence);

	fence = blt_copy(tile, vram_bo, sys_bo,
			 false, "Blit copy from vram to sysmem", test);
	if (!sanity_fence_failed(xe, fence, "Clear main buffer data", test)) {
		retval = xe_map_rd(xe, &sys_bo->vmap, 0, u64);
		check(retval, expected, "Clear main buffer first value", test);
		retval = xe_map_rd(xe, &sys_bo->vmap, xe_bo_size(sys_bo) - 8, u64);
		check(retval, expected, "Clear main buffer last value", test);
	}
	dma_fence_put(fence);

	fence = blt_copy(tile, vram_bo, sys_bo,
			 true, "Blit surf copy from vram to sysmem", test);
	if (!sanity_fence_failed(xe, fence, "Clear ccs buffer data", test)) {
		retval = xe_map_rd(xe, &sys_bo->vmap, 0, u64);
		check(retval, expected, "Clear ccs data first value", test);
		retval = xe_map_rd(xe, &sys_bo->vmap, xe_bo_size(sys_bo) - 8, u64);
		check(retval, expected, "Clear ccs data last value", test);
	}
	dma_fence_put(fence);
}

static void validate_ccs_test_run_tile(struct xe_device *xe, struct xe_tile *tile,
				       struct kunit *test)
{
	struct xe_bo *sys_bo, *vram_bo = NULL, *ccs_bo = NULL;
	unsigned int bo_flags = XE_BO_FLAG_VRAM_IF_DGFX(tile);
	struct drm_exec *exec;
	long ret;

	sys_bo = xe_bo_create_user(xe, NULL, SZ_4M,
				   DRM_XE_GEM_CPU_CACHING_WC,
				   XE_BO_FLAG_SYSTEM |
				   XE_BO_FLAG_NEEDS_CPU_ACCESS |
				   XE_BO_FLAG_PINNED, NULL);

	if (IS_ERR(sys_bo)) {
		KUNIT_FAIL(test, "xe_bo_create() failed with err=%ld\n",
			   PTR_ERR(sys_bo));
		return;
	}

	exec = XE_VALIDATION_OPT_OUT;
	xe_bo_lock(sys_bo, false);
	ret = xe_bo_validate(sys_bo, NULL, false, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to validate system bo for: %li\n", ret);
		goto free_sysbo;
	}

	ret = xe_bo_vmap(sys_bo);
	if (ret) {
		KUNIT_FAIL(test, "Failed to vmap system bo: %li\n", ret);
		goto free_sysbo;
	}
	xe_bo_unlock(sys_bo);

	ccs_bo = xe_bo_create_user(xe, NULL, SZ_4M,
				   DRM_XE_GEM_CPU_CACHING_WC,
				   bo_flags | XE_BO_FLAG_NEEDS_CPU_ACCESS |
				   XE_BO_FLAG_PINNED, NULL);

	if (IS_ERR(ccs_bo)) {
		KUNIT_FAIL(test, "xe_bo_create() failed with err=%ld\n",
			   PTR_ERR(ccs_bo));
		return;
	}

	xe_bo_lock(ccs_bo, false);
	ret = xe_bo_validate(ccs_bo, NULL, false, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to validate system bo for: %li\n", ret);
		goto free_ccsbo;
	}

	ret = xe_bo_vmap(ccs_bo);
	if (ret) {
		KUNIT_FAIL(test, "Failed to vmap system bo: %li\n", ret);
		goto free_ccsbo;
	}
	xe_bo_unlock(ccs_bo);

	vram_bo = xe_bo_create_user(xe, NULL, SZ_4M,
				    DRM_XE_GEM_CPU_CACHING_WC,
				    bo_flags | XE_BO_FLAG_NEEDS_CPU_ACCESS |
				    XE_BO_FLAG_PINNED, NULL);
	if (IS_ERR(vram_bo)) {
		KUNIT_FAIL(test, "xe_bo_create() failed with err=%ld\n",
			   PTR_ERR(vram_bo));
		return;
	}

	xe_bo_lock(vram_bo, false);
	ret = xe_bo_validate(vram_bo, NULL, false, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to validate vram bo for: %li\n", ret);
		goto free_vrambo;
	}

	ret = xe_bo_vmap(vram_bo);
	if (ret) {
		KUNIT_FAIL(test, "Failed to vmap vram bo: %li\n", ret);
		goto free_vrambo;
	}

	test_clear(xe, tile, sys_bo, vram_bo, test);
	test_migrate(xe, tile, sys_bo, vram_bo, ccs_bo, exec, test);
	xe_bo_unlock(vram_bo);

	xe_bo_lock(vram_bo, false);
	xe_bo_vunmap(vram_bo);
	xe_bo_unlock(vram_bo);

	xe_bo_lock(ccs_bo, false);
	xe_bo_vunmap(ccs_bo);
	xe_bo_unlock(ccs_bo);

	xe_bo_lock(sys_bo, false);
	xe_bo_vunmap(sys_bo);
	xe_bo_unlock(sys_bo);
free_vrambo:
	xe_bo_put(vram_bo);
free_ccsbo:
	xe_bo_put(ccs_bo);
free_sysbo:
	xe_bo_put(sys_bo);
}

static int validate_ccs_test_run_device(struct xe_device *xe)
{
	struct kunit *test = kunit_get_current_test();
	struct xe_tile *tile;
	int id;

	if (!xe_device_has_flat_ccs(xe)) {
		kunit_skip(test, "non-flat-ccs device\n");
		return 0;
	}

	if (!(GRAPHICS_VER(xe) >= 20 && IS_DGFX(xe))) {
		kunit_skip(test, "non-xe2 discrete device\n");
		return 0;
	}

	guard(xe_pm_runtime)(xe);
	for_each_tile(tile, xe, id)
		validate_ccs_test_run_tile(xe, tile, test);

	return 0;
}

static void xe_validate_ccs_kunit(struct kunit *test)
{
	struct xe_device *xe = test->priv;

	validate_ccs_test_run_device(xe);
}

#define ACCESS_MEM_BO_SIZE		SZ_512K
#define ACCESS_MEM_NUM_CELLS		(ACCESS_MEM_BO_SIZE / sizeof(u32))
#define ACCESS_MEM_UNALIGNED_OFFSET	0x215ee
#define ACCESS_MEM_BOUNCE_LEN		SZ_16K

/*
 * Verify byte-by-byte that data read from the BO matches expected cell pattern.
 * The BO is primed with u32 cells where cell[i] = i, so BO byte at offset B
 * has value: (B / 4 >> (B%4 * 8)) & 0xFF.
 *
 * @buf:       the target buffer
 * @buf_start: index into buf where read data begins
 * @bo_start:  the BO byte offset corresponding to buf[buf_start]
 * @size:      number of bytes to verify
 * @scenario:  label for error messages
 *
 * Returns true if all bytes match, false on first mismatch.
 */
static bool verify_access_memory_read(struct kunit *test, u8 *buf,
				      u32 buf_start, u32 bo_start,
				      u32 size, const char *scenario)
{
	u32 j;

	for (j = 0; j < size; j++) {
		u32 bo_byte_offset = bo_start + j;
		u32 byte_in_cell = bo_byte_offset % sizeof(u32);
		u32 cell_idx = bo_byte_offset / sizeof(u32);
		u32 cell_value = cell_idx;
		u8 expected_byte = (cell_value >> (byte_in_cell * 8)) & 0xFF;
		u8 got_byte = buf[buf_start + j];

		if (got_byte != expected_byte) {
			u32 context_end = min(j + 8, size - 1);
			u32 context_start = (j >= 8) ? j - 8 : 0;
			u32 k;

			KUNIT_FAIL(test,
				   "%s MISMATCH\n"
				   "  Buffer index:    %u (0x%x)\n"
				   "  BO offset:       0x%x\n"
				   "  Cell index:      %u (BO offset 0x%x..0x%x)\n"
				   "  Byte in cell:    %u\n"
				   "  Expected value:  0x%02x (from cell_value 0x%08x)\n"
				   "  Got value:       0x%02x\n",
				   scenario,
				   buf_start + j, buf_start + j,
				   bo_byte_offset,
				   cell_idx, cell_idx * 4, cell_idx * 4 + 3,
				   byte_in_cell,
				   expected_byte, cell_value,
				   got_byte);

			kunit_info(test, "Buffer context around mismatch (buf[%u..%u]):\n",
				   buf_start + context_start,
				   buf_start + context_end);

			for (k = context_start; k <= context_end; k++) {
				u32 k_bo_offset = bo_start + k;
				u32 k_cell = k_bo_offset / sizeof(u32);
				u32 k_byte = k_bo_offset % sizeof(u32);
				u32 k_cell_val = k_cell;
				u8 k_expected = (k_cell_val >> (k_byte * 8)) & 0xFF;

				kunit_info(test,
					   "  buf[%4u] @ BO 0x%05x: got 0x%02x, expected 0x%02x %s\n",
					   buf_start + k, k_bo_offset,
					   buf[buf_start + k], k_expected,
					   (k == j) ? "<-- MISMATCH" : "");
			}
			return false;
		}
	}
	return true;
}

/* Bounce buffering without MEM_COPY is slow, keep those accesses short */
static u32 access_memory_test_len(struct xe_migrate *m, u32 len)
{
	if (!tile_to_xe(m->tile)->info.has_mem_copy_instr)
		return min(len, ACCESS_MEM_BOUNCE_LEN);

	return len;
}

static void access_memory_test_unaligned_bo_offset(struct kunit *test,
						   struct xe_migrate *m,
						   struct xe_bo *bo, u8 *buf,
						   u32 unaligned_offset)
{
	u32 partial_size = access_memory_test_len(m, ACCESS_MEM_BO_SIZE -
						     unaligned_offset);
	int ret;

	memset(buf, 0, ACCESS_MEM_BO_SIZE);

	kunit_info(test, "Partial read: bo_offset=0x%x bytes=0x%x\n",
		   unaligned_offset, partial_size);

	ret = xe_migrate_access_memory(m, bo, unaligned_offset, buf,
				       partial_size, false);
	if (ret) {
		KUNIT_FAIL(test, "Partial read failed: %d\n", ret);
		return;
	}

	if (verify_access_memory_read(test, buf, 0, unaligned_offset,
				      partial_size,
				      "Partial read from unaligned BO offset"))
		kunit_info(test, "Partial read from unaligned BO offset 0x%x verified\n",
			   unaligned_offset);
}

static void access_memory_test_unaligned_dst(struct kunit *test,
					     struct xe_migrate *m,
					     struct xe_bo *bo, u8 *buf,
					     u32 unaligned_offset)
{
	u32 partial_size = access_memory_test_len(m, ACCESS_MEM_BO_SIZE -
						     unaligned_offset);
	int ret;

	memset(buf, 0, ACCESS_MEM_BO_SIZE);

	kunit_info(test, "Read to unaligned dst: bo_offset=0x0 dst_offset=0x%x bytes=0x%x\n",
		   unaligned_offset, partial_size);

	ret = xe_migrate_access_memory(m, bo, 0, buf + unaligned_offset,
				       partial_size, false);
	if (ret) {
		KUNIT_FAIL(test, "Read to unaligned dst failed: %d\n", ret);
		return;
	}

	if (verify_access_memory_read(test, buf, unaligned_offset, 0,
				      partial_size,
				      "Read to unaligned dst"))
		kunit_info(test, "Read to unaligned dst offset 0x%x verified\n",
			   unaligned_offset);
}

static void access_memory_test_unaligned_dst_aligned_size(struct kunit *test,
							  struct xe_migrate *m,
							  struct xe_bo *bo,
							  u8 *buf,
							  u32 unaligned_offset)
{
	u32 partial_size = round_down(access_memory_test_len(m, ACCESS_MEM_BO_SIZE -
								unaligned_offset), 4);
	int ret;

	memset(buf, 0, ACCESS_MEM_BO_SIZE);

	kunit_info(test, "Read to unaligned dst (aligned size): bo_offset=0x0 dst_offset=0x%x bytes=0x%x\n",
		   unaligned_offset, partial_size);

	ret = xe_migrate_access_memory(m, bo, 0, buf + unaligned_offset,
				       partial_size, false);
	if (ret) {
		KUNIT_FAIL(test, "Read to unaligned dst (aligned size) failed: %d\n", ret);
		return;
	}

	if (verify_access_memory_read(test, buf, unaligned_offset, 0,
				      partial_size,
				      "Read to unaligned dst (aligned size)"))
		kunit_info(test, "Read to unaligned dst (aligned size) offset 0x%x verified\n",
			   unaligned_offset);
}

static void access_memory_test_run_tile(struct xe_device *xe,
					struct xe_tile *tile,
					struct kunit *test,
					bool use_random_offset)
{
	struct drm_exec *exec = XE_VALIDATION_OPT_OUT;
	unsigned int bo_flags = XE_BO_FLAG_VRAM_IF_DGFX(tile);
	struct xe_migrate *m = tile->migrate;
	u32 j, unaligned_offset;
	struct xe_bo *bo;
	long timeout;
	u8 *buf;
	int ret;

	if (use_random_offset) {
		unaligned_offset = get_random_u32() % (ACCESS_MEM_BO_SIZE / 2);
		/* Ensure the offset is not 4-byte aligned */
		if (IS_ALIGNED(unaligned_offset, 4))
			unaligned_offset |= 2;
		if (!unaligned_offset)
			unaligned_offset = 3;
	} else {
		unaligned_offset = ACCESS_MEM_UNALIGNED_OFFSET;
	}

	kunit_info(test, "Using unaligned offset: 0x%x (%s)\n",
		   unaligned_offset, use_random_offset ? "random" : "predefined");

	buf = kvmalloc(ACCESS_MEM_BO_SIZE, GFP_KERNEL);
	if (!buf) {
		KUNIT_FAIL(test, "Failed to allocate buffer\n");
		return;
	}

	bo = xe_bo_create_user(xe, NULL, ACCESS_MEM_BO_SIZE,
			       DRM_XE_GEM_CPU_CACHING_WC,
			       bo_flags | XE_BO_FLAG_NEEDS_CPU_ACCESS, NULL);
	if (IS_ERR(bo)) {
		KUNIT_FAIL(test, "Failed to create bo: %pe\n", bo);
		goto free_buf;
	}

	/* Prime the BO */
	for (j = 0; j < ACCESS_MEM_NUM_CELLS; j++)
		((u32 *)buf)[j] = j;

	kunit_info(test, "Writing %lu KiB to VRAM bo\n",
		   (unsigned long)ACCESS_MEM_BO_SIZE / SZ_1K);

	xe_bo_lock(bo, false);

	/* The BO is unpinned, so make sure it is in VRAM once locked */
	ret = xe_bo_validate(bo, NULL, false, exec);
	if (ret) {
		KUNIT_FAIL(test, "Failed to validate bo: %d\n", ret);
		goto cleanup_bo;
	}

	if (!xe_bo_is_vram(bo)) {
		KUNIT_FAIL(test, "BO is not in VRAM after validation\n");
		goto cleanup_bo;
	}

	timeout = dma_resv_wait_timeout(bo->ttm.base.resv, DMA_RESV_USAGE_KERNEL,
					true, 5 * HZ);
	if (timeout <= 0) {
		KUNIT_FAIL(test, "Failed to wait for bo to become idle: %ld\n",
			   timeout);
		goto cleanup_bo;
	}

	ret = xe_migrate_access_memory(m, bo, 0, buf, ACCESS_MEM_BO_SIZE, true);
	if (ret) {
		KUNIT_FAIL(test, "Failed to write bo: %d\n", ret);
		goto cleanup_bo;
	}

	/* Full read */
	memset(buf, 0, ACCESS_MEM_BO_SIZE);
	kunit_info(test, "Full read: bo_offset=0x0 bytes=0x%x\n", ACCESS_MEM_BO_SIZE);

	ret = xe_migrate_access_memory(m, bo, 0, buf, ACCESS_MEM_BO_SIZE, false);
	if (ret) {
		KUNIT_FAIL(test, "Full read failed: %d\n", ret);
		goto cleanup_bo;
	}

	for (j = 0; j < ACCESS_MEM_NUM_CELLS; j++) {
		u32 expected = j;
		u32 got = ((u32 *)buf)[j];

		if (got != expected) {
			KUNIT_FAIL(test,
				   "Full read mismatch at cell %u: expected 0x%08x, got 0x%08x\n",
				   j, expected, got);
			goto cleanup_bo;
		}
	}
	kunit_info(test, "Full read verified\n");

	access_memory_test_unaligned_bo_offset(test, m, bo, buf, unaligned_offset);
	access_memory_test_unaligned_dst(test, m, bo, buf, unaligned_offset);
	access_memory_test_unaligned_dst_aligned_size(test, m, bo, buf, unaligned_offset);

cleanup_bo:
	xe_bo_unlock(bo);
	xe_bo_put(bo);
free_buf:
	kvfree(buf);
}

static void access_memory_test_unaligned_large_write(struct kunit *test,
						     struct xe_tile *tile)
{
	/* Not cacheline aligned would take the slow bounce buffer path */
	const u32 size = SZ_16M, offset = XE_CACHELINE_BYTES;
	struct xe_bo *bo;
	u32 j;
	u8 *buf;
	int ret;

	buf = kvmalloc(size, GFP_KERNEL);
	if (!buf) {
		KUNIT_FAIL(test, "Failed to allocate buffer\n");
		return;
	}

	bo = xe_bo_create_pin_map_novm(tile_to_xe(tile), tile, size,
				       ttm_bo_type_kernel,
				       XE_BO_FLAG_VRAM_IF_DGFX(tile), false);
	if (IS_ERR(bo)) {
		KUNIT_FAIL(test, "Failed to create bo: %pe\n", bo);
		goto free_buf;
	}

	for (j = 0; j < size / sizeof(u32); j++)
		((u32 *)buf)[j] = j;

	xe_bo_lock(bo, false);
	ret = xe_migrate_access_memory(tile->migrate, bo, offset, buf,
				       size - offset, true);
	if (!ret) {
		memset(buf, 0, size);
		ret = xe_migrate_access_memory(tile->migrate, bo, offset, buf,
					       size - offset, false);
	}
	xe_bo_unlock(bo);

	if (ret)
		KUNIT_FAIL(test, "Unaligned large write failed: %d\n", ret);
	else
		verify_access_memory_read(test, buf, 0, 0, size - offset,
					  "Unaligned large write");

	xe_bo_unpin_map_no_vm(bo);
free_buf:
	kvfree(buf);
}

static int access_memory_test_run_device(struct xe_device *xe)
{
	struct kunit *test = kunit_get_current_test();
	struct xe_tile *tile;
	int id;

	if (!IS_DGFX(xe)) {
		kunit_skip(test, "non-discrete device\n");
		return 0;
	}

	guard(xe_pm_runtime)(xe);
	for_each_tile(tile, xe, id) {
		kunit_info(test, "Testing tile id %d (predefined offset)\n", id);
		access_memory_test_run_tile(xe, tile, test, false);

		kunit_info(test, "Testing tile id %d (random offset)\n", id);
		access_memory_test_run_tile(xe, tile, test, true);

		kunit_info(test, "Testing tile id %d (unaligned large write)\n", id);
		access_memory_test_unaligned_large_write(test, tile);
	}

	return 0;
}

static void xe_migrate_access_memory_kunit(struct kunit *test)
{
	struct xe_device *xe = test->priv;

	access_memory_test_run_device(xe);
}

static bool clflush_fence_in_resv(struct dma_resv *resv, struct dma_fence *fence)
{
	struct dma_resv_iter cursor;
	struct dma_fence *f;

	dma_resv_for_each_fence(&cursor, resv, DMA_RESV_USAGE_KERNEL, f)
		if (f == fence)
			return true;

	return false;
}

static void clflush_test_bo(struct kunit *test, struct xe_tile *tile,
			    u32 flags, const char *str)
{
	/* Odd size to exercise multiple passes and a partial last pass. */
	const u64 size = SZ_8M + SZ_4M + SZ_4K;
	struct xe_device *xe = tile_to_xe(tile);
	struct dma_fence *fence;
	struct xe_bo *bo;
	u64 ofs;

	bo = xe_bo_create_pin_map_novm(xe, tile, size, ttm_bo_type_kernel,
				       flags, false);
	if (IS_ERR(bo)) {
		KUNIT_FAIL(test, "%s: Failed to create bo: %pe\n", str, bo);
		return;
	}

	for (ofs = 0; ofs < size; ofs += sizeof(u64))
		xe_map_wr(xe, &bo->vmap, ofs, u64, ofs ^ 0xc0ffee00c0ffee00ull);

	xe_bo_lock(bo, false);
	fence = xe_migrate_clflush(tile->migrate, bo, bo->ttm.resource, false);
	if (IS_ERR(fence)) {
		KUNIT_FAIL(test, "%s: clflush failed: %pe\n", str, fence);
		xe_bo_unlock(bo);
		goto out;
	}

	KUNIT_EXPECT_TRUE_MSG(test, clflush_fence_in_resv(bo->ttm.base.resv, fence),
			      "%s: fence not added as a kernel fence\n", str);
	xe_bo_unlock(bo);

	if (sanity_fence_failed(xe, fence, str, test)) {
		dma_fence_put(fence);
		goto out;
	}
	dma_fence_put(fence);

	for (ofs = 0; ofs < size; ofs += sizeof(u64)) {
		u64 expected = ofs ^ 0xc0ffee00c0ffee00ull;
		u64 got = xe_map_rd(xe, &bo->vmap, ofs, u64);

		if (got != expected) {
			KUNIT_FAIL(test, "%s: mismatch at 0x%llx: expected 0x%llx got 0x%llx\n",
				   str, ofs, expected, got);
			break;
		}
	}

out:
	xe_bo_unpin_map_no_vm(bo);
}

static void clflush_test_expect_err(struct kunit *test, struct xe_tile *tile,
				    u32 flags, int expected, const char *str)
{
	struct xe_device *xe = tile_to_xe(tile);
	struct dma_fence *fence;
	struct xe_bo *bo;

	bo = xe_bo_create_pin_map_novm(xe, tile, SZ_64K, ttm_bo_type_kernel,
				       flags, false);
	if (IS_ERR(bo)) {
		KUNIT_FAIL(test, "%s: Failed to create bo: %pe\n", str, bo);
		return;
	}

	xe_bo_lock(bo, false);
	fence = xe_migrate_clflush(tile->migrate, bo, bo->ttm.resource, false);
	xe_bo_unlock(bo);

	KUNIT_EXPECT_EQ_MSG(test, PTR_ERR_OR_ZERO(fence), expected,
			    "%s: unexpected return\n", str);
	if (!IS_ERR(fence)) {
		dma_fence_wait(fence, false);
		dma_fence_put(fence);
	}

	xe_bo_unpin_map_no_vm(bo);
}

static int clflush_test_run_device(struct xe_device *xe)
{
	struct kunit *test = kunit_get_current_test();
	struct xe_tile *tile;
	int id;

	guard(xe_pm_runtime)(xe);
	for_each_tile(tile, xe, id) {
		if (IS_DGFX(xe) ||
		    xe->pat.idx[XE_CACHE_NONE_COH_1WAY] == XE_PAT_INVALID_IDX) {
			clflush_test_expect_err(test, tile, XE_BO_FLAG_SYSTEM,
						-EOPNOTSUPP, "Unsupported platform");
			continue;
		}

		kunit_info(test, "Testing clflush on tile %d\n", id);
		clflush_test_bo(test, tile, XE_BO_FLAG_SYSTEM, "WB system bo");
		clflush_test_bo(test, tile, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_FORCE_WC,
				"WC system bo");
	}

	return 0;
}

static void xe_migrate_clflush_kunit(struct kunit *test)
{
	struct xe_device *xe = test->priv;

	clflush_test_run_device(xe);
}

#define CLFLUSH_COH_SIZE	SZ_64K
#define CLFLUSH_COH_TIME_MS	1000

/*
 * Copy @src to @dst, reading @src through @src_pat_index and writing @dst
 * through @dst_pat_index. Single pass.
 */
static struct dma_fence *clflush_coh_gpu_read(struct xe_migrate *m,
					      struct xe_bo *src,
					      struct xe_bo *dst,
					      u16 src_pat_index,
					      u16 dst_pat_index)
{
	struct xe_gt *gt = m->tile->primary_gt;
	struct xe_device *xe = gt_to_xe(gt);
	u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;
	bool usm = xe->info.has_usm;
	u64 size = xe_bo_size(src);
	struct xe_res_cursor src_it, dst_it;
	u64 src_L0_ofs, dst_L0_ofs;
	u32 src_L0_pt, dst_L0_pt;
	u32 batch_size, update_idx;
	struct xe_sched_job *job;
	struct dma_fence *fence;
	struct xe_bb *bb;
	u64 copy_size = size;

	xe_res_first_sg(xe_bo_sg(src), 0, size, &src_it);
	xe_res_first_sg(xe_bo_sg(dst), 0, size, &dst_it);

	batch_size = 1 +
		pte_update_size(m, 0, src->ttm.resource, &src_it, &copy_size,
				&src_L0_ofs, &src_L0_pt, 0, 0, avail_pts) +
		pte_update_size(m, 0, dst->ttm.resource, &dst_it, &copy_size,
				&dst_L0_ofs, &dst_L0_pt, emit_copy_cmd_len(xe),
				avail_pts, avail_pts);
	if (XE_WARN_ON(copy_size != size))
		return ERR_PTR(-EINVAL);

	bb = xe_bb_new(gt, batch_size, usm);
	if (IS_ERR(bb))
		return ERR_CAST(bb);

	__emit_pte(m, bb, src_L0_pt, false, src_pat_index, &src_it, copy_size,
		   src->ttm.resource);
	__emit_pte(m, bb, dst_L0_pt, false, dst_pat_index, &dst_it, copy_size,
		   dst->ttm.resource);

	bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
	update_idx = bb->len;

	emit_copy(gt, bb, src_L0_ofs, dst_L0_ofs, copy_size, XE_PAGE_SIZE);

	job = xe_bb_create_migration_job(m->q, bb, xe_migrate_batch_base(m, usm),
					 update_idx);
	if (IS_ERR(job)) {
		xe_bb_free(bb, NULL);
		return ERR_CAST(job);
	}

	xe_sched_job_add_migrate_flush(job, MI_INVALIDATE_TLB);

	mutex_lock(&m->job_mutex);
	fence = xe_migrate_job_push(m, job);
	xe_migrate_fence_set(m, fence);
	mutex_unlock(&m->job_mutex);

	xe_bb_free(bb, fence);

	return fence;
}

static int clflush_coh_wait(struct kunit *test, struct dma_fence *fence,
			    const char *str)
{
	long ret;

	if (IS_ERR(fence)) {
		KUNIT_FAIL(test, "%s failed: %pe\n", str, fence);
		return PTR_ERR(fence);
	}

	ret = dma_fence_wait_timeout(fence, false, 5 * HZ);
	dma_fence_put(fence);
	if (ret <= 0) {
		KUNIT_FAIL(test, "%s timed out\n", str);
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Leave a stale value in memory and a newer, dirty value in the CPU cache,
 * optionally GPU clflush, and then read the BO on the GPU without snooping.
 *
 * Return: The number of qwords where the stale value was read, or a
 * negative error code.
 */
static int clflush_coh_iter(struct kunit *test, struct xe_migrate *m,
			    struct xe_bo *src, struct xe_bo *dst,
			    u16 noncoh_pat, u16 dst_pat, u64 iter,
			    bool gpu_clflush)
{
	u64 stale_val = iter << 1, new_val = (iter << 1) | 1;
	u64 *src_map = src->vmap.vaddr;
	u64 *dst_map = dst->vmap.vaddr;
	struct dma_fence *fence;
	int i, n = CLFLUSH_COH_SIZE / sizeof(u64);
	int stale = 0, err;

	for (i = 0; i < n; i++)
		src_map[i] = stale_val;
	drm_clflush_virt_range(src_map, CLFLUSH_COH_SIZE);

	for (i = 0; i < n; i++)
		WRITE_ONCE(src_map[i], new_val);

	if (gpu_clflush) {
		xe_bo_lock(src, false);
		fence = xe_migrate_clflush(m, src, src->ttm.resource, false);
		xe_bo_unlock(src);
		err = clflush_coh_wait(test, fence, "GPU clflush");
		if (err)
			return err;
	}

	fence = clflush_coh_gpu_read(m, src, dst, noncoh_pat, dst_pat);
	err = clflush_coh_wait(test, fence, "Non-coherent GPU read");
	if (err)
		return err;

	for (i = 0; i < n; i++) {
		u64 val = READ_ONCE(dst_map[i]);

		if (val == stale_val) {
			stale++;
		} else if (val != new_val) {
			KUNIT_FAIL(test, "Unexpected value 0x%llx at qword %d\n",
				   val, i);
			return -EINVAL;
		}
	}

	return stale;
}

/*
 * Pick the PAT used for the GPU write of the destination BO: 2-way
 * coherent with non-transient L3 WB (not XD / XA) if the hardware provides
 * it. Otherwise uncached 1-way coherent: still snooping, so the CPU never
 * reads stale cache lines of the CPU-cached destination. Discrete devices
 * are implicitly coherent and use plain uncached as the fallback.
 */
static u16 clflush_coh_dst_pat(struct xe_device *xe)
{
	u16 pat = xe_cache_pat_idx(xe, XE_CACHE_WB);
	struct xe_gt *gt;
	u8 id;

	if (GRAPHICS_VER(xe) < 20 ||
	    xe_pat_index_get_coh_mode(xe, pat) != XE_COH_2WAY ||
	    xe_pat_index_get_l3_policy(xe, pat) != XE_L3_POLICY_WB)
		goto out_uc;

	/* These workarounds rewrite 2-way coherent PAT entries in hardware. */
	for_each_gt(gt, xe, id)
		if (XE_GT_WA(gt, 14026539277) || XE_GT_WA(gt, 14028564128))
			goto out_uc;

	return pat;

out_uc:
	return xe_cache_pat_idx(xe, IS_DGFX(xe) ? XE_CACHE_NONE :
				XE_CACHE_NONE_COH_1WAY);
}

static void clflush_coh_test_tile(struct kunit *test, struct xe_tile *tile)
{
	struct xe_device *xe = tile_to_xe(tile);
	struct xe_migrate *m = tile->migrate;
	u16 noncoh_pat = xe_cache_pat_idx(xe, XE_CACHE_NONE);
	u16 dst_pat = clflush_coh_dst_pat(xe);
	struct xe_bo *src, *dst;
	unsigned long iters = 0;
	ktime_t end;
	u64 iter = 1;
	int ret;

	if (xe_pat_index_get_coh_mode(xe, noncoh_pat) != XE_COH_NONE) {
		kunit_mark_skipped(test, "No non-coherent PAT\n");
		return;
	}

	src = xe_bo_create_pin_map_novm(xe, tile, CLFLUSH_COH_SIZE,
					ttm_bo_type_kernel, XE_BO_FLAG_SYSTEM,
					false);
	if (IS_ERR(src)) {
		KUNIT_FAIL(test, "Failed to create src bo: %pe\n", src);
		return;
	}

	dst = xe_bo_create_pin_map_novm(xe, tile, CLFLUSH_COH_SIZE,
					ttm_bo_type_kernel, XE_BO_FLAG_SYSTEM,
					false);
	if (IS_ERR(dst)) {
		KUNIT_FAIL(test, "Failed to create dst bo: %pe\n", dst);
		goto out_src;
	}

	if (src->ttm.ttm->caching != ttm_cached || src->vmap.is_iomem ||
	    dst->vmap.is_iomem) {
		kunit_mark_skipped(test, "Src bo is not CPU cached\n");
		goto out_dst;
	}

	kunit_info(test, "Tile %u: src read PAT %u, dst write PAT %u\n",
		   tile->id, noncoh_pat, dst_pat);

	/*
	 * Without GPU clflush. On integrated, a non-coherent read should miss
	 * the CPU write. On discrete, system memory accesses are assumed to be
	 * implicitly coherent regardless of PAT, so the write must always be
	 * seen.
	 */
	end = ktime_add_ms(ktime_get(), CLFLUSH_COH_TIME_MS);
	do {
		ret = clflush_coh_iter(test, m, src, dst, noncoh_pat, dst_pat,
				       iter++, false);
		iters++;
	} while (!ret && ktime_before(ktime_get(), end));

	if (ret < 0)
		goto out_dst;

	if (IS_DGFX(xe)) {
		if (ret)
			KUNIT_FAIL(test, "Missed CPU write in %d qwords at iteration %lu\n",
				   ret, iters);
		else
			kunit_info(test, "Tile %u: implicitly coherent in all %lu iterations\n",
				   tile->id, iters);
		/* No GPU clflush needed or supported on discrete. */
		goto out_dst;
	}

	if (!ret) {
		kunit_mark_skipped(test,
				   "No missed CPU write in %lu iterations; can't verify GPU clflush\n",
				   iters);
		goto out_dst;
	}
	kunit_info(test, "Tile %u: missed CPU write in %d qwords after %lu iterations\n",
		   tile->id, ret, iters);

	/* With GPU clflush in-between, the CPU write must always be seen. */
	iters = 0;
	end = ktime_add_ms(ktime_get(), CLFLUSH_COH_TIME_MS);
	do {
		ret = clflush_coh_iter(test, m, src, dst, noncoh_pat, dst_pat,
				       iter++, true);
		iters++;
	} while (!ret && ktime_before(ktime_get(), end));

	if (ret > 0)
		KUNIT_FAIL(test, "GPU clflush missed CPU write in %d qwords at iteration %lu\n",
			   ret, iters);
	else if (!ret)
		kunit_info(test, "Tile %u: GPU clflush captured CPU write in all %lu iterations\n",
			   tile->id, iters);

out_dst:
	xe_bo_unpin_map_no_vm(dst);
out_src:
	xe_bo_unpin_map_no_vm(src);
}

static void xe_migrate_clflush_coherency_kunit(struct kunit *test)
{
	struct xe_device *xe = test->priv;
	struct xe_tile *tile;
	int id;

	if (!IS_ENABLED(CONFIG_X86)) {
		kunit_skip(test, "Needs CPU clflush\n");
		return;
	}

	if (!IS_DGFX(xe) &&
	    xe->pat.idx[XE_CACHE_NONE_COH_1WAY] == XE_PAT_INVALID_IDX) {
		kunit_skip(test, "GPU clflush not supported\n");
		return;
	}

	guard(xe_pm_runtime)(xe);
	for_each_tile(tile, xe, id)
		clflush_coh_test_tile(test, tile);
}

static struct kunit_case xe_migrate_tests[] = {
	KUNIT_CASE_PARAM(xe_migrate_sanity_kunit, xe_pci_live_device_gen_param),
	KUNIT_CASE_PARAM(xe_validate_ccs_kunit, xe_pci_live_device_gen_param),
	KUNIT_CASE_PARAM(xe_migrate_access_memory_kunit, xe_pci_live_device_gen_param),
	KUNIT_CASE_PARAM(xe_migrate_clflush_kunit, xe_pci_live_device_gen_param),
	KUNIT_CASE_PARAM(xe_migrate_clflush_coherency_kunit, xe_pci_live_device_gen_param),
	{}
};

VISIBLE_IF_KUNIT
struct kunit_suite xe_migrate_test_suite = {
	.name = "xe_migrate",
	.test_cases = xe_migrate_tests,
	.init = xe_kunit_helper_xe_device_live_test_init,
};
EXPORT_SYMBOL_IF_KUNIT(xe_migrate_test_suite);
