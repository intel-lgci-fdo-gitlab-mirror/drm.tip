// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/bitops.h>
#include <linux/configfs.h>
#include <linux/module.h>
#include <linux/cleanup.h>
#include <linux/find.h>
#include <linux/pci.h>
#include <linux/string.h>

#include "abi/guc_log_abi.h"
#include "instructions/xe_mi_commands.h"
#include "xe_configfs.h"
#include "xe_configfs_debug.h"
#include "xe_configfs_types.h"
#include "xe_gt_types.h"
#include "xe_guc_log.h"
#include "xe_hw_engine_types.h"
#include "xe_pci_types.h"

/**
 * DOC: Xe Configfs Debug Attributes
 *
 * Overview
 * ========
 *
 * The following configfs attributes are only available when the kernel is
 * built with ``CONFIG_DRM_XE_DEBUG=y``. They appear under the ``debug/``
 * subdirectory of each xe configfs device. They are intended for hardware
 * and driver debugging and are not stable ABI. Using them is "at your own
 * risk".
 *
 * See the top-level ``Xe Configfs`` documentation in ``xe_configfs.c``
 * for how to create, probe and remove configfs devices. Once a device
 * directory exists, the driver populates it with a ``debug/`` subdirectory
 * containing the entries described below::
 *
 *	/sys/kernel/config/xe/
 *	└── 0000:03:00.0
 *	    └── debug/
 *	        ├── ctx_restore_mid_bb
 *	        ├── ctx_restore_post_bb
 *	        ├── enable_multi_queue
 *	        ├── enable_psmi
 *	        ├── enable_vram_page_offline
 *	        ├── engines_allowed
 *	        ├── force_ocode_load
 *	        ├── gt_types_allowed
 *	        ├── guc_log_level
 *	        ├── guc_log_target
 *	        └── migrate_ulls_period_ms
 *
 * Configure Attributes
 * ====================
 *
 * Context restore BB
 * ------------------
 *
 * Allow to execute a batch buffer during any context switches. When the
 * GPU is restoring the context, it executes additional commands. It's useful
 * for testing additional workarounds and validating certain HW behaviors: it's
 * not intended for normal execution and will taint the kernel with TAINT_TEST
 * when used.
 *
 * The syntax allows to pass straight instructions to be executed by the engine
 * in a batch buffer or set specific registers.
 *
 * #. Generic instruction::
 *
 *	<engine-class> cmd <instr> [[dword0] [dword1] [...]]
 *
 * #. Simple register setting::
 *
 *	<engine-class> reg <address> <value>
 *
 * Commands are saved per engine class: all instances of that class will execute
 * those commands during context switch. The instruction, dword arguments,
 * addresses and values are in hex format like in the examples below.
 *
 * #. Execute a LRI command to write 0xDEADBEEF to register 0x4f10 after the
 *    normal context restore::
 *
 *	# echo 'rcs cmd 11000001 4F100 DEADBEEF' \
 *		> /sys/kernel/config/xe/0000:03:00.0/debug/ctx_restore_post_bb
 *
 * #. Execute a LRI command to write 0xDEADBEEF to register 0x4f10 at the
 *    beginning of the context restore::
 *
 *	# echo 'rcs cmd 11000001 4F100 DEADBEEF' \
 *		> /sys/kernel/config/xe/0000:03:00.0/debug/ctx_restore_mid_bb

 * #. Load certain values in a couple of registers (it can be used as a simpler
 *    alternative to the `cmd`) action::
 *
 *	# cat > /sys/kernel/config/xe/0000:03:00.0/debug/ctx_restore_post_bb <<EOF
 *	rcs reg 4F100 DEADBEEF
 *	rcs reg 4F104 FFFFFFFF
 *	EOF
 *
 *    .. note::
 *
 *       When using multiple lines, make sure to use a command that is
 *       implemented with a single write syscall, like HEREDOC.
 *
 * Currently this is implemented only for post and mid context restore and
 * these attributes can only be set before binding to the device.
 *
 * Enable multi-queue
 * ------------------
 *
 * Multi-queue support on the device is enabled by default where the
 * hardware supports it. Writing 0 force-disables multi-queue support:
 * multi-queue exec-queue group creation via ioctl is refused, and the
 * GuC feature is disabled::
 *
 *	# echo 0 > /sys/kernel/config/xe/0000:03:00.0/debug/enable_multi_queue
 *
 * This attribute can only be set before binding to the device.
 *
 * PSMI
 * ----
 *
 * Enable extra debugging capabilities to trace engine execution. Only useful
 * during early platform enabling and requires additional hardware connected.
 * Once it's enabled, additionals WAs are added and runtime configuration is
 * done via debugfs. Example to enable it::
 *
 *	# echo 1 > /sys/kernel/config/xe/0000:03:00.0/debug/enable_psmi
 *
 * This attribute can only be set before binding to the device.
 *
 * Enable VRAM page offline:
 * -------------------------
 *
 *  0, n, N, false - Disable vram page offline (Logging only)
 *  1, y, Y, true  - Enable vram page offline (Offlining is active - default)
 *
 *  Example to disable VRAM offline::
 *
 *      # echo 0 > /sys/kernel/config/xe/0000:03:00.0/debug/enable_vram_page_offline
 *
 * This attribute can only be set on CRI before binding to the device.
 *
 * Allowed engines:
 * ----------------
 *
 * Allow only a set of engine(s) to be available, disabling the other engines
 * even if they are available in hardware. This is applied after HW fuses are
 * considered on each tile. Examples:
 *
 * Allow only one render and one copy engines, nothing else::
 *
 *	# echo 'rcs0,bcs0' > /sys/kernel/config/xe/0000:03:00.0/debug/engines_allowed
 *
 * Allow only compute engines and first copy engine::
 *
 *	# echo 'ccs*,bcs0' > /sys/kernel/config/xe/0000:03:00.0/debug/engines_allowed
 *
 * Note that the engine names are the per-GT hardware names. On multi-tile
 * platforms, writing ``rcs0,bcs0`` to this file would allow the first render
 * and copy engines on each tile.
 *
 * The requested configuration may not be supported by the platform and driver
 * may fail to probe. For example: if at least one copy engine is expected to be
 * available for migrations, but it's disabled. This is intended for debugging
 * purposes only.
 *
 * This attribute can only be set before binding to the device.
 *
 * Force OCODE load:
 * -----------------
 *
 * With CONFIG_DRM_XE_DEBUG enabled, force an OCODE load at probe and resume
 * even if OCODE is already running. This attribute can only be set before
 * binding.
 *
 * Allowed GT types:
 * -----------------
 *
 * Allow only specific types of GTs to be detected and initialized by the
 * driver.  Any combination of GT types can be enabled/disabled, although
 * some settings will cause the device to fail to probe.
 *
 * Writes support both comma- and newline-separated input format. Reads
 * will always return one GT type per line. "primary" and "media" are the
 * GT type names supported by this interface.
 *
 * This attribute can only be set before binding to the device.
 *
 * Examples:
 *
 * Allow both primary and media GTs to be initialized and used.  This matches
 * the driver's default behavior::
 *
 *	# echo 'primary,media' > /sys/kernel/config/xe/0000:03:00.0/debug/gt_types_allowed
 *
 * Allow only the primary GT of each tile to be initialized and used,
 * effectively disabling the media GT if it exists on the platform::
 *
 *	# echo 'primary' > /sys/kernel/config/xe/0000:03:00.0/debug/gt_types_allowed
 *
 * Allow only the media GT of each tile to be initialized and used,
 * effectively disabling the primary GT.  **This configuration will cause
 * device probe failure on all current platforms, but may be allowed on
 * igpu platforms in the future**::
 *
 *	# echo 'media' > /sys/kernel/config/xe/0000:03:00.0/debug/gt_types_allowed
 *
 * Disable all GTs.  Only other GPU IP (such as display) is potentially usable.
 * **This configuration will cause device probe failure on all current
 * platforms, but may be allowed on igpu platforms in the future**::
 *
 *	# echo '' > /sys/kernel/config/xe/0000:03:00.0/debug/gt_types_allowed
 *
 * Migrate ULLS Period (ms)
 * ------------------------
 *
 * Migrate ULLS period, in milliseconds. This is the delay between entering
 * migrate ULLS (a continuously running batch) and exiting it. Migrate ULLS is
 * currently entered during page faults and SVM prefetch operations. Default 5,
 * zero indicates ULLS is disabled.
 *
 * How to disable migration ULLS:
 *
 *	# echo 0 > /sys/kernel/config/xe/0000:03:00.0/debug/migrate_ulls_period_ms
 *
 * This attribute can only be set before binding to the device.
 *
 * GuC log level:
 * --------------
 *
 * Set the GuC firmware logging verbosity for this device. Accepted values
 * match the ``guc_log_level`` module parameter:
 *
 *   - 0: disable
 *   - 1: normal (non-verbose)
 *   - 2..%GUC_LOG_LEVEL_MAX: verbose levels
 *
 * Example::
 *
 *	# echo 3 > /sys/kernel/config/xe/0000:03:00.0/debug/guc_log_level
 *
 * The default value is %XE_GUC_LOG_LEVEL_UNSET (-1), which means the value
 * of the ``guc_log_level`` module parameter is used. Any value greater
 * than -1 written to this attribute overrides the module parameter for
 * this device.
 *
 * This attribute can only be set before binding to the device.
 *
 * GuC log target:
 * ---------------
 *
 * Set the destination for the GuC log. 0 - memory only (default),
 * 1 - NPK only, 2 - memory + NPK. Example::
 *
 *	# echo 2 > /sys/kernel/config/xe/0000:03:00.0/debug/guc_log_target
 *
 * This attribute can only be set before binding to the device.
 *
 */

