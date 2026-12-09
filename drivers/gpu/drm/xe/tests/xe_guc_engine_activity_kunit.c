// SPDX-License-Identifier: GPL-2.0 AND MIT
/*
 * Copyright © 2025 Intel Corporation
 */

#include <kunit/test.h>
#include <linux/vmalloc.h>

#define TEST_VFS	3

static void engine_activity_test_vfree(void *ptr)
{
	vfree(ptr);
}

static void engine_activity_test_init(struct kunit *test, struct xe_guc_engine_activity *ea)
{
	struct engine_activity_group *eag;

	/* A group is large, avoid a high-order contiguous allocation */
	eag = vzalloc((TEST_VFS + 2) * sizeof(*eag));
	KUNIT_ASSERT_NOT_NULL(test, eag);
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, engine_activity_test_vfree, eag));

	ea->eag = eag;
	ea->num_activity_group = TEST_VFS + 1;
	ea->device_eag = &eag[ea->num_activity_group];
}

static void engine_activity_source_cache_test(struct kunit *test)
{
	struct xe_guc_engine_activity ea = {};

	engine_activity_test_init(test, &ea);

	/* No VFs: function 0 uses the device cache and device buffer */
	KUNIT_EXPECT_TRUE(test, use_device_source(&ea, 0));
	KUNIT_EXPECT_PTR_EQ(test, engine_activity_group(&ea, 0), ea.device_eag);
	KUNIT_EXPECT_FALSE(test, use_device_source(&ea, 1));
	KUNIT_EXPECT_PTR_EQ(test, engine_activity_group(&ea, 1), &ea.eag[1]);

	/* VFs enabled: function 0 switches to its own cache */
	ea.num_functions = TEST_VFS + 1;
	KUNIT_EXPECT_FALSE(test, use_device_source(&ea, 0));
	KUNIT_EXPECT_PTR_EQ(test, engine_activity_group(&ea, 0), &ea.eag[0]);
	KUNIT_EXPECT_PTR_NE(test, engine_activity_group(&ea, 0), ea.device_eag);

	/* VFs disabled again: back to the untouched device cache */
	ea.num_functions = 0;
	KUNIT_EXPECT_PTR_EQ(test, engine_activity_group(&ea, 0), ea.device_eag);
}

static void engine_activity_inactive_function_test(struct kunit *test)
{
	struct xe_guc_engine_activity ea = {};

	/* No VFs: only function 0 may use a buffer, and that is the device one */
	KUNIT_EXPECT_FALSE(test, function_inactive(&ea, 0));
	KUNIT_EXPECT_TRUE(test, function_inactive(&ea, 1));
	KUNIT_EXPECT_TRUE(test, function_inactive(&ea, TEST_VFS));

	/* PF + 1 VF registered: the remaining VFs have no function buffer entry */
	ea.num_functions = 2;
	KUNIT_EXPECT_FALSE(test, function_inactive(&ea, 0));
	KUNIT_EXPECT_FALSE(test, function_inactive(&ea, 1));
	KUNIT_EXPECT_TRUE(test, function_inactive(&ea, 2));
	KUNIT_EXPECT_TRUE(test, function_inactive(&ea, TEST_VFS));

	/* All VFs registered */
	ea.num_functions = TEST_VFS + 1;
	KUNIT_EXPECT_FALSE(test, function_inactive(&ea, TEST_VFS));
}

static void engine_activity_reset_epoch_test(struct kunit *test)
{
	struct engine_activity *pf, *dev;
	struct xe_guc_engine_activity ea = {};

	engine_activity_test_init(test, &ea);

	dev = &ea.device_eag->engine[0][0];
	pf = &ea.eag[0].engine[0][0];

	/* Device cache holds the pre-switch count from the reported trace */
	dev->total = 38515173;
	dev->activity.active_ticks = 38515173;
	dev->activity.change_num = 7;
	dev->metadata.global_change_num = 7;

	/* Stale state from a previous function-buffer epoch */
	pf->total = 1000;
	pf->active = 50;
	pf->running = true;
	pf->quanta_remainder_ns = 99;
	pf->activity.change_num = 5;
	pf->activity.active_ticks = 42394497;
	pf->metadata.global_change_num = 5;
	pf->metadata.guc_tsc_frequency_hz = 19200000;

	engine_activity_reset(pf);

	/* Raw cache cleared so a recycled change number cannot hide an update */
	KUNIT_EXPECT_EQ(test, pf->activity.change_num, 0);
	KUNIT_EXPECT_EQ(test, pf->activity.active_ticks, 0);
	KUNIT_EXPECT_EQ(test, pf->metadata.global_change_num, 0);
	KUNIT_EXPECT_EQ(test, pf->metadata.guc_tsc_frequency_hz, 0);
	KUNIT_EXPECT_FALSE(test, pf->running);
	KUNIT_EXPECT_EQ(test, pf->active, 0);
	KUNIT_EXPECT_EQ(test, pf->quanta_remainder_ns, 0);
	KUNIT_EXPECT_NE(test, pf->last_cpu_ts, 0);

	/* What was already reported, in-flight estimate included, is not lost */
	KUNIT_EXPECT_EQ(test, pf->total, 1050);

	/* The device source is not touched by the function reset */
	KUNIT_EXPECT_EQ(test, dev->total, 38515173);
	KUNIT_EXPECT_EQ(test, dev->activity.active_ticks, 38515173);
	KUNIT_EXPECT_EQ(test, dev->activity.change_num, 7);
	KUNIT_EXPECT_EQ(test, dev->metadata.global_change_num, 7);
}

static struct kunit_case engine_activity_tests[] = {
	KUNIT_CASE(engine_activity_source_cache_test),
	KUNIT_CASE(engine_activity_inactive_function_test),
	KUNIT_CASE(engine_activity_reset_epoch_test),
	{}
};

static struct kunit_suite engine_activity_suite = {
	.name = "xe_guc_engine_activity",
	.test_cases = engine_activity_tests,
};

kunit_test_suite(engine_activity_suite);
