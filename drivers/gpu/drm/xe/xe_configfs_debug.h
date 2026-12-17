/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */
#ifndef _XE_CONFIGFS_DEBUG_H_
#define _XE_CONFIGFS_DEBUG_H_

#include <linux/bits.h>
#include <linux/limits.h>
#include <linux/types.h>

#include "xe_defaults.h"
#include "xe_hw_engine_types.h"
#include "xe_module.h"

struct pci_dev;
struct xe_config_device;

#if IS_ENABLED(CONFIG_DRM_XE_DEBUG)
extern const struct config_item_type xe_configfs_debug_type;
void xe_configfs_debug_release_config(struct xe_config_device *config);
ssize_t xe_configfs_get_ctx_restore_mid_bb(struct pci_dev *pdev,
					   enum xe_engine_class class,
					   u32 *cs, size_t max_len);
ssize_t xe_configfs_get_ctx_restore_post_bb(struct pci_dev *pdev,
					    enum xe_engine_class class,
					    u32 *cs, size_t max_len);
u64 xe_configfs_get_engines_allowed(struct pci_dev *pdev);
bool xe_configfs_primary_gt_allowed(struct pci_dev *pdev);
bool xe_configfs_media_gt_allowed(struct pci_dev *pdev);
int xe_configfs_get_guc_log_level(struct pci_dev *pdev);
u32 xe_configfs_get_migrate_ulls_period_ms(struct pci_dev *pdev);
u8 xe_configfs_get_guc_log_target(struct pci_dev *pdev);
bool xe_configfs_get_enable_multi_queue(struct pci_dev *pdev);
bool xe_configfs_get_psmi_enabled(struct pci_dev *pdev);
bool xe_configfs_get_enable_vram_page_offline(struct pci_dev *pdev);
bool xe_configfs_get_force_ocode_load(struct pci_dev *pdev);
#else
/* Without the debug configfs group, return the driver defaults. */
static inline void xe_configfs_debug_release_config(struct xe_config_device *config) { }
static inline ssize_t xe_configfs_get_ctx_restore_mid_bb(struct pci_dev *pdev,
							 enum xe_engine_class class,
							 u32 *cs, size_t max_len) { return 0; }
static inline ssize_t xe_configfs_get_ctx_restore_post_bb(struct pci_dev *pdev,
							  enum xe_engine_class class,
							  u32 *cs, size_t max_len) { return 0; }
static inline u64 xe_configfs_get_engines_allowed(struct pci_dev *pdev) { return U64_MAX; }
static inline bool xe_configfs_primary_gt_allowed(struct pci_dev *pdev) { return true; }
static inline bool xe_configfs_media_gt_allowed(struct pci_dev *pdev) { return true; }
static inline int xe_configfs_get_guc_log_level(struct pci_dev *pdev)
{
	return xe_modparam.guc_log_level;
}
static inline u32 xe_configfs_get_migrate_ulls_period_ms(struct pci_dev *pdev) { return 5; }
static inline u8 xe_configfs_get_guc_log_target(struct pci_dev *pdev)
{
	return XE_DEFAULT_GUC_LOG_TARGET;
}
static inline bool xe_configfs_get_enable_multi_queue(struct pci_dev *pdev) { return true; }
static inline bool xe_configfs_get_psmi_enabled(struct pci_dev *pdev) { return false; }
static inline bool xe_configfs_get_enable_vram_page_offline(struct pci_dev *pdev) { return true; }
static inline bool xe_configfs_get_force_ocode_load(struct pci_dev *pdev) { return false; }
#endif

#endif /* _XE_CONFIGFS_DEBUG_H_ */
