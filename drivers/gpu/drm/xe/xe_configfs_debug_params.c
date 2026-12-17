// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

/*
 * Auto-generated debug configfs parameters.
 *
 * This file expands XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH() (defined in
 * xe_configfs_debug_params.h) to define the show/store handlers and
 * configfs_attribute objects for every parameter in the list.
 *
 * Per-type ops generators are provided for the simple scalar types
 * supported by &struct xe_configfs_debug_params: int, bool, u8, u16,
 * u32, u64. The integer template is parameterised on the kstrto helper
 * and the printf format string; bool gets its own template because
 * kstrtobool() has a different signature.
 *
 * Each store handler invokes the per-parameter validator (a
 * function-like macro from the X-macro list), allowing range or
 * sentinel checks to be expressed declaratively next to the parameter
 * definition.
 *
 * Generated configfs_attribute objects are non-static so that
 * xe_configfs_debug.c can reference them by symbol (attr_<name>) when
 * assembling its xe_configfs_debug_attrs[] array and its is_visible()
 * callback.
 *
 * Setting these parameters taints the kernel since these are intended
 * for debug and testing purposes only.
 */

#include <linux/cleanup.h>
#include <linux/configfs.h>
#include <linux/kernel.h>
#include <linux/panic.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "xe_configfs_debug_params.h"
#include "xe_configfs.h"
#include "xe_configfs_debug.h"

#define _XE_PARAM_DEFINE_OPS_NUMERIC(_T, _name, _kstrto, _fmt, _validator) \
static ssize_t _name##_show(struct config_item *item, char *page) \
{ \
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item); \
	return sprintf(page, _fmt "\n", dev->debug.params._name); \
} \
static ssize_t _name##_store(struct config_item *item, const char *page, size_t len) \
{ \
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item); \
	XE_PARAM_TYPE_##_T val; \
	int ret = _kstrto(page, 0, &val); \
	if (ret) \
		return ret; \
	ret = _validator(val); \
	if (ret) \
		return ret; \
	guard(mutex)(&dev->lock); \
	if (xe_configfs_is_bound(dev)) \
		return -EBUSY; \
	dev->config.debug.params._name = val; \
	add_taint(TAINT_TEST, LOCKDEP_STILL_OK); \
	return len; \
}

#define _XE_PARAM_DEFINE_OPS_int(_name, _validator) \
	_XE_PARAM_DEFINE_OPS_NUMERIC(int, _name, kstrtoint, "%d", _validator)
#define _XE_PARAM_DEFINE_OPS_u8(_name, _validator) \
	_XE_PARAM_DEFINE_OPS_NUMERIC(u8,  _name, kstrtou8,  "%u", _validator)
#define _XE_PARAM_DEFINE_OPS_u16(_name, _validator) \
	_XE_PARAM_DEFINE_OPS_NUMERIC(u16, _name, kstrtou16, "%u", _validator)
#define _XE_PARAM_DEFINE_OPS_u32(_name, _validator) \
	_XE_PARAM_DEFINE_OPS_NUMERIC(u32, _name, kstrtou32, "%u", _validator)
#define _XE_PARAM_DEFINE_OPS_u64(_name, _validator) \
	_XE_PARAM_DEFINE_OPS_NUMERIC(u64, _name, kstrtou64, "%llu", _validator)
#define _XE_PARAM_DEFINE_OPS_bool(_name, _validator) \
static ssize_t _name##_show(struct config_item *item, char *page) \
{ \
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item); \
	return sprintf(page, "%d\n", dev->debug.params._name); \
} \
static ssize_t _name##_store(struct config_item *item, const char *page, size_t len) \
{ \
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item); \
	bool val; \
	int ret = kstrtobool(page, &val); \
	if (ret) \
		return ret; \
	ret = _validator(val); \
	if (ret) \
		return ret; \
	guard(mutex)(&dev->lock); \
	if (xe_configfs_is_bound(dev)) \
		return -EBUSY; \
	dev->config.debug.params._name = val; \
	add_taint(TAINT_TEST, LOCKDEP_STILL_OK); \
	return len; \
}

#define _XE_PARAM_DEFINE_OPS(_T, _name, _def, _validator, _vis) \
	_XE_PARAM_DEFINE_OPS_##_T(_name, _validator)
XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(_XE_PARAM_DEFINE_OPS)

/*
 * Define the configfs_attribute objects. These are non-static so they
 * can be referenced from xe_configfs_debug.c.
 */
#define _XE_PARAM_DEFINE_ATTR(_T, _name, _def, _val, _vis) \
struct configfs_attribute attr_##_name = {                              \
	.ca_name	= __stringify(_name),                           \
	.ca_owner	= THIS_MODULE,                                  \
	.ca_mode	= 0644,                                         \
	.show		= _name##_show,                                 \
	.store		= _name##_store,                                \
};

XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(_XE_PARAM_DEFINE_ATTR)