struct engine_info {
	const char *cls;
	u64 mask;
	enum xe_engine_class engine_class;
};

/* Some helpful macros to aid on the sizing of buffer allocation when parsing */
#define MAX_ENGINE_CLASS_CHARS 5
#define MAX_ENGINE_INSTANCE_CHARS 2

static const struct engine_info engine_info[] = {
	{ .cls = "rcs", .mask = XE_HW_ENGINE_RCS_MASK, .engine_class = XE_ENGINE_CLASS_RENDER },
	{ .cls = "bcs", .mask = XE_HW_ENGINE_BCS_MASK, .engine_class = XE_ENGINE_CLASS_COPY },
	{ .cls = "vcs", .mask = XE_HW_ENGINE_VCS_MASK, .engine_class = XE_ENGINE_CLASS_VIDEO_DECODE },
	{ .cls = "vecs", .mask = XE_HW_ENGINE_VECS_MASK, .engine_class = XE_ENGINE_CLASS_VIDEO_ENHANCE },
	{ .cls = "ccs", .mask = XE_HW_ENGINE_CCS_MASK, .engine_class = XE_ENGINE_CLASS_COMPUTE },
	{ .cls = "gsccs", .mask = XE_HW_ENGINE_GSCCS_MASK, .engine_class = XE_ENGINE_CLASS_OTHER },
};

