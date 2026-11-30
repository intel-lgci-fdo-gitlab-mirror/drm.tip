/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2023-2024 Intel Corporation
 */

#ifndef _XE_PCI_SRIOV_H_
#define _XE_PCI_SRIOV_H_

struct pci_dev;

#ifdef CONFIG_PCI_IOV
int xe_pci_sriov_configure(struct pci_dev *pdev, int num_vfs);
struct pci_dev *xe_pci_sriov_get_vf_pdev(struct pci_dev *pdev, unsigned int vfid);
void xe_pci_sriov_save_vfs_state(struct pci_dev *pdev);
void xe_pci_sriov_restore_vfs_state(struct pci_dev *pdev);
#else
static inline int xe_pci_sriov_configure(struct pci_dev *pdev, int num_vfs)
{
	return 0;
}

static inline void xe_pci_sriov_save_vfs_state(struct pci_dev *pdev)
{
}

static inline void xe_pci_sriov_restore_vfs_state(struct pci_dev *pdev)
{
}
#endif

#endif
