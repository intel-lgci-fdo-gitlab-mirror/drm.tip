/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_CONFIGFS_DEBUG_PARAMS_H_
#define _XE_CONFIGFS_DEBUG_PARAMS_H_

#include <linux/configfs.h>
#include <linux/errno.h>
#include <linux/types.h>

#include "abi/guc_log_abi.h"
#include "xe_defaults.h"
#include "xe_guc_fwif.h"
#include "xe_guc_log.h"

/*
 * Internal type/format aliases resolved by XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH().
 *
 * Each parameter declares its type using one of these tokens; the helper
 * macros below and in xe_configfs_debug_params.c resolve the token to the
 * underlying C type, printf format, and kstrto helper.
 *
 * Supported type tokens: int, bool, u8, u16, u32, u64. Add new types by
 * defining matching XE_PARAM_TYPE_<token> and XE_PARAM_FMT_<token> here,
 * plus an ops generator in xe_configfs_debug_params.c.
 */
#define XE_PARAM_TYPE_int		int
#define XE_PARAM_TYPE_bool		bool
#define XE_PARAM_TYPE_u8		u8
#define XE_PARAM_TYPE_u16		u16
#define XE_PARAM_TYPE_u32		u32
#define XE_PARAM_TYPE_u64		u64

#define XE_PARAM_FMT_int		"%d"
#define XE_PARAM_FMT_bool		"%d"
#define XE_PARAM_FMT_u8			"%u"
#define XE_PARAM_FMT_u16		"%u"
#define XE_PARAM_FMT_u32		"%u"
#define XE_PARAM_FMT_u64		"%llu"

/*
 * Per-parameter validators
 *
 * A validator is a function-like macro that takes the (already-parsed)
 * typed value and expands to an int expression: 0 if the value is
 * acceptable, a negative errno (typically -EINVAL) otherwise.
 *
 * XE_PARAM_VALIDATE_NONE is the no-op validator for parameters whose
 * full type range is acceptable.
 */
#define XE_PARAM_VALIDATE_NONE(_v)		(0)

#define XE_PARAM_VALIDATE_GUC_LOG_LEVEL(_v) \
	((((_v) < 0) || ((_v) <= GUC_LOG_LEVEL_MAX)) ? 0 : -EINVAL)
#define XE_PARAM_VALIDATE_GUC_LOG_TARGET(_v) \
	(((_v) <= GUC_LOG_TARGET_MAX) ? 0 : -EINVAL)

/**
 * XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH - iterate over debug configfs params
 * @param: function-like macro called as
 *	   ``param(type, name, default, validator, visibility)``
 *
 *   type:      parameter type token, one of {int, bool, u8, u16, u32, u64}
 *   name:      parameter name; appears as a configfs file at
 *              /sys/kernel/config/xe/<bdf>/debug/<name>
 *   default:   initial/default value of the parameter
 *   validator: function-like macro ``v -> int`` returning 0 or a negative
 *              errno; use XE_PARAM_VALIDATE_NONE when no extra constraints
 *              apply beyond the underlying type's range
 *   visibility: function-like macro ``item -> bool`` returning true when
 *              the attribute should be visible; evaluated in
 *              xe_configfs_debug.c where the platform descriptor is
 *              accessible; use XE_PARAM_VISIBLE_ALWAYS for unconditional
 *              visibility
 *
 * To add a new debug-only configfs parameter, append a single line to
 * this list. The infrastructure auto-generates the struct member,
 * default initialization, configfs attribute (show/store), inclusion in
 * the debug attrs[] array, and the diagnostic dump in
 * dump_custom_dev_config().
 *
 * The driver-facing xe_configfs_get_<name>() accessor is intentionally
 * not generated, so it can be found with cscope/grep and carry its own
 * kernel-doc. If the rest of the driver needs to read the parameter,
 * hand-write the accessor in xe_configfs_debug.c using
 * XE_CONFIGFS_DEBUG_PARAM_GET() for its body, and add its prototype and
 * CONFIG_DRM_XE_DEBUG=n stub to xe_configfs_debug.h.
 *
 * Generated configfs files use the default permissions provided by the
 * configfs core (read-write); a system administrator can restrict them
 * at runtime if needed.
 */