static const struct {
	const char *name;
	enum xe_gt_type type;
} gt_types[] = {
	{ .name = "primary", .type = XE_GT_TYPE_MAIN },
	{ .name = "media", .type = XE_GT_TYPE_MEDIA },
};


static struct xe_config_group_device *find_device(struct pci_dev *pdev)
{
	return xe_configfs_find_group_device(pdev);
}

/**
 * xe_configfs_get_ctx_restore_mid_bb - get configfs ctx_restore_mid_bb setting
 * @pdev: pci device
 * @class: hw engine class
 * @cs: destination buffer for the batch, or NULL to only query the length
 * @max_len: capacity of @cs, in dwords
 *
 * Copy the configured batch into @cs while holding the configfs lock, so the
 * caller never gets a pointer to storage owned by the configfs group.
 *
 * Return: Number of dwords used in the mid_ctx_restore setting in configfs, or
 * -ENOSPC if it does not fit in @max_len
 */
ssize_t xe_configfs_get_ctx_restore_mid_bb(struct pci_dev *pdev,
					   enum xe_engine_class class,
					   u32 *cs, size_t max_len)
{
	struct xe_config_group_device *dev = find_device(pdev);
	ssize_t len;

	if (!dev)
		return 0;

	scoped_guard(mutex, &dev->lock) {
		len = dev->config.debug.ctx_restore_mid_bb[class].len;
		if (cs && len) {
			if (len > max_len)
				len = -ENOSPC;
			else
				memcpy(cs, dev->config.debug.ctx_restore_mid_bb[class].cs,
				       len * sizeof(u32));
		}
	}
	config_group_put(&dev->group);

	return len;
}

/**
 * xe_configfs_get_ctx_restore_post_bb - get configfs ctx_restore_post_bb setting
 * @pdev: pci device
 * @class: hw engine class
 * @cs: destination buffer for the batch, or NULL to only query the length
 * @max_len: capacity of @cs, in dwords
 *
 * Copy the configured batch into @cs while holding the configfs lock, so the
 * caller never gets a pointer to storage owned by the configfs group.
 *
 * Return: Number of dwords used in the post_ctx_restore setting in configfs, or
 * -ENOSPC if it does not fit in @max_len
 */
