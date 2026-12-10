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
	struct engine_activity ea = {};

	/* Stale state from a previous function-buffer epoch */
	ea.total = 1000;
	ea.active = 50;
	ea.running = true;
	ea.quanta = 4000;
	ea.quanta_ns = 5000;
	ea.quanta_remainder_ns = 99;
	ea.activity.change_num = 5;
	ea.activity.active_ticks = 42394497;
	ea.metadata.global_change_num = 5;
	ea.metadata.guc_tsc_frequency_hz = 19200000;

	engine_activity_reset(&ea, 12345);

	/* Raw cache cleared so a recycled change number cannot hide an update */
	KUNIT_EXPECT_EQ(test, ea.activity.change_num, 0);
	KUNIT_EXPECT_EQ(test, ea.activity.active_ticks, 0);
	KUNIT_EXPECT_EQ(test, ea.metadata.global_change_num, 0);
	KUNIT_EXPECT_FALSE(test, ea.running);
	KUNIT_EXPECT_EQ(test, ea.active, 0);
	KUNIT_EXPECT_EQ(test, ea.quanta_remainder_ns, 0);
	KUNIT_EXPECT_EQ(test, ea.last_cpu_ts, 12345);

	/* What was already reported, in-flight estimate included, is not lost */
	KUNIT_EXPECT_EQ(test, ea.total, 1050);
	KUNIT_EXPECT_EQ(test, ea.quanta, 4000);
	KUNIT_EXPECT_EQ(test, ea.quanta_ns, 5000);

	/* A device constant, keeps the quanta from dropping to zero */
	KUNIT_EXPECT_EQ(test, ea.metadata.guc_tsc_frequency_hz, 19200000);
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