#define XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(param) \
	param(int,  guc_log_level,          XE_GUC_LOG_LEVEL_UNSET,    XE_PARAM_VALIDATE_GUC_LOG_LEVEL,  XE_PARAM_VISIBLE_ALWAYS) \
	param(u32,  migrate_ulls_period_ms, 5,                         XE_PARAM_VALIDATE_NONE,           XE_PARAM_VISIBLE_ALWAYS) \
	param(u8,   guc_log_target,         XE_DEFAULT_GUC_LOG_TARGET, XE_PARAM_VALIDATE_GUC_LOG_TARGET, XE_PARAM_VISIBLE_ALWAYS) \
	param(bool, enable_multi_queue,     true,                      XE_PARAM_VALIDATE_NONE,           XE_PARAM_VISIBLE_ALWAYS) \
	param(bool, enable_psmi,            false,                     XE_PARAM_VALIDATE_NONE,           XE_PARAM_VISIBLE_ALWAYS) \
	param(bool, force_ocode_load,       false,                     XE_PARAM_VALIDATE_NONE,           XE_PARAM_VISIBLE_ALWAYS)

/* Generate the struct that backs all debug params in xe_config_device. */
#define _XE_PARAM_MEMBER(_T, _name, _def, _val, _vis) XE_PARAM_TYPE_##_T _name;
struct xe_configfs_debug_params {
	XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(_XE_PARAM_MEMBER)
};

#undef _XE_PARAM_MEMBER

/*
 * Designated-initializer fragment for &xe_configfs_device_defaults. Use as:
 *
 *	.debug.params = {
 *		XE_CONFIGFS_DEBUG_PARAMS_DEFAULTS
 *	},
 */
#define _XE_PARAM_DEFAULT_INIT(_T, _name, _def, _val, _vis)	._name = (_def),
#define XE_CONFIGFS_DEBUG_PARAMS_DEFAULTS \
	XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(_XE_PARAM_DEFAULT_INIT)

/*
 * Forward declarations of the per-parameter configfs_attribute objects.
 *
 * The objects themselves are defined in xe_configfs_debug_params.c (as
 * non-static so they can be referenced from xe_configfs_debug.c's
 * xe_configfs_debug_attrs[] array and is_visible() callback). They live
 * in the same translation unit as the X-macro-generated show/store
 * handlers; consumers should reference them via attr_<name>.
 */
#define _XE_PARAM_DECLARE_ATTR(_T, _name, _def, _val, _vis) \
	extern struct configfs_attribute attr_##_name;
XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH(_XE_PARAM_DECLARE_ATTR)
#undef _XE_PARAM_DECLARE_ATTR

/*
 * Helper used by xe_configfs_debug.c to splice the auto-generated
 * attribute pointers into its xe_configfs_debug_attrs[] array.
 */
#define XE_PARAM_ATTR_PTR(_T, _name, _def, _val, _vis) &attr_##_name,

/**
 * XE_CONFIGFS_DEBUG_PARAM_GET - read a debug configfs parameter
 * @_pdev: &struct pci_dev to look up
 * @_name: parameter name from XE_CONFIGFS_DEBUG_PARAMS_FOR_EACH()
 *
 * Body helper for the hand-written xe_configfs_get_<name>() accessors.
 * Looks up the configfs device group matching @_pdev and reads @_name
 * under the group lock, dropping the group reference afterwards. If no
 * group exists, the parameter's default from &xe_configfs_device_defaults
 * is used instead.
 *
 * Callers must include xe_configfs.h.
 *
 * Return: the effective value of @_name, typed as the parameter.
 */
#define XE_CONFIGFS_DEBUG_PARAM_GET(_pdev, _name) ({				\
	struct xe_config_group_device *__dev =					\
		xe_configfs_find_group_device(_pdev);				\
	typeof_member(struct xe_configfs_debug_params, _name) __val;		\
										\
	if (__dev) {								\
		scoped_guard(mutex, &__dev->lock)				\
			__val = __dev->config.debug.params._name;		\
		config_group_put(&__dev->group);				\
	} else {								\
		__val = xe_configfs_device_defaults.debug.params._name;		\
	}									\
	__val;									\
})

#endif /* _XE_CONFIGFS_DEBUG_PARAMS_H_ */