ssize_t xe_configfs_get_ctx_restore_post_bb(struct pci_dev *pdev,
					    enum xe_engine_class class,
					    u32 *cs, size_t max_len)
{
	struct xe_config_group_device *dev = find_device(pdev);
	ssize_t len;

	if (!dev)
		return 0;

	scoped_guard(mutex, &dev->lock) {
		len = dev->config.debug.ctx_restore_post_bb[class].len;
		if (cs && len) {
			if (len > max_len)
				len = -ENOSPC;
			else
				memcpy(cs, dev->config.debug.ctx_restore_post_bb[class].cs,
				       len * sizeof(u32));
		}
	}
	config_group_put(&dev->group);

	return len;
}

static bool wa_bb_read_advance(bool dereference, char **p,
			       const char *append, size_t len,
			       size_t *max_size)
{
	if (dereference) {
		if (len >= *max_size)
			return false;
		*max_size -= len;
		if (append)
			memcpy(*p, append, len);
	}

	*p += len;

	return true;
}

static ssize_t wa_bb_show(struct xe_config_group_device *dev,
			  struct wa_bb wa_bb[static XE_ENGINE_CLASS_MAX],
			  char *data, size_t sz)
{
	char *p = data;

	guard(mutex)(&dev->lock);

	for (size_t i = 0; i < ARRAY_SIZE(engine_info); i++) {
		enum xe_engine_class ec = engine_info[i].engine_class;
		size_t len;

		if (!wa_bb[ec].len)
			continue;

		len = snprintf(p, sz, "%s:", engine_info[i].cls);
		if (!wa_bb_read_advance(data, &p, NULL, len, &sz))
			return -ENOBUFS;

		for (size_t j = 0; j < wa_bb[ec].len; j++) {
			len = snprintf(p, sz, " %08x", wa_bb[ec].cs[j]);
			if (!wa_bb_read_advance(data, &p, NULL, len, &sz))
				return -ENOBUFS;
		}

		if (!wa_bb_read_advance(data, &p, "\n", 1, &sz))
			return -ENOBUFS;
	}

	if (!wa_bb_read_advance(data, &p, "", 1, &sz))
		return -ENOBUFS;

	/* Reserve one more to match check for '\0' */
	if (!data)
		p++;

	return p - data;
}

static ssize_t ctx_restore_mid_bb_show(struct config_item *item, char *page)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);

	return wa_bb_show(dev, dev->config.debug.ctx_restore_mid_bb, page, SZ_4K);
}

static ssize_t ctx_restore_post_bb_show(struct config_item *item, char *page)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);

	return wa_bb_show(dev, dev->config.debug.ctx_restore_post_bb, page, SZ_4K);
}

static void wa_bb_append(struct wa_bb *wa_bb, u32 val)
{
	if (wa_bb->cs)
		wa_bb->cs[wa_bb->len] = val;

	wa_bb->len++;
}

static ssize_t parse_hex(const char *line, u32 *pval)
{
	char numstr[12];
	const char *p;
	ssize_t numlen;

	p = line + strspn(line, " \t");
	if (!*p || *p == '\n')
		return 0;

	numlen = strcspn(p, " \t\n");
	if (!numlen || numlen >= sizeof(numstr) - 1)
		return -EINVAL;

	memcpy(numstr, p, numlen);
	numstr[numlen] = '\0';
	p += numlen;

	if (kstrtou32(numstr, 16, pval))
		return -EINVAL;

	return p - line;
}

static int parse_engine(const char *s, const char *end_chars, u64 *mask,
			const struct engine_info **pinfo);

/*
 * Parse lines with the format
 *
 *	<engine-class> cmd <u32> <u32...>
 *	<engine-class> reg <u32_addr> <u32_val>
 *
 * and optionally save them in @wa_bb[i].cs is non-NULL.
 *
 * Return the number of dwords parsed.
 */
static ssize_t parse_wa_bb_lines(const char *lines,
				 struct wa_bb wa_bb[static XE_ENGINE_CLASS_MAX])
{
	ssize_t dwords = 0, ret;
	const char *p;

