/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2025 Intel Corporation
 */
#ifndef _XE_CONFIGFS_H_
#define _XE_CONFIGFS_H_

#include <linux/bits.h>
#include <linux/limits.h>
#include <linux/types.h>

#include "xe_configfs_types.h"
#include "xe_defaults.h"
#include "xe_hw_engine_types.h"
#include "xe_module.h"

struct config_item;
struct pci_dev;
struct xe_config_group_device;

/**
 * DOC: survivability_mode configfs bits
 *
 * The survivability_mode attribute is a bitmap so that additional
 * survivability behaviors can be requested independently in the future.
 * %XE_CONFIGFS_SURVIVABILITY_ENABLE is currently the only defined bit, so
 * the attribute still only accepts 0 and 1.
 */
#define XE_CONFIGFS_SURVIVABILITY_ENABLE	BIT(0)
#define XE_CONFIGFS_SURVIVABILITY_MASK		XE_CONFIGFS_SURVIVABILITY_ENABLE

extern const struct xe_config_device xe_configfs_device_defaults;

/**
 * xe_configfs_to_group_device() - Cast a config_item to &xe_config_group_device.
 * @item: the &config_item embedded in the device group
 *
 * The @item must be the top-level device group's cg_item, not a subgroup item.
 * Use xe_configfs_subgroup_to_group_device() for subgroup show/store callbacks.
 *
 * Return: pointer to the enclosing &xe_config_group_device.
 */
static inline struct xe_config_group_device *
xe_configfs_to_group_device(struct config_item *item)
{
	return container_of(to_config_group(item), struct xe_config_group_device, group);
}

/**
 * xe_configfs_to_device() - Cast a config_item to &xe_config_device.
 * @item: the &config_item embedded in the device group
 *
 * Convenience wrapper around xe_configfs_to_group_device().
 *
 * Return: pointer to the &xe_config_device nested in the group.
 */
static inline struct xe_config_device *xe_configfs_to_device(struct config_item *item)
{
	return &xe_configfs_to_group_device(item)->config;
}

/**
 * xe_configfs_subgroup_to_group_device() - Cast a subgroup item to &xe_config_group_device.
 * @item: the &config_item of a subgroup (e.g. sriov or debug)
 *
 * In configfs, show/store callbacks for a subgroup's attributes receive the
 * subgroup's cg_item, whose parent is the device group's cg_item.
 * This helper walks up one level to return the enclosing device group.
 *
 * Return: pointer to the enclosing &xe_config_group_device.
 */
static inline struct xe_config_group_device *
xe_configfs_subgroup_to_group_device(struct config_item *item)
{
	return xe_configfs_to_group_device(item->ci_parent);
}

/**
 * xe_configfs_subgroup_to_device() - Cast a subgroup item to &xe_config_device.
 * @item: the &config_item of a subgroup (e.g. sriov or debug)
 *
 * Convenience wrapper for a subgroup item to get the &xe_config_device.
 *
 * Return: pointer to the &xe_config_device nested in the parent device group.
 */
static inline struct xe_config_device *
xe_configfs_subgroup_to_device(struct config_item *item)
{
	return xe_configfs_to_device(item->ci_parent);
}

bool xe_configfs_is_bound(struct xe_config_group_device *dev);
struct xe_config_group_device *xe_configfs_find_group_device(struct pci_dev *pdev);
int xe_configfs_init(void);
void xe_configfs_exit(void);
void xe_configfs_check_device(struct pci_dev *pdev);
u8 xe_configfs_get_survivability_mode(struct pci_dev *pdev);
u32 xe_configfs_get_bad_page_decay_secs(struct pci_dev *pdev);
#ifdef CONFIG_PCI_IOV
unsigned int xe_configfs_get_max_vfs(struct pci_dev *pdev);
bool xe_configfs_admin_only_pf(struct pci_dev *pdev);
#endif

#endif