	/*
	 * Each iteration consumes at least the engine class token if it doesn't
	 * error out, so the loop always makes progress without advancing @p.
	 */
	for (p = lines; *p;) {
		const struct engine_info *info = NULL;
		u32 val, val2;

		/* Also allow empty lines */
		p += strspn(p, " \t\n");
		if (!*p)
			break;

		ret = parse_engine(p, " \t\n", NULL, &info);
		if (ret < 0)
			return ret;

		p += ret;
		p += strspn(p, " \t");

		if (str_has_prefix(p, "cmd")) {
			for (p += strlen("cmd"); *p;) {
				ret = parse_hex(p, &val);
				if (ret < 0)
					return -EINVAL;
				if (!ret)
					break;

				p += ret;
				dwords++;
				wa_bb_append(&wa_bb[info->engine_class], val);
			}
		} else if (str_has_prefix(p, "reg")) {
			p += strlen("reg");
			ret = parse_hex(p, &val);
			if (ret <= 0)
				return -EINVAL;

			p += ret;
			ret = parse_hex(p, &val2);
			if (ret <= 0)
				return -EINVAL;

			p += ret;
			dwords += 3;
			wa_bb_append(&wa_bb[info->engine_class],
				     MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(1));
			wa_bb_append(&wa_bb[info->engine_class], val);
			wa_bb_append(&wa_bb[info->engine_class], val2);
		} else {
			return -EINVAL;
		}
	}

	return dwords;
}

static ssize_t wa_bb_store(struct wa_bb wa_bb[static XE_ENGINE_CLASS_MAX],
			   struct xe_config_group_device *dev,
			   const char *page, size_t len)
{
	/* tmp_wa_bb must match wa_bb's size */
	struct wa_bb tmp_wa_bb[XE_ENGINE_CLASS_MAX] = { };
	ssize_t count, class;
	u32 *tmp;

	/* 1. Count dwords - wa_bb[i].cs is NULL for all classes */
	count = parse_wa_bb_lines(page, tmp_wa_bb);
	if (count < 0)
		return count;

	guard(mutex)(&dev->lock);

	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	/*
	 * 2. Allocate a u32 array and set the pointers to the right positions
	 * according to the length of each class' wa_bb
	 */
	tmp = krealloc(wa_bb[0].cs, count * sizeof(u32), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	if (!count) {
		memset(wa_bb, 0, sizeof(tmp_wa_bb));
		return len;
	}

	for (class = 0, count = 0; class < XE_ENGINE_CLASS_MAX; ++class) {
		tmp_wa_bb[class].cs = tmp + count;
		count += tmp_wa_bb[class].len;
		tmp_wa_bb[class].len = 0;
	}

	/* 3. Parse wa_bb lines again, this time saving the values */
	count = parse_wa_bb_lines(page, tmp_wa_bb);
	if (count < 0)
		return count;

	memcpy(wa_bb, tmp_wa_bb, sizeof(tmp_wa_bb));

	return len;
}

static ssize_t ctx_restore_mid_bb_store(struct config_item *item,
					const char *data, size_t sz)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);

	return wa_bb_store(dev->config.debug.ctx_restore_mid_bb, dev, data, sz);
}

static ssize_t ctx_restore_post_bb_store(struct config_item *item,
					 const char *data, size_t sz)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);

	return wa_bb_store(dev->config.debug.ctx_restore_post_bb, dev, data, sz);
}

/**
 * xe_configfs_get_engines_allowed - get engine allowed mask from configfs
 * @pdev: pci device
 *
 * Return: engine mask with allowed engines set in configfs
 */
u64 xe_configfs_get_engines_allowed(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	u64 engines_allowed;

	if (!dev)
		return xe_configfs_device_defaults.debug.engines_allowed;

	scoped_guard(mutex, &dev->lock)
		engines_allowed = dev->config.debug.engines_allowed;
	config_group_put(&dev->group);

	return engines_allowed;
}

static ssize_t engines_allowed_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);
	char *p = page;

	for (size_t i = 0; i < ARRAY_SIZE(engine_info); i++) {
		u64 mask = engine_info[i].mask;

		if ((dev->debug.engines_allowed & mask) == mask) {
			p += sprintf(p, "%s*\n", engine_info[i].cls);
		} else if (mask & dev->debug.engines_allowed) {
			u16 bit0 = __ffs64(mask), bit;

			mask &= dev->debug.engines_allowed;

			for_each_set_bit(bit, (const unsigned long *)&mask, 64)
				p += sprintf(p, "%s%u\n", engine_info[i].cls,
					     bit - bit0);
		}
	}

	return p - page;
}

/*
 * Lookup engine_info. If @mask is not NULL, reduce the mask according to the
 * instance in @pattern.
 *
 * Examples of inputs:
 * - lookup_engine_info("rcs0", &mask): return "rcs" entry from @engine_info and
 *   mask == BIT_ULL(XE_HW_ENGINE_RCS0)
 * - lookup_engine_info("rcs*", &mask): return "rcs" entry from @engine_info and
 *   mask == XE_HW_ENGINE_RCS_MASK
 * - lookup_engine_info("rcs", NULL): return "rcs" entry from @engine_info
 */
static const struct engine_info *lookup_engine_info(const char *pattern, u64 *mask)
{
	for (size_t i = 0; i < ARRAY_SIZE(engine_info); i++) {
		u8 instance;
		u16 bit;

		if (!str_has_prefix(pattern, engine_info[i].cls))
			continue;

		pattern += strlen(engine_info[i].cls);
		if (!mask)
			return *pattern ? NULL : &engine_info[i];

		if (!strcmp(pattern, "*")) {
			*mask = engine_info[i].mask;
			return &engine_info[i];
		}

		if (kstrtou8(pattern, 10, &instance))
			return NULL;

		bit = __ffs64(engine_info[i].mask) + instance;
		if (bit >= fls64(engine_info[i].mask))
			return NULL;

		*mask = BIT_ULL(bit);
		return &engine_info[i];
	}

	return NULL;
}

static int parse_engine(const char *s, const char *end_chars, u64 *mask,
			const struct engine_info **pinfo)
{
	char buf[MAX_ENGINE_CLASS_CHARS + MAX_ENGINE_INSTANCE_CHARS + 1];
	const struct engine_info *info;
	size_t len;

	len = strcspn(s, end_chars);
	if (len >= sizeof(buf))
		return -EINVAL;

	memcpy(buf, s, len);
	buf[len] = '\0';

	info = lookup_engine_info(buf, mask);
	if (!info)
		return -ENOENT;

	if (pinfo)
		*pinfo = info;

	return len;
}

static ssize_t engines_allowed_store(struct config_item *item, const char *page,
				     size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	ssize_t patternlen, p;
	u64 mask, val = 0;

	for (p = 0; p < len; p += patternlen + 1) {
		patternlen = parse_engine(page + p, ",\n", &mask, NULL);
		if (patternlen < 0)
			return -EINVAL;

		val |= mask;
	}

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.engines_allowed = val;

	return len;
}

static u64 get_gt_types_allowed(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	u64 mask;

	if (!dev)
		return xe_configfs_device_defaults.debug.gt_types_allowed;

	scoped_guard(mutex, &dev->lock)
		mask = dev->config.debug.gt_types_allowed;
	config_group_put(&dev->group);

	return mask;
}

/**
 * xe_configfs_primary_gt_allowed - determine whether primary GTs are supported
 * @pdev: pci device
 *
 * Return: True if primary GTs are enabled, false if they have been disabled via
 *     configfs.
 */
bool xe_configfs_primary_gt_allowed(struct pci_dev *pdev)
{
	return get_gt_types_allowed(pdev) & BIT_ULL(XE_GT_TYPE_MAIN);
}

/**
 * xe_configfs_media_gt_allowed - determine whether media GTs are supported
 * @pdev: pci device
 *
 * Return: True if the media GTs are enabled, false if they have been disabled
 *     via configfs.
 */
bool xe_configfs_media_gt_allowed(struct pci_dev *pdev)
{
	return get_gt_types_allowed(pdev) & BIT_ULL(XE_GT_TYPE_MEDIA);
}

static ssize_t gt_types_allowed_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);
	char *p = page;

	for (size_t i = 0; i < ARRAY_SIZE(gt_types); i++)
		if (dev->debug.gt_types_allowed & BIT_ULL(gt_types[i].type))
			p += sprintf(p, "%s\n", gt_types[i].name);

	return p - page;
}

static ssize_t gt_types_allowed_store(struct config_item *item, const char *page,
				      size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	char *buf __free(kfree) = kstrdup(page, GFP_KERNEL);
	char *p = buf;
	u64 typemask = 0;

	if (!buf)
		return -ENOMEM;

	while (p) {
		char *typename = strsep(&p, ",\n");
		bool matched = false;

		if (typename[0] == '\0')
			continue;

		for (size_t i = 0; i < ARRAY_SIZE(gt_types); i++) {
			if (strcmp(typename, gt_types[i].name) == 0) {
				typemask |= BIT(gt_types[i].type);
				matched = true;
				break;
			}
		}

		if (!matched)
			return -EINVAL;
	}

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.gt_types_allowed = typemask;

	return len;
}

/**
 * xe_configfs_get_guc_log_level - get configfs guc_log_level setting
 * @pdev: pci device
 *
 * Returns the guc_log_level value configured via configfs. If the configfs
 * value is negative (the default is %XE_GUC_LOG_LEVEL_UNSET, -1), the value
 * of the ``guc_log_level`` module parameter is returned instead, allowing
 * the configfs entry to override the module parameter without affecting
 * users that rely solely on the module parameter.
 *
 * Return: GuC log level to use for this device.
 */
int xe_configfs_get_guc_log_level(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	int level = xe_modparam.guc_log_level;

	if (!dev)
		return level;

	scoped_guard(mutex, &dev->lock) {
		if (dev->config.debug.guc_log_level >= 0)
			level = dev->config.debug.guc_log_level;
	}
	config_group_put(&dev->group);

	return level;
}

static ssize_t guc_log_level_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%d\n", dev->debug.guc_log_level);
}

static ssize_t guc_log_level_store(struct config_item *item, const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	int val;
	int ret;

	ret = kstrtoint(page, 0, &val);
	if (ret)
		return ret;

	if (val > GUC_LOG_LEVEL_MAX)
		return -EINVAL;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.guc_log_level = val;

	return len;
}

/**
 * xe_configfs_get_migrate_ulls_period_ms - get configfs migrate_ulls_period_ms setting
 * @pdev: pci device
 *
 * Return: Migrate ULLS period in milliseconds (zero is disabled).
 */
u32 xe_configfs_get_migrate_ulls_period_ms(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	u32 ret;

	if (!dev)
		return xe_configfs_device_defaults.debug.migrate_ulls_period_ms;

	scoped_guard(mutex, &dev->lock)
		ret = dev->config.debug.migrate_ulls_period_ms;
	config_group_put(&dev->group);

	return ret;
}

static ssize_t migrate_ulls_period_ms_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%u\n", dev->debug.migrate_ulls_period_ms);
}

static ssize_t migrate_ulls_period_ms_store(struct config_item *item,
					    const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	u32 val;
	int ret;

	ret = kstrtou32(page, 0, &val);
	if (ret)
		return ret;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.migrate_ulls_period_ms = val;

	return len;
}

/**
 * xe_configfs_get_guc_log_target - get configfs GuC log target attribute
 * @pdev: pci device
 *
 * Return: guc_log_target attribute in configfs
 */
u8 xe_configfs_get_guc_log_target(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	u8 target;

	if (!dev)
		return xe_configfs_device_defaults.debug.guc_log_target;

	scoped_guard(mutex, &dev->lock)
		target = dev->config.debug.guc_log_target;
	config_group_put(&dev->group);

	return target;
}

static ssize_t guc_log_target_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%u\n", dev->debug.guc_log_target);
}

static ssize_t guc_log_target_store(struct config_item *item, const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	u8 guc_log_target;
	int ret;

	ret = kstrtou8(page, 0, &guc_log_target);
	if (ret)
		return ret;

	if (guc_log_target > GUC_LOG_TARGET_MAX)
		return -EINVAL;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.guc_log_target = guc_log_target;

	return len;
}

/**
 * xe_configfs_get_enable_multi_queue - get configfs enable_multi_queue setting
 * @pdev: pci device
 *
 * Return: true if multi-queue is enabled for this device (the default),
 * false if it has been force-disabled via configfs.
 */
bool xe_configfs_get_enable_multi_queue(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	bool ret;

	if (!dev)
		return true;

	scoped_guard(mutex, &dev->lock)
		ret = dev->config.debug.enable_multi_queue;
	config_group_put(&dev->group);

	return ret;
}

static ssize_t enable_multi_queue_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%d\n", dev->debug.enable_multi_queue);
}

static ssize_t enable_multi_queue_store(struct config_item *item, const char *page,
					size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	bool val;
	int ret;

	ret = kstrtobool(page, &val);
	if (ret)
		return ret;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.enable_multi_queue = val;

	return len;
}

/**
 * xe_configfs_get_psmi_enabled - get configfs enable_psmi setting
 * @pdev: pci device
 *
 * Return: enable_psmi setting in configfs
 */
bool xe_configfs_get_psmi_enabled(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	bool ret;

	if (!dev)
		return false;

	scoped_guard(mutex, &dev->lock)
		ret = dev->config.debug.enable_psmi;
	config_group_put(&dev->group);

	return ret;
}

static ssize_t enable_psmi_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%d\n", dev->debug.enable_psmi);
}

static ssize_t enable_psmi_store(struct config_item *item, const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	bool val;
	int ret;

	ret = kstrtobool(page, &val);
	if (ret)
		return ret;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.enable_psmi = val;

	return len;
}

/**
 * xe_configfs_get_enable_vram_page_offline - get configfs enable_vram_page_offline setting
 * @pdev: pci device
 *
 * Return: enable_vram_page_offline setting in configfs
 */
bool xe_configfs_get_enable_vram_page_offline(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	bool ret;

	if (!dev)
		return xe_configfs_device_defaults.debug.enable_vram_page_offline;

	scoped_guard(mutex, &dev->lock)
		ret = dev->config.debug.enable_vram_page_offline;
	config_group_put(&dev->group);

	return ret;
}

static ssize_t enable_vram_page_offline_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%s\n", str_yes_no(dev->debug.enable_vram_page_offline));
}

static ssize_t enable_vram_page_offline_store(struct config_item *item,
					      const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	bool val;
	int ret;

	ret = kstrtobool(page, &val);
	if (ret)
		return ret;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.enable_vram_page_offline = val;

	return len;
}

bool xe_configfs_get_force_ocode_load(struct pci_dev *pdev)
{
	struct xe_config_group_device *dev = find_device(pdev);
	bool force_load;

	if (!dev)
		return xe_configfs_device_defaults.debug.force_ocode_load;

	scoped_guard(mutex, &dev->lock)
		force_load = dev->config.debug.force_ocode_load;
	config_group_put(&dev->group);

	return force_load;
}

static ssize_t force_ocode_load_show(struct config_item *item, char *page)
{
	struct xe_config_device *dev = xe_configfs_subgroup_to_device(item);

	return sprintf(page, "%d\n", dev->debug.force_ocode_load);
}

static ssize_t force_ocode_load_store(struct config_item *item, const char *page, size_t len)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);
	bool force_load;
	int ret;

	ret = kstrtobool(page, &force_load);
	if (ret)
		return ret;

	guard(mutex)(&dev->lock);
	if (xe_configfs_is_bound(dev))
		return -EBUSY;

	dev->config.debug.force_ocode_load = force_load;

	return len;
}

CONFIGFS_ATTR(, ctx_restore_mid_bb);
CONFIGFS_ATTR(, ctx_restore_post_bb);
CONFIGFS_ATTR(, engines_allowed);
CONFIGFS_ATTR(, gt_types_allowed);
CONFIGFS_ATTR(, guc_log_level);
CONFIGFS_ATTR(, migrate_ulls_period_ms);
CONFIGFS_ATTR(, guc_log_target);
CONFIGFS_ATTR(, enable_multi_queue);
CONFIGFS_ATTR(, enable_psmi);
CONFIGFS_ATTR(, enable_vram_page_offline);
CONFIGFS_ATTR(, force_ocode_load);

static struct configfs_attribute *xe_configfs_debug_attrs[] = {
	&attr_ctx_restore_mid_bb,
	&attr_ctx_restore_post_bb,
	&attr_engines_allowed,
	&attr_gt_types_allowed,
	&attr_guc_log_level,
	&attr_migrate_ulls_period_ms,
	&attr_guc_log_target,
	&attr_enable_multi_queue,
	&attr_enable_psmi,
	&attr_enable_vram_page_offline,
	&attr_force_ocode_load,
	NULL,
};
static bool xe_configfs_debug_is_visible(struct config_item *item,
					 const struct configfs_attribute *attr, int n)
{
	struct xe_config_group_device *dev = xe_configfs_subgroup_to_group_device(item);

	if (attr == &attr_enable_vram_page_offline) {
		if (!dev->desc->is_dgfx || dev->desc->platform != XE_CRESCENTISLAND)
			return false;
	}

	return true;
}

static struct configfs_group_operations xe_configfs_debug_group_ops = {
	.is_visible	= xe_configfs_debug_is_visible,
};

const struct config_item_type xe_configfs_debug_type = {
	.ct_attrs	= xe_configfs_debug_attrs,
	.ct_group_ops	= &xe_configfs_debug_group_ops,
	.ct_owner	= THIS_MODULE,
};

/**
 * xe_configfs_debug_release_config - release debug-specific config resources
 * @config: xe config device structure
 *
 * Frees any memory allocated for debug configfs parameters.
 */
void xe_configfs_debug_release_config(struct xe_config_device *config)
{
	int i;

	for (i = 0; i < XE_ENGINE_CLASS_MAX; i++) {
		kfree(config->debug.ctx_restore_mid_bb[i].cs);
		kfree(config->debug.ctx_restore_post_bb[i].cs);
	}
}
