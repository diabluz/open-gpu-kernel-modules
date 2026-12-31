/*
 * SPDX-FileCopyrightText: Copyright (c) 2019-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "nv-pci-table.h"
#include "nv-pci-types.h"
#include "nv-pci.h"
#include "nv-msi.h"
#include "nv-hypervisor.h"
#include "nv-reg.h"
#include "nv-tegra-clk.h"
#include "nvstatuscodes.h"

#define NV_TDISP_AER_DVSEC0_OFFSET          0x0af8U
#define NV_TDISP_AER_TDI_STATE_SHIFT        30U
#define NV_TDISP_AER_TDI_STATE_MASK         0x3U
#define NV_TDISP_AER_TDI_STATE_ERROR        0x3U
#define NV_TDISP_AER_XID                    79U
#define NV_TDISP_AER_TDI_STATE(_dvsec0)                                \
    (((_dvsec0) >> NV_TDISP_AER_TDI_STATE_SHIFT) &                    \
     NV_TDISP_AER_TDI_STATE_MASK)

#if defined(NV_VGPU_KVM_BUILD)
#include "nv-vgpu-vfio-interface.h"
#endif
#include <linux/completion.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/kthread.h>
#include <linux/sort.h>
#include <linux/pm_runtime.h>

#if defined(NV_SEQ_READ_ITER_PRESENT)
#include <linux/seq_file.h>
#include <linux/kernfs.h>
#endif

#include "detect-self-hosted.h"

#if !defined(NV_BUS_TYPE_HAS_IOMMU_OPS)
#include <linux/iommu.h>
#endif
#if NV_IS_EXPORT_SYMBOL_GPL_pci_ats_supported
#include <linux/pci-ats.h>
#endif

extern int NVreg_ExcludeAllGpus;

static void
nv_check_and_exclude_gpu(
    nvidia_stack_t *sp,
    nv_state_t *nv
)
{
    char *uuid_str;

    if (NVreg_ExcludeAllGpus)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "Excluding all GPUs as requested\n");
        nv->flags |= NV_FLAG_EXCLUDE;
        return;
    }

    uuid_str = rm_get_gpu_uuid(sp, nv);
    if (uuid_str == NULL)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "Unable to read UUID");
        return;
    }

    if (nv_is_uuid_in_gpu_exclusion_list(uuid_str))
    {
        NV_STATUS rm_status = rm_exclude_adapter(sp, nv);
        if (rm_status != NV_OK)
        {
            NV_DEV_PRINTF_STATUS(NV_DBG_ERRORS, nv, rm_status,
                          "Failed to exclude GPU %s", uuid_str);
            goto done;
        }
        nv->flags |= NV_FLAG_EXCLUDE;
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "Excluded GPU %s successfully\n",
                      uuid_str);
    }

done:
    os_free_mem(uuid_str);
}

static bool
nv_pcie_is_cxl(struct pci_dev *pdev)
{
#ifdef NV_PCIE_IS_CXL_PRESENT
    return pcie_is_cxl(pdev);
#elif NV_IS_EXPORT_SYMBOL_GPL_pci_find_dvsec_capability
    u16 dvsec, cap;
    dvsec = pci_find_dvsec_capability(pdev, PCI_VENDOR_ID_CXL, PCI_DVSEC_CXL_FLEXBUS_PORT);
    if (!dvsec)
        return false;
    pci_read_config_word(pdev, dvsec + PCI_DVSEC_CXL_FLEXBUS_PORT_STATUS, &cap);
    return (cap & PCI_DVSEC_CXL_FLEXBUS_PORT_STATUS_CACHE) || (cap & PCI_DVSEC_CXL_FLEXBUS_PORT_STATUS_MEM);
#else
    return false;
#endif
}

static int
nv_cxl_get_hdm_base_addr
(
    struct pci_dev *pdev,
    NvU64 *hdm_base_addr,
    NvU64 *hdm_size
)
{
#if NV_IS_EXPORT_SYMBOL_GPL_pci_find_dvsec_capability
    void __iomem *comp_base = NULL, *hdm_base = NULL;
    u32 reg_lo, reg_hi, cap_array, cap_count, hdr, cap_id, offset;
    u32 hdm_cap, base_low, base_high, size_low, size_high, ctrl_reg;
    u32 dvsec_hdr;
    u64 base_addr, size;
    int dvsec_pos, regloc, bar, i;
    bool committed;

    /* Find CXL Register Locator DVSEC */
    dvsec_pos = pci_find_dvsec_capability(pdev, PCI_VENDOR_ID_CXL,
                                          PCI_DVSEC_CXL_REG_LOCATOR);

    if (!dvsec_pos)
        return -ENXIO;

    pci_read_config_dword(pdev, dvsec_pos + PCI_DVSEC_HEADER1, &dvsec_hdr);

    if (((dvsec_hdr >> 16) & 0xFFFF) == PCI_VENDOR_ID_CXL &&
        (dvsec_hdr & 0xFFFF) == PCI_DVSEC_CXL_REG_LOCATOR)
    {
        nv_printf(NV_DBG_INFO, "NVRM: Found CXL Register Locator DVSEC at 0x%x\n", dvsec_pos);
    }

    /* Find component register block in DVSEC */
    regloc = dvsec_pos + PCI_DVSEC_CXL_REG_LOCATOR_BLOCK1;

    /* Read first register block entry */
    pci_read_config_dword(pdev, regloc, &reg_lo);
    pci_read_config_dword(pdev, regloc + 4, &reg_hi);

    /* Check if it's a component register block */
    if (((reg_lo & PCI_DVSEC_CXL_REG_LOCATOR_BLOCK_ID) >> 8) != NV_CXL_REGLOC_RBI_COMPONENT)
    {
        nv_printf(NV_DBG_INFO, "NVRM: First register block is not component type\n");
        return -ENODEV;
    }

    /* Extract BAR and offset */
    bar = reg_lo & PCI_DVSEC_CXL_REG_LOCATOR_BIR;
    offset = ((u64)reg_hi << 32) | (reg_lo & PCI_DVSEC_CXL_REG_LOCATOR_BLOCK_OFF_LOW);

    /* Map component registers */
    comp_base = ioremap(pci_resource_start(pdev, bar) + offset, pci_resource_len(pdev, bar) - offset);

    if (!comp_base)
    {
        nv_printf(NV_DBG_INFO, "NVRM: Failed to map component registers\n");
        return -ENOMEM;
    }

    /* Find HDM capability in component registers */
    cap_array = readl(comp_base + NV_CXL_CM_OFFSET + NV_CXL_CM_CAP_HDR_OFFSET);

    /* Validate capability header */
    if ((cap_array & NV_CXL_CM_CAP_HDR_ID_MASK) != NV_CM_CAP_HDR_CAP_ID)
    {
        nv_printf(NV_DBG_INFO, "NVRM: Invalid component capability header\n");
        goto err_unmap;
    }

    cap_count = (cap_array & NV_CXL_CM_CAP_HDR_ARRAY_SIZE_MASK) >> 24;
    nv_printf(NV_DBG_INFO, "NVRM: Found %u component capabilities\n", cap_count);

    /* Search for HDM capability */
    hdm_base = NULL;
    for (i = 1; i <= cap_count; i++)
    {
        hdr = readl(comp_base + NV_CXL_CM_OFFSET + i * 0x4);
        cap_id = hdr & NV_CXL_CM_CAP_HDR_ID_MASK;
        offset = (hdr & NV_CXL_CM_CAP_PTR_MASK) >> 20;

        if (cap_id == NV_CXL_CM_CAP_CAP_ID_HDM)
        {
            hdm_base = comp_base + NV_CXL_CM_OFFSET + offset;
            nv_printf(NV_DBG_INFO, "NVRM: Found HDM capability at offset 0x%x\n", offset);
            break;
        }
    }

    if (!hdm_base)
    {
        nv_printf(NV_DBG_INFO, "NVRM: HDM capability not found\n");
        goto err_unmap;
    }

    /* Read HDM capability register */
    hdm_cap = readl(hdm_base + NV_CXL_HDM_DECODER_CAP_OFFSET);
    dev_info(&pdev->dev, "HDM capability register: 0x%08x\n", hdm_cap);

    /* Read HDM decoder 0 registers */
    base_low = readl(hdm_base + NV_CXL_HDM_DECODER0_BASE_LOW_OFFSET(0));
    base_high = readl(hdm_base + NV_CXL_HDM_DECODER0_BASE_HIGH_OFFSET(0));
    size_low = readl(hdm_base + NV_CXL_HDM_DECODER0_SIZE_LOW_OFFSET(0));
    size_high = readl(hdm_base + NV_CXL_HDM_DECODER0_SIZE_HIGH_OFFSET(0));
    ctrl_reg = readl(hdm_base + NV_CXL_HDM_DECODER0_CTRL_OFFSET(0));

    base_addr = ((u64)base_high << 32) | base_low;
    size = ((u64)size_high << 32) | size_low;

    nv_printf(NV_DBG_INFO, "HDM Decoder 0 base : 0x%llx\n", base_addr);
    nv_printf(NV_DBG_INFO, "HDM Decoder 0 size : 0x%llx\n", size);

    committed = !!(ctrl_reg & NV_CXL_HDM_DECODER0_CTRL_COMMITTED);

    if (committed)
    {
        nv_printf(NV_DBG_INFO, "NVRM: HDM Decoder 0 is active and configured\n");
        *hdm_base_addr = base_addr;
        *hdm_size = size;
    }
    else
    {
        nv_printf(NV_DBG_INFO, "NVRM: HDM Decoder 0 is not active\n");
        goto err_unmap;
    }

    iounmap(comp_base);
    return 0;

err_unmap:
    iounmap(comp_base);
#endif
    return -ENODEV;
}

static int
nv_cxl_init_core
(
    struct pci_dev *pci_dev,
    nv_linux_state_t *nvl
)
{
#if defined(NV_CXL_INIT_SUPPORTED) && NV_IS_EXPORT_SYMBOL_GPL_pci_find_dvsec_capability
    struct nv_cxl *cxl;
    struct range range;
    u16 dvsec;
    u64 capacity;
    u32 size_hi, size_lo;
    int rc;

    if (!nv_pcie_is_cxl(pci_dev))
        return -ENODEV;

    dvsec = pci_find_dvsec_capability(pci_dev, PCI_VENDOR_ID_CXL,
                                      PCI_DVSEC_CXL_DEVICE);
    if (!dvsec)
        return -ENODEV;

    /* Create a cxl_dev_state embedded in nv_cxl; no mailbox. */
    cxl = devm_cxl_dev_state_create(&pci_dev->dev, CXL_DEVTYPE_DEVMEM,
                                    pci_dev->dev.id, dvsec, struct nv_cxl,
                                    cxlds, false);
    if (IS_ERR_OR_NULL(cxl))
        return IS_ERR(cxl) ? PTR_ERR(cxl) : -ENOMEM;

    rc = cxl_pci_setup_regs(pci_dev, CXL_REGLOC_RBI_COMPONENT,
                            &cxl->cxlds.reg_map);
    if (rc) {
        nv_printf(NV_DBG_INFO, "No component registers\n");
        return rc;
    }

    if (!cxl->cxlds.reg_map.component_map.hdm_decoder.valid) {
        nv_printf(NV_DBG_INFO, "Expected HDM component register not found\n");
        return -ENODEV;
    }

    /*
     * Initialize the DPA resource tree with the device's memory capacity so
     * that cxl_port can call devm_cxl_dpa_reserve() when it probes the
     * endpoint decoder.
     *
     * Read capacity from the first DVSEC Range Size register; a single
     * committed decoder exposes the full capacity in Range 0.
     */
    if (pci_read_config_dword(pci_dev,
                              dvsec + PCI_DVSEC_CXL_RANGE_SIZE_HIGH(0),
                              &size_hi) ||
        pci_read_config_dword(pci_dev,
                              dvsec + PCI_DVSEC_CXL_RANGE_SIZE_LOW(0),
                              &size_lo)) {
        nv_printf(NV_DBG_INFO, "CXL: failed to read DVSEC range size\n");
        return -EIO;
    }
    capacity = ((u64)size_hi << 32) | (size_lo & PCI_DVSEC_CXL_MEM_SIZE_LOW);
    if (!capacity) {
        nv_printf(NV_DBG_INFO, "CXL: DVSEC reports zero capacity\n");
        return -ENODEV;
    }

    if (cxl_set_capacity(&cxl->cxlds, capacity)) {
        nv_printf(NV_DBG_INFO, "CXL: dpa capacity setup failed\n");
        return -ENOSPC;
    }

    /*
     * Set media ready explicitly; there is no mailbox nor a dedicated CXL
     * register for this on a type-2 accelerator.
     */
    cxl->cxlds.media_ready = true;

    cxl->cxlmd = devm_cxl_add_memdev(&cxl->cxlds, NULL);
    if (IS_ERR_OR_NULL(cxl->cxlmd))
    {
        nv_printf(NV_DBG_INFO, "CXL accel memdev creation failed\n");
        return IS_ERR(cxl->cxlmd) ? PTR_ERR(cxl->cxlmd) : -ENOMEM;
    }

    nvl->cxl = cxl;

    /*
     * cxl_get_committed_decoder() drops its device reference before
     * returning, so neither cxled nor nv_region carries a reference of its
     * own. They are only valid while cxl_mem stays bound to this memdev.
     * That is not enforced here - devm_cxl_add_memdev() is called with a
     * NULL attach argument, so cxl_mem attachment is optional and a memdev
     * can be returned before the CXL topology is ready. Treat a failed
     * lookup as "CXL not usable" and fall back, rather than assuming these
     * pointers outlive the probe.
     */
    cxl->cxled = cxl_get_committed_decoder(cxl->cxlmd, &cxl->nv_region);
    if (IS_ERR_OR_NULL(cxl->cxled))
    {
        rc = IS_ERR(cxl->cxled) ? PTR_ERR(cxl->cxled) : -ENODEV;
        nv_printf(NV_DBG_INFO, "CXL committed decoder lookup failed.\n");

        return rc;
    }

    if (cxl->nv_region == NULL)
    {
        nv_printf(NV_DBG_INFO, "CXL found committed decoder without a region\n");
        return -ENODEV;
    }

    rc = cxl_get_region_range(cxl->nv_region, &range);
    if (rc != 0)
    {
        nv_printf(NV_DBG_INFO, "CXL getting region params from committed decoder failed\n");

        return rc;
    }

    nvl->coherent_link_info.gpu_mem_pa   = range.start;
    nvl->coherent_link_info.gpu_mem_size = range_len(&range);
    nv_printf(NV_DBG_INFO, "CXL committed decoder: HPA base=0x%llx size=0x%llx\n",
              range.start, range_len(&range));

    return 0;
#else
    return -ENODEV;
#endif
}

static int
nv_cxl_init
(
    nv_linux_state_t *nvl
)
{
    struct pci_dev *pci_dev = nvl->pci_dev;
    nv_state_t *nv = NV_STATE_PTR(nvl);
    int rc;

    if (!nv_pcie_is_cxl(pci_dev))
        return 0;

    NV_DEV_PRINTF(NV_DBG_INFO, nv, "Detected as a CXL device\n");
    nv->is_cxl_dev = NV_TRUE;

#if defined(NV_CXL_INIT_SUPPORTED)
    rc = nv_cxl_init_core(pci_dev, nvl);
    if (rc == 0)
        return 0;

    NV_DEV_PRINTF(NV_DBG_INFO, nv,
                  "CXL subsystem init failed, falling back to direct HDM decoder read\n");
#endif

    rc = nv_cxl_get_hdm_base_addr(pci_dev,
                                  &nvl->coherent_link_info.gpu_mem_pa,
                                  &nvl->coherent_link_info.gpu_mem_size);
    if (rc != 0)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "Cannot get CXL coherent link info.\n");
    }

    return rc;
}

/*
 * Release this device's CXL state.
 *
 * unregister_region selects how the discovered committed region is treated:
 *
 *   NV_TRUE  - device removal. This driver is the last consumer of the
 *              region, so tear it down along with the rest of the state.
 *   NV_FALSE - probe failure. The committed region is discovered, not
 *              created here: cxl_get_committed_decoder() returns a region
 *              that the CXL framework and the platform already own. Tearing
 *              it down because RM failed to probe would destroy topology
 *              that other consumers - and our own subsequent reprobe -
 *              still depend on, and it does not come back on reprobe.
 */
static void
nv_cxl_cleanup
(
    nv_linux_state_t *nvl,
    NvBool unregister_region
)
{
#if defined(NV_CXL_INIT_SUPPORTED)
    struct nv_cxl *cxl = nvl->cxl;

    if (!cxl)
        return;

    if (unregister_region && (cxl->nv_region != NULL))
    {
        cxl_unregister_region(cxl->nv_region);
    }

    cxl->nv_region = NULL;
    nvl->cxl = NULL;
#endif
}

static NvBool nv_treat_missing_irq_as_error(void)
{
#if defined(NV_LINUX_PCIE_MSI_SUPPORTED)
    return (nv_get_hypervisor_type() != OS_HYPERVISOR_HYPERV);
#else
    return NV_TRUE;
#endif
}

static void nv_get_pci_sysfs_config
(
    struct pci_dev *pci_dev,
    nv_linux_state_t *nvl
)
{
#if NV_FILESYSTEM_ACCESS_AVAILABLE
    char filename[50];
    int ret;

    ret = snprintf(filename, sizeof(filename),
                   "/sys/bus/pci/devices/%04x:%02x:%02x.0/config",
                   NV_PCI_DOMAIN_NUMBER(pci_dev),
                   NV_PCI_BUS_NUMBER(pci_dev),
                   NV_PCI_SLOT_NUMBER(pci_dev));
    if (ret > 0 && ret < sizeof(filename))
    {
        struct file *file = filp_open(filename, O_RDONLY, 0);
        if (!IS_ERR(file))
        {
#if defined(NV_SEQ_READ_ITER_PRESENT)
            /*
             * Sanity check for confirming if file path is mounted over
             * sysfs file system.
             */
            if ((file->f_inode != NULL) && (file->f_inode->i_sb != NULL) &&
                (strcmp(file->f_inode->i_sb->s_id, "sysfs") == 0))
            {
                struct seq_file *sf = file->private_data;

                /*
                 * Sanity check for confirming if 'file->private_data'
                 * actually points to 'struct seq_file'.
                 */
                if ((sf != NULL) && (sf->file == file) && (sf->op == NULL))
                {
                    struct kernfs_open_file *of = sf->private;

                    /*
                     * Sanity check for confirming if 'sf->private'
                     * actually points to 'struct kernfs_open_file'.
                     */
                    if ((of != NULL) && (of->file == file) &&
                        (of->seq_file == sf))
                    {
                        nvl->sysfs_config_file = file;
                    }
                }
            }

            if (nvl->sysfs_config_file == NULL)
            {
                filp_close(file, NULL);
            }
#else
            nvl->sysfs_config_file = file;
#endif
        }
    }
#endif
}

/*
 * Manifest disarm list: BDFs whose before-bind resize pass failed to
 * reach the manifest target.  Valid for the lifetime of this module
 * load; see nv_resize_pcie_bars() for why.
 */
#define NV_MAX_REBAR_PLAN    16

struct nv_rebar_disarm {
    unsigned int domain;
    u8 bus;
    u8 devfn;
};
static struct nv_rebar_disarm g_nv_rebar_disarmed[NV_MAX_REBAR_PLAN];
static int g_nv_rebar_n_disarmed;

static bool nv_rebar_manifest_disarmed(const struct pci_dev *dev)
{
    int i;

    for (i = 0; i < g_nv_rebar_n_disarmed; i++)
    {
        if (g_nv_rebar_disarmed[i].domain == pci_domain_nr(dev->bus) &&
            g_nv_rebar_disarmed[i].bus   == dev->bus->number &&
            g_nv_rebar_disarmed[i].devfn == dev->devfn)
            return true;
    }
    return false;
}

static void nv_rebar_manifest_arm_disable(const struct pci_dev *dev)
{
    if (nv_rebar_manifest_disarmed(dev))
        return;
    if (g_nv_rebar_n_disarmed >= NV_MAX_REBAR_PLAN)
        return;
    g_nv_rebar_disarmed[g_nv_rebar_n_disarmed].domain = pci_domain_nr(dev->bus);
    g_nv_rebar_disarmed[g_nv_rebar_n_disarmed].bus    = dev->bus->number;
    g_nv_rebar_disarmed[g_nv_rebar_n_disarmed].devfn  = dev->devfn;
    g_nv_rebar_n_disarmed++;
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: %s manifest target disarmed for this load.\n",
        pci_name(dev));
}

/*
 * M15 #7: the default DESIRABLE BAR1 growth target when the manifest
 * states none (per-device or global).  Declared by the operator
 * 2026-12-31; provenance = the certified era's desirable size - the
 * largest power of two <= the 20G framebuffers of the fleet the era
 * was certified on (BAR1 beyond FB is dead aperture, and FB size is
 * not visible to the OS side at geometry decision time, so the
 * desirable half of the formula is declaration, not derivation).
 * The measured fabric ceiling caps it wherever the ceiling is
 * meaningful, and the device's own ReBAR capability table always
 * caps it; growth-only stays the callers' discipline.
 */
#define NV_REBAR_DEFAULT_TARGET_MB 16384

static u64 nv_rebar_derived_target(struct pci_dev *self);
static u64 nv_rebar_fabric_ceiling(struct pci_dev *self);

static int nv_resize_pcie_bars(struct pci_dev *pci_dev) {
#if defined(NV_PCI_REBAR_GET_POSSIBLE_SIZES_PRESENT)
    u16 cmd;
    int r, old_size, requested_size, i;
    unsigned long sizes;
    u64 limit_bytes = ~(u64)0;
    u64 cap_bytes;
    NvU32 target_mb = 0;
    NvBool target_found = NV_FALSE;
    NV_STATUS target_status;
    int ret = 0;
#if NV_IS_EXPORT_SYMBOL_PRESENT_pci_find_host_bridge
    struct pci_host_bridge *host;
#endif

    if (NVreg_EnableResizableBar == 0)
    {
        nv_printf(NV_DBG_INFO, "NVRM: resizable BAR disabled by regkey, skipping\n");
        return 0;
    }

    /*
     * Manifest disarm (boot-4 arm47c post-mortem): when the before-bind
     * resize pass FAILED to place a GPU at its manifest target, it
     * restored ctrl to the old size - but this probe-time path runs for
     * EVERY bind, including the udev coldplug bind right after insmod,
     * and happily re-inflated the just-restored 64M BAR1 back to the
     * 8G manifest target; pci_assign_unassigned_bus_resources then
     * repacked the branch windows OVER the healthy sibling's placed
     * 8G BAR1 (kernel sibling repacks are broken on this fabric -
     * see the aliasing law), producing a live decode collision and a
     * dead RM adapter init.  A failed pass therefore DISARMS the
     * manifest for its devices until the next module load; the success
     * path is self-disarming (old_size == requested_size below).
     */
    if (nv_rebar_manifest_disarmed(pci_dev))
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: %04x:%02x:%02x.%x: manifest target DISARMED by this load's resize pass (placement at that size failed); leaving BAR1 unchanged.\n",
            NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
            NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
        return 0;
    }

    // Check if BAR1 has PCIe rebar capabilities
    sizes = pci_rebar_get_possible_sizes(pci_dev, NV_GPU_BAR1);
    if (sizes == 0) {
        /* ReBAR not available. Nothing to do. */
        return 0;
    }

    /* Save the current size, just in case things go wrong */
    old_size = pci_rebar_bytes_to_size(pci_resource_len(pci_dev, NV_GPU_BAR1));

    /*
     * Select the largest supported size not exceeding the planner's VRAM
     * target and/or NVreg_ResizableBarMaxMB.  The early PCI probe cannot query
     * RM's actual FB size; the planner obtains it from the bound runtime GPU
     * and supplies it as an OS-only, BDF-scoped target.  A target or cap never
     * shrinks an already-large BAR: it only limits a resize requested here.
     */
    target_status = nv_get_resizable_bar_target_mb(pci_dev, &target_mb, &target_found);
    if (target_status != NV_OK)
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: Invalid ResizableBarTargetMB entry; leaving BAR1 unchanged.\n");
        return 0;
    }

    if (target_found) {
        limit_bytes = (u64)target_mb * 1024 * 1024;
    } else {
        /* M15 #7: no manifest target - the declared desirable default,
         * capped by the measured ceiling and the card's ReBAR table. */
        u64 der = nv_rebar_derived_target(pci_dev);

        if (der != 0) {
            limit_bytes = der;
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s default BAR1 target %lluM (no manifest target)\n",
                pci_name(pci_dev), der >> 20);
        }
    }

    /*
     * M15 #6: the measured fabric ceiling CAPS the limit (see
     * nv_rebar_fabric_ceiling for the two regimes).  The typed or
     * derived target is the DESIRABLE size; where the fabric says
     * less, the scan below picks the largest supported size under
     * the capped limit - a graceful step-down, never a forced
     * intermediate size, never a failed resize.  A ceiling of 0 is
     * "fabric unknown" = no cap: the live-certed typed path.
     */
    if (NVreg_ResizableBarMaxMB != 0)
    {
        cap_bytes = (u64)NVreg_ResizableBarMaxMB * 1024 * 1024;
        if ((limit_bytes == ~(u64)0) || (cap_bytes < limit_bytes))
            limit_bytes = cap_bytes;
    }

    /*
     * M15 #6 (reordered by #7): the measured fabric ceiling CAPS the
     * limit.  The typed, global, or default-desired target is the
     * DESIRABLE size; where the fabric says less, the size scan below
     * steps down gracefully (largest supported under the capped
     * limit), never a forced intermediate, never a shrink; ceiling 0
     * = fabric unknown = no cap.  Applied after every declared limit
     * source (target, NVreg_ResizableBarMaxMB) and strictly BEFORE
     * the size scan, so the cap always bounds the selected size and
     * the printed limit is the one the scan will honor.
     */
    {
        u64 ceil = nv_rebar_fabric_ceiling(pci_dev);

        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: fabric-ceiling: %s ceiling %lluM limit %lluM would-cap=%s\n",
            pci_name(pci_dev), ceil >> 20,
            (limit_bytes == ~(u64)0) ? (u64)0 : (limit_bytes >> 20),
            ((ceil != 0) && (limit_bytes != ~(u64)0) &&
             (ceil < limit_bytes)) ? "yes" : "no");

        if ((ceil != 0) && ((limit_bytes == ~(u64)0) ||
                            (ceil < limit_bytes)))
            limit_bytes = ceil;
    }

    requested_size = fls(sizes) - 1;
    if (limit_bytes != ~(u64)0)
    {
        if (pci_rebar_size_to_bytes(old_size) > limit_bytes)
        {
            nv_printf(NV_DBG_INFO,
                "NVRM: BAR1 VRAM/cap limit is below current size; leaving BAR1 unchanged.\n");
            return 0;
        }

        for (i = requested_size; i >= 0; i--)
        {
            if (test_bit(i, &sizes) &&
                pci_rebar_size_to_bytes(i) <= limit_bytes)
                break;
        }
        if (i < 0 || i < old_size)
        {
            nv_printf(NV_DBG_INFO,
                "NVRM: No supported BAR1 size within the VRAM/cap limit; leaving BAR1 unchanged.\n");
            return 0;
        }
        requested_size = i;

        /* Neither the ENOSPC fallback nor recovery may exceed the limit. */
        for (i = fls(sizes) - 1; i > requested_size; i--)
            clear_bit(i, &sizes);
    }

    if (old_size == requested_size) {
        nv_printf(NV_DBG_INFO, "NVRM: %04x:%02x:%02x.%x: BAR1 already at requested size.\n",
            NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
            NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
        return 0;
    }
#if NV_IS_EXPORT_SYMBOL_PRESENT_pci_find_host_bridge
    /* If the kernel will refuse us, don't even try to resize,
       but give an informative error */
    host = pci_find_host_bridge(pci_dev->bus);
    if (host->preserve_config) {
        nv_printf(NV_DBG_INFO, "NVRM: Not resizing BAR because the firmware forbids moving windows.\n");
        return 0;
    }
#endif
    nv_printf(NV_DBG_INFO, "NVRM: %04x:%02x:%02x.%x: Attempting to resize BAR1.\n",
        NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
        NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

    /* Disable memory decoding - required by the kernel APIs */
    pci_read_config_word(pci_dev, PCI_COMMAND, &cmd);
    pci_write_config_word(pci_dev, PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);

    /* Release BAR1 */
    pci_release_resource(pci_dev, NV_GPU_BAR1);

    /* Release BAR3 - we don't want to resize it, it's in the same bridge, so we'll want to move it */
    pci_release_resource(pci_dev, NV_GPU_BAR3);

resize:
    /* Attempt to resize BAR1 to the largest supported size */
#if defined(NV_PCI_RESIZE_RESOURCE_HAS_EXCLUDE_BARS_ARG)
    r = pci_resize_resource(pci_dev, NV_GPU_BAR1, requested_size, 0);
#else
    r = pci_resize_resource(pci_dev, NV_GPU_BAR1, requested_size);
#endif

    if (r) {
        if (r == -ENOSPC)
        {
            /* Step through smaller supported sizes, but never below the
             * original size.  Sizes above a runtime cap were cleared above. */
            if (requested_size > old_size)
            {
                clear_bit(requested_size, &sizes);
                requested_size = fls(sizes) - 1;
                if (requested_size >= old_size)
                    goto resize;
            }
            nv_printf(NV_DBG_ERRORS, "NVRM: No address space to allocate resized BAR1.\n");
        }
        else if (r == -EOPNOTSUPP)
        {
            nv_printf(NV_DBG_WARNINGS, "NVRM: BAR resize resource not supported.\n");
        }
        else
        {
            nv_printf(NV_DBG_WARNINGS, "NVRM: BAR resizing failed with error `%d`.\n", r);
        }
    }

    /* Re-attempt assignment of PCIe resources */
    pci_assign_unassigned_bus_resources(pci_dev->bus);

    if ((pci_resource_flags(pci_dev, NV_GPU_BAR1) & IORESOURCE_UNSET) ||
        (pci_resource_flags(pci_dev, NV_GPU_BAR3) & IORESOURCE_UNSET)) {
        if (requested_size != old_size) {
            /* Try to get the BAR back with the original size */
            requested_size = old_size;
            goto resize;
        }
        /* Something went horribly wrong and the kernel didn't manage to re-allocate BAR1.
           This is unlikely (because we had space before), but can happen. */
        nv_printf(NV_DBG_ERRORS, "NVRM: FATAL: Failed to re-allocate BAR1.\n");
        ret = -ENODEV;
    }

    /* Re-enable memory decoding */
    pci_write_config_word(pci_dev, PCI_COMMAND, cmd);

    return ret;
#else
    nv_printf(NV_DBG_INFO, "NVRM: Resizable BAR is not supported on this kernel version.\n");
    return 0;
#endif /* NV_PCI_REBAR_GET_POSSIBLE_SIZES_PRESENT */
}

/*
 * Pre-bind BAR geometry work: when armed per-device manifests request a
 * BAR1 larger than the current BIOS placement, perform the growth here,
 * while no target GPU is bound to any driver.  This is an in-driver port
 * of the externally proven two-stage recipe:
 *
 *  1. rebar_v5b: program the ReBAR BAR1 entry, then the "D3cold latch":
 *     remove the NVIDIA GPU + audio endpoints FIRST, settle, then remove
 *     the switch subtree under (never including) the bus-0 root ports,
 *     then rescan the root bus so sizing latches at power-on.  Dropping
 *     bridges with endpoints still attached is what hangs GPU logic on
 *     this box (observed twice: bus-0 bridge removal with endpoints in
 *     place left GPUs link-up but MMIO-dead, power-cycle required).
 *  2. rebar_v25: the kernel's root-bus rescan under-sizes nested bridge
 *     windows on this topology, so after the rescan, verify every planned
 *     device is fully placed at the planned size; for any that is not,
 *     size and program the whole bridge chain for ALL of its endpoints
 *     (kernel resource tree + bridge registers), then remove and re-scan
 *     just those endpoints so the kernel allocator places their BARs.
 *
 * nv_resize_pcie_bars() above cannot grow bridge windows that the boot
 * placement already consumed; it remains in place as the probe-time
 * fallback for anything skipped here.
 *
 * Strictly fail-closed:
 *  - Only runs with NVreg_EnableResizableBar=1 and only when some device's
 *    complete-scope target exceeds its current BAR1; otherwise it performs
 *    no PCI action at all.
 *  - A malformed scope or a bound target GPU skips that device.  Any
 *    non-NVIDIA device inside a bridge scheduled for removal aborts the
 *    whole sequence with every BAR left unchanged.
 *  - After the rescan, each planned device gets an MMIO liveness probe.
 *    A device that fails it is declared lost: no further PCI action of
 *    any kind is taken in this pass (recovery of such a device is a
 *    power cycle, not software).
 *  - Whatever geometry survives the sequence is what the devices come up
 *    with; dynamic BAR1 P2P still operates with smaller windows.
 */
#if defined(NV_PCI_REBAR_GET_POSSIBLE_SIZES_PRESENT) && \
    NV_IS_EXPORT_SYMBOL_PRESENT_pci_lock_rescan_remove && \
    NV_IS_EXPORT_SYMBOL_PRESENT_pci_rescan_bus

#define NV_MAX_REBAR_PLAN    16
#define NV_MAX_REBAR_BRIDGES 16
#define NV_REBAR_MAX_OCC     256
/* 32, not 8: the M7 planner exclude set carries the whole cascade
 * (root port + every switch bridge + every planned endpoint); legacy
 * chain users are unaffected (their chains are ≤ 5 deep). */
#define NV_REBAR_MAX_CHAIN   32
#define NV_REBAR_MB          SZ_1M

#ifndef NV_GPU_BAR0
#define NV_GPU_BAR0          0
#endif

/* One endpoint slot's BAR requirements (all functions). */
struct nv_rebar_ep {
    struct pci_dev *leaf;
    u64 need64, align64;
    u64 need32, align32;
};

struct nv_rebar_plan {
    struct pci_dev *dev;
    unsigned int   domain;
    u8             bus;
    u8             devfn;
    /* Branch DSP identity captured at plan build (pass entry): the
     * presence-recovery tail needs it after the device itself has
     * vanished from the tree (boot-6). */
    u8             dsp_bus;
    u8             dsp_devfn;
    bool           dsp_valid;
    bool           deferred;      /* multi-endpoint branch: grow via
                                   * pref repack, bridges never removed */
    bool           pure_grow;     /* BOOT-25: deferred row selected for
                                   * the no-link-event pref growth */
    bool           pg_done;       /* branch already grew (or unwound):
                                   * sibling rows must not retry */
    bool           pg_tried;      /* span-first pre-pass already made
                                   * this row's one grow attempt */
    int            size_exp;
    bool           need_program;   // ctrl differs from target (else: repair-only)
    u16            saved_cmd;
    bool           cmd_saved;
    int            rebar_off;      // BAR1 ctrl offset when programmed
    u32            old_ctrl;
    bool           ctrl_saved;

    /* Trusted sizing: captured from the pre-surgery (boot-enumerated)
     * tree, whose records are complete and whose placement was good.
     * Post-rescan measurements may read collapsed BARs as absent, so
     * window sizing for the endpoint itself NEVER derives from them. */
    struct nv_rebar_ep boot_ep;   /* full footprint incl. placed BARs */
    u64            bar_sz[6];     /* display fn's BAR sizes, 0=n/a    */
    u64            boot_bar1_sz;  /* BAR1 size when captured          */
};

static struct pci_dev *g_nv_rebar_bridges[NV_MAX_REBAR_BRIDGES];
static int g_nv_rebar_nbridges;

/*
 * Identity of each collected bridge as plain numbers.  A rescan detaches
 * the struct pci_dev we hold a reference to, and its primary-side ->bus
 * can dangle once the parent bridge's subtree is torn down; anything
 * deciding WHICH bridge to act on must use these saved coordinates plus
 * a fresh BDF lookup, never stale pointers or ->bus reads on them.
 */
struct nv_rebar_bridge_id {
    int domain;
    u16 bus;        /* bus number the bridge device sits on */
    s16 parent_bus; /* that bus's parent bus number; -1 on bus 0 */
    u16 devfn;
};
static struct nv_rebar_bridge_id g_nv_rebar_brid_id[NV_MAX_REBAR_BRIDGES];

static bool nv_is_display_endpoint(struct pci_dev *d)
{
    return (d->vendor == PCI_VENDOR_ID_NVIDIA) &&
           ((d->class >> 16) == PCI_BASE_CLASS_DISPLAY) &&
           (PCI_FUNC(d->devfn) == 0);
}

static bool nv_is_audio_endpoint(struct pci_dev *d)
{
    return (d->vendor == PCI_VENDOR_ID_NVIDIA) &&
           ((d->class >> 16) == PCI_BASE_CLASS_MULTIMEDIA);
}

static bool nv_under_rebar_bridges(struct pci_dev *d)
{
    struct pci_bus *bus;
    int j;

    for (j = 0; j < g_nv_rebar_nbridges; j++) {
        struct pci_dev *self;

        if (d->devfn == g_nv_rebar_brid_id[j].devfn &&
            d->bus->number == g_nv_rebar_brid_id[j].bus &&
            pci_domain_nr(d->bus) == g_nv_rebar_brid_id[j].domain)
            return true;

        self = pci_get_domain_bus_and_slot(g_nv_rebar_brid_id[j].domain,
                                           g_nv_rebar_brid_id[j].bus,
                                           g_nv_rebar_brid_id[j].devfn);
        if (self == NULL)
            continue;
        for (bus = d->bus; bus != NULL; bus = bus->parent) {
            if (bus->self == self) {
                pci_dev_put(self);
                return true;
            }
        }
        pci_dev_put(self);
    }
    return false;
}

// Wake to D0 and clear PME status, mirroring the externally validated flow.
static void nv_rebar_wake(struct pci_dev *dev)
{
    int pm = pci_find_capability(dev, PCI_CAP_ID_PM);

    if (pm != 0) {
        pci_write_config_word(dev, pm + PCI_PM_CTRL, 0);
        pci_write_config_word(dev, pm + PCI_PM_CTRL, PCI_PM_CTRL_PME_STATUS);
    }

    /*
     * The raw PMCSR poke leaves the kernel's PM bookkeeping (and any
     * auxiliary D3 exit handling) behind; attempts #9/#10 showed ReBAR
     * ctrl writes to an idled GPU not sticking even after it.  Drive a
     * real D0 transition through the kernel, which waits out the
     * D3hot->D0 recovery and keeps dev->current_state honest.
     */
    if (dev->current_state != PCI_D0) {
        int rc = pci_set_power_state(dev, PCI_D0);

        if (rc != 0)
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s: forcing D0 failed (%d)\n",
                pci_name(dev), rc);
    }
}

/*
 * M7.3: runtime-PM hold for the plan's chains.  An unbound (or
 * runtime-suspended) endpoint lets the pcieport driver runtime-suspend
 * the switch DSPs feeding it: the links go lane-off long before the
 * pass looks at them, and the boot that plans against those dead
 * links burns the full branch-link settle timeout and then places
 * BARs against a dead fabric (M7.3-v1 native boot: settled (0/2 up),
 * survived only on the rescan-retrain backstop).  Take a PM usage
 * reference on every planned endpoint and its ancestor chain up to
 * the root ports at pass entry: the kernel itself keeps its own links
 * awake for the whole pass - no userland power/control poke is
 * load-bearing anymore.  Devices the pass later removes simply die
 * with the reference (their re-added replacements are covered by the
 * pass's own wake sites and the rescan loop).  A failed get is not a
 * refusal: the link veto inside branch-grow judges the fabric itself.
 */
struct nv_rebar_pm_ref {
    struct pci_dev *dev;
    bool held;
};

static void nv_rebar_pm_hold(struct nv_rebar_plan *plan, int nplan,
                             struct nv_rebar_pm_ref *refs, int cap, int *nrefs)
{
    int i;

    *nrefs = 0;
    for (i = 0; i < nplan; i++) {
        struct pci_dev *up;

        for (up = plan[i].dev; up != NULL;
             up = (up->bus != NULL) ? up->bus->self : NULL) {
            int j;
            int rc;

            for (j = 0; j < *nrefs; j++) {
                if (refs[j].dev == up)
                    break;
            }
            if (j < *nrefs)
                continue;   /* shared ancestor: already held */
            if (*nrefs == cap) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pm hold: chain wider than %d devices, remainder unheld.\n",
                    cap);
                break;
            }
            rc = pm_runtime_get_sync(&up->dev);
            refs[*nrefs].dev = pci_dev_get(up);
            refs[*nrefs].held = (rc >= 0);
            (*nrefs)++;
            if ((rc < 0) && (rc != -EACCES))
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pm hold: %s get_sync failed (%d); link veto will judge.\n",
                    pci_name(up), rc);
            if (up->bus == NULL)
                break;      /* root bus: chain complete */
        }
    }
}

static void nv_rebar_pm_release(struct nv_rebar_pm_ref *refs, int nrefs)
{
    int i;

    for (i = 0; i < nrefs; i++) {
        if (refs[i].held)
            pm_runtime_put_sync(&refs[i].dev->dev);
        pci_dev_put(refs[i].dev);
    }
}

//
// Program the ReBAR capability entry for BAR1 to the requested size.  Uses
// the spec entry layout (ctrl dword at pos+8+8*i, supported-sizes bitmap at
// +4), the same interpretation the kernel's ReBAR helpers apply to these
// GPUs successfully in nv_resize_pcie_bars().
//
// On success, when off_out/old_ctrl are given, reports the ctrl register
// offset and the pre-programming value so the caller can restore it if the
// sequence later aborts (a stale oversized ctrl with unrescanned BAR
// placement is the exact corrupt state seen after failed external flows).
//
static int nv_rebar_program_size(struct pci_dev *dev, int size_exp,
                                 int *off_out, u32 *old_ctrl_out)
{
    int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
    u32 cap, ctrl;
    int i, entries;

    if (pos == 0)
        return -ENODEV;

    pci_read_config_dword(dev, pos + PCI_REBAR_CTRL, &cap);
    entries = (cap >> 8) & 0x1f;

    for (i = 0; i < entries; i++) {
        int off = pos + PCI_REBAR_CTRL + 8 * i;

        pci_read_config_dword(dev, off, &ctrl);
        if ((ctrl & 0x7) != NV_GPU_BAR1)
            continue;

        if (((ctrl >> 8) & 0x3f) == size_exp)
            return 0;

        if (off_out != NULL)
            *off_out = off;
        if (old_ctrl_out != NULL)
            *old_ctrl_out = ctrl;

        pci_cfg_access_lock(dev);
        pci_write_config_dword(dev, off,
                               (ctrl & ~(u32)0x3f00) |
                               ((u32)size_exp << 8));
        pci_cfg_access_unlock(dev);

        /*
         * Config reads on this box flake (all-zero/all-ones seen on
         * BARs of the same functions); this return decides whether
         * the entire pass aborts, so one bad read must not convict.
         * Glitch values are ignored; only a STABLE disagreement
         * fails.
         */
        {
            int j;

            for (j = 0; j < 8; j++) {
                msleep(20);
                pci_read_config_dword(dev, off, &ctrl);
                if ((ctrl == 0) || (ctrl == ~0u))
                    continue;
                if (((ctrl >> 8) & 0x3f) == size_exp)
                    return 0;
            }
        }
        return -EIO;
    }
    return -ENOENT;
}

static void nv_rebar_plan_cleanup(struct nv_rebar_plan *plan, int nplan)
{
    int i;

    for (i = 0; i < nplan; i++) {
        if (plan[i].dev != NULL)
            pci_dev_put(plan[i].dev);
        plan[i].dev = NULL;
    }
    for (i = 0; i < g_nv_rebar_nbridges; i++) {
        if (g_nv_rebar_bridges[i] != NULL)
            pci_dev_put(g_nv_rebar_bridges[i]);
        g_nv_rebar_bridges[i] = NULL;
    }
    g_nv_rebar_nbridges = 0;
}

/*
 * A non-NVIDIA device inside the removal path is permitted only when it
 * cannot carry live state: either a PCIe port service endpoint (pcieport
 * is the hotplug/DPC/AER service shim; the validated external flow removes
 * these subtrees with it bound, and it re-attaches after the rescan), or
 * it has no driver bound at all.  Anything else - storage controllers,
 * HBAs, foreign GPUs with drivers bound - aborts the sequence.  Bound
 * NVIDIA functions are fine here: pci_stop_and_remove() detaches them
 * normally (e.g. snd_hda on the audio functions).
 */
static bool nv_rebar_device_allowed(struct pci_dev *d)
{
    if (d->vendor == PCI_VENDOR_ID_NVIDIA)
        return true;

    if (d->driver != NULL) {
        if (((d->hdr_type & 0x7f) == PCI_HEADER_TYPE_BRIDGE) &&
            (strcmp(d->driver->name, "pcieport") == 0))
            return true;
        return false;
    }

    return true;
}

/*
 * ---------------------------------------------------------------------
 * Post-rescan placement verification and bridge-window repair (port of
 * the externally proven rebar_v25 module).  The kernel's root-bus rescan
 * can under-size nested bridge windows on multi-level switch topologies,
 * leaving endpoint BARs unplaced (IORESOURCE_UNSET / 0..0).  For each
 * such endpoint this sizes the whole bridge chain - kernel resource tree
 * and bridge window registers together - sized for the endpoint needs of
 * every chain member, in verified-empty gaps of the host apertures;
 * ancestor windows only ever EXTEND (union) so placed children in sibling
 * subtrees are never disturbed.  Endpoints are then removed and their
 * bus re-scanned so the kernel allocator places their BARs inside the
 * repaired windows.
 * ---------------------------------------------------------------------
 */

/*
 * Audio discipline (M7.3 trim): the ONLY audio mechanism is the scan-time
 * stamp below (nv_rebar_scan_block_audio) plus the stamp's leaf table:
 * every multimedia function that appears under a target GPU's leaf bridge
 * during this pass gets driver_override set to a name no driver matches,
 * so nothing can ever probe it - the half-dead azx codec poll that once
 * hard-lockup'ed this box cannot start, by construction.  The explicit
 * evict-and-remove snatcher this comment used to introduce was retired
 * with the double-load boot era: with the driver loading exactly once
 * (armed options from the module's first load), the pass runs at the
 * FIRST coldplug, before snd_hda_intel ever reaches these functions; a
 * function that coldplug raced into a bound state is torn down by the
 * kernel's own implicit child teardown when its DSP leaves the tree
 * (the normal hot-unplug path, with MMIO still covered).  If a future
 * boot log shows snd_hda binding a target GPU's audio at pass time,
 * add a stamp sweep for pre-existing functions - not the unbind dance.
 */

/*
 * Scan-time bind block.  An azx codec probe that meets half-dead GPU
 * audio wedges in its RIRB poll loop; the work can then be neither
 * cancelled (unbound's cancel_work_sync waits forever - froze insmod
 * once already) nor driven away, and its polling eventually hard-
 * lockup'ed this box.  A driver may therefore never be allowed to
 * start on a target GPU's audio function: this notifier stamps the
 * PCI driver_override (the vfio-style "only this driver may ever
 * match" field, checked by pci's bus match) on every multimedia
 * function as it is scanned under a target GPU's leaf bridge.  No
 * driver on the box is named "nv-dynbar1-blocked", so nothing can
 * bind; the device sits inert until reboot.  Runs from device_add
 * with device_lock held, same locking as the sysfs store.
 */
static struct nv_rebar_bridge_id g_nv_rebar_leaf[NV_MAX_REBAR_PLAN];
static int g_nv_rebar_nleaf;

static int nv_rebar_scan_block_audio(struct notifier_block *nb,
                                     unsigned long action, void *data)
{
    struct pci_dev *pdev = to_pci_dev(data);
    struct pci_dev *parent;
    int i;

    if (action != BUS_NOTIFY_ADD_DEVICE)
        return NOTIFY_DONE;
    if ((pdev->class >> 16) != PCI_BASE_CLASS_MULTIMEDIA)
        return NOTIFY_DONE;
    parent = pdev->bus->self;
    if (parent == NULL)
        return NOTIFY_DONE;

    for (i = 0; i < g_nv_rebar_nleaf; i++) {
        if (g_nv_rebar_leaf[i].domain == pci_domain_nr(parent->bus) &&
            g_nv_rebar_leaf[i].bus == parent->bus->number &&
            g_nv_rebar_leaf[i].devfn == parent->devfn)
            break;
    }
    if (i == g_nv_rebar_nleaf)
        return NOTIFY_DONE;

    if (pdev->driver_override == NULL) {
        char *nm = kstrdup("nv-dynbar1-blocked", GFP_KERNEL);

        if (nm != NULL)
            WRITE_ONCE(pdev->driver_override, nm);
    }
    pr_info("NVRM: resize: blocked audio %s from driver binding\n",
        pci_name(pdev));
    return NOTIFY_DONE;
}

static struct notifier_block nv_rebar_audio_nb = {
    .notifier_call = nv_rebar_scan_block_audio,
};

static bool nv_rebar_bar_placed(struct pci_dev *dev, int residx)
{
    struct resource *r = &dev->resource[residx];

    return (r->parent != NULL) && (resource_size(r) > 0) &&
           !(r->flags & IORESOURCE_UNSET);
}

/*
 * Config-space liveness: a GPU whose logic has died (fallen off the bus)
 * keeps answering config reads, so this only catches link-down; the MMIO
 * probe below catches the wedged-logic case.  Both must pass.
 */
static bool nv_rebar_config_alive(struct pci_dev *dev)
{
    u32 ven = 0xffffffff;
    int attempt;

    /*
     * A freshly rescanned device can read all-ones for a short window
     * while its link and config space settle; a real dead GPU never
     * recovers between attempts.  One false "lost" verdict aborts all
     * repair for the whole pass, so insist before believing it.
     */
    for (attempt = 0; attempt < 3; attempt++) {
        if (attempt)
            msleep(500);
        if (pci_read_config_dword(dev, PCI_VENDOR_ID, &ven) != 0)
            continue;
        if ((ven != 0xffffffff) && (ven != 0))
            return true;
    }
    return false;
}

static bool nv_rebar_mmio_alive(struct pci_dev *dev)
{
    resource_size_t start;
    void __iomem *mmio;
    struct pci_bus *bus;
    u32 val;
    u16 cmd;
    bool alive;

    if (!nv_rebar_bar_placed(dev, 0))
        return true;    /* unplaced BAR0: config liveness is all we have */

    start = pci_resource_start(dev, 0);
    mmio = ioremap(start, 16);
    if (mmio == NULL)
        return true;

    /*
     * A rescanned device sits at its config defaults, which have memory
     * decode OFF; the readl must enable it around the probe or every
     * healthy device reads all-ones and gets declared lost.
     */
    pci_cfg_access_lock(dev);
    pci_read_config_word(dev, PCI_COMMAND, &cmd);
    pci_write_config_word(dev, PCI_COMMAND, cmd | PCI_COMMAND_MEMORY);
    val = readl(mmio);
    pci_write_config_word(dev, PCI_COMMAND, cmd);
    pci_cfg_access_unlock(dev);
    iounmap(mmio);
    alive = (val != 0xffffffff) && (val != 0);
    if (!alive) {
        bus = dev->bus;
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s BAR0 MMIO read @%llx returned %08x\n",
            pci_name(dev), (u64)start, val);
    }
    return alive;
}

static bool nv_rebar_bars_settling(struct pci_dev *dev)
{
    int attempt;

    /*
     * A freshly rescanned device can answer vendor-id just fine while
     * its BAR regs still read 0 (link retrain / internal reset tail -
     * both Blackwell and the far Ada pair have shown this).  Collecting
     * needs then collapses to garbage and the pass cannot place it;
     * wait the state out before believing the registers.
     */
    for (attempt = 0; attempt < 12; attempt++) {
        u32 lo = 0;

        if (attempt)
            msleep(250);
        pci_cfg_access_lock(dev);
        pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, &lo);
        pci_cfg_access_unlock(dev);
        /* BAR1 is implemented on every GPU we resize; a zero (or all-
         * ones) read there means the device is still settling. */
        if (lo && lo != 0xffffffff)
            return true;
    }
    return false;
}

/*
 * Size a not-yet-placed BAR.  The kernel records the probed size in the
 * resource even when the BAR is unplaced (IORESOURCE_UNSET keeps the
 * size, zeroes the start), so the recorded size is preferred.  The ~0
 * config-space probe is the fallback for BARs the kernel did not record
 * at all (a BAR can come out of a rescan with flags==0 after a transient
 * bad read even though the device implements it).  Returns 0 only for
 * genuinely absent BARs (a BAR that does not decode is absent, not
 * small); small-but-real BARs (audio functions) return their true size
 * and are floored to 1 MB by callers for window accounting.
 */
static u64 nv_rebar_bar_size(struct pci_dev *dev, int residx, int reg,
                             bool may_probe)
{
    struct resource *r = &dev->resource[residx];
    u32 orig, val;
    u64 size;

    if (resource_size(r) > 0)
        return resource_size(r);
    /* Sizing a BAR of a driver-bound function by config write would
     * blank its address under the live driver; refuse without a
     * recorded size instead. */
    if (!may_probe)
        return 0;

    pci_cfg_access_lock(dev);
    pci_read_config_dword(dev, reg, &orig);
    pci_write_config_dword(dev, reg, 0xfffffff0);
    pci_read_config_dword(dev, reg, &val);
    pci_write_config_dword(dev, reg, orig);
    pci_cfg_access_unlock(dev);

    val &= 0xfffffff0;
    if (val == 0)
        return 0;             /* BAR not implemented */
    size = ~(u64)val + 1;
    if (!is_power_of_2(size)) /* non-pow2 decode mask (Ada BAR0 quirk) */
        size = 1ULL << fls64(size - 1);
    return size;
}

// Collect one endpoint slot's (all functions) unplaced BAR requirements.
/* ---- occupied ranges from the live resource trees (rebar_v25) ---- */
struct nv_rebar_occ { u64 s, e; };
static struct nv_rebar_occ g_nv_rebar_occs[NV_REBAR_MAX_OCC];

/*
 * BDF records excluded from the next collect_occupied(): the chain
 * bridges whose OWN windows repair_side is about to union-expand.
 * Counting an ancestor window as occupied would make find_gap jump
 * over it - fatal since the kernel's re-add repacks size the root
 * port window to hundreds of GB (boot-5: 00:01.0 [4016000000-
 * 7e271fffff]), which "occupied" leaves no candidate at all.  The
 * feasibility loop already checks those windows' union/coverage.
 */
static struct pci_dev *g_nv_rebar_occ_excl[NV_REBAR_MAX_CHAIN];
static int g_nv_rebar_nexcl;

/*
 * ONE link-generation per endpoint per load (boot-17 law).  A GPU's
 * PCIe link may drop exactly ONCE between insmod and bind - by the
 * wave's branch removal, a repack's slot SBR, a replace_endpoint, or
 * a presence-restore bridge removal, whichever acts first.  A SECOND
 * generation on the same slot produced the bind poison in every
 * observed case: boot-17's 0d achieved perfect geometry (8G @
 * 4c00000000, audit CLEAN) after TWO repack generations and still
 * died MMUTest 0xabcdabdd; boots 13/14 lost 05 and poisoned 08 to
 * end-of-pass re-stages; boot-16 lost both deferred GPUs to a revert
 * re-stage.  Every action that can drop a link checks this budget
 * BEFORE touching anything and spends it as it acts.
 */
struct nv_rebar_churn_ent {
    unsigned int domain;
    u8 bus;
    u8 devfn;
};
#define NV_REBAR_MAX_CHURN 16
static struct nv_rebar_churn_ent g_nv_rebar_churn[NV_REBAR_MAX_CHURN];
static int g_nv_rebar_nchurn;

/*
 * BOOT-19 EXPERIMENT KNOB - pure wave by default.  The deferred
 * branch's pref repack (endpoint teardown + slot SBRs + kernel
 * re-add under a moved root window) is the ONE common factor of
 * every bind death since boot-13, and boot-18 proved it reaches
 * bystanders: 0d died 0xabcdabdd with exactly ONE link generation
 * (one-generation law falsified as the mechanism), and 08 - never
 * touched, sharing only the PEX chip - died GSP-booter 0x1c ->
 * "unexpected WPR2 already up".  The SBR'd 0b:00/0b:10 links sit
 * retrained at 2.5GT/s: boot-10's "re-add without a true
 * fundamental reset" signature, now visible as an electrical fact.
 * Until the poison is pinned, the repack stays OFF and deferred
 * rows fail closed WITHOUT any teardown.  Re-arm with
 * nv_rebar_deferred_repack=1 at insmod.
 */
static bool nv_rebar_deferred_repack;
module_param(nv_rebar_deferred_repack, bool, 0444);

/*
 * BOOT-25 PURE-GROW KNOB (target MiB, 0 = OFF).  Deferred rows (the
 * 0b cascade's two 64M endpoints) normally fail closed at boot
 * geometry because every removal-based growth of that cascade is
 * provably lethal (boot-20 law).  With this set, verify_and_repair
 * instead grows those branches with PREF-side config writes ONLY -
 * no removal, no rescan, no SBR, zero churn budget - parking both
 * endpoints, moving the chain's pref windows, and re-placing them at
 * this target size.  Any mid-sequence failure unwinds config-only to
 * boot geometry and the rows fail closed as before.  One write class
 * never yet executed on this fabric; OFF keeps boot-21 semantics.
 */
static unsigned int nv_rebar_pure_grow_mb;
module_param(nv_rebar_pure_grow_mb, uint, 0444);

/*
 * M7 dry-run global planner: with 1, the pre-bind pass computes the
 * one-shot cascade layout the packer WOULD program for this manifest
 * on the tree as found, prints every bridge window and endpoint slot
 * plus a fits/refuse verdict, and returns without writing a single
 * register (see nv_rebar_planner_show).
 */
static bool nv_rebar_planner_dryrun;
module_param(nv_rebar_planner_dryrun, bool, 0444);

/*
 * M7.2 planner gate: the verdict becomes authority.  On REFUSE (or any
 * tree the planner cannot model - fail-closed covers uncertainty too)
 * the pre-bind pass aborts BEFORE its first mutation: GPUs stay at
 * entry geometry, the module still loads normally, and the arm script
 * or userland attest fails loudly downstream.  An armed pass should
 * never start surgery the one-shot planner already knows cannot fit.
 * Default on; =0 demotes the planner back to pure print (M7.1).
 */
static bool nv_rebar_planner_gate = true;
module_param(nv_rebar_planner_gate, bool, 0444);

static bool nv_rebar_churn_used(unsigned int domain, u8 bus, u8 devfn)
{
    int i;

    for (i = 0; i < g_nv_rebar_nchurn; i++) {
        if (g_nv_rebar_churn[i].domain == domain &&
            g_nv_rebar_churn[i].bus == bus &&
            g_nv_rebar_churn[i].devfn == devfn)
            return true;
    }
    return false;
}

static void nv_rebar_churn_spend(unsigned int domain, u8 bus, u8 devfn)
{
    if (nv_rebar_churn_used(domain, bus, devfn))
        return;
    if (g_nv_rebar_nchurn >= NV_REBAR_MAX_CHURN) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: churn table FULL - a second link generation may slip through!\n");
        return;
    }
    g_nv_rebar_churn[g_nv_rebar_nchurn].domain = domain;
    g_nv_rebar_churn[g_nv_rebar_nchurn].bus = bus;
    g_nv_rebar_churn[g_nv_rebar_nchurn].devfn = devfn;
    g_nv_rebar_nchurn++;
}

/* True if any plan endpoint below br's secondary bus already spent. */
static bool nv_rebar_churned_under(const struct nv_rebar_plan *plan,
                                   int nplan, struct pci_dev *br)
{
    struct pci_bus *sub = br->subordinate;
    int i;

    if (sub == NULL)
        return false;
    for (i = 0; i < nplan; i++) {
        if (plan[i].domain == pci_domain_nr(sub) &&
            plan[i].bus >= sub->number &&
            plan[i].bus <= sub->busn_res.end &&
            nv_rebar_churn_used(plan[i].domain, plan[i].bus,
                                plan[i].devfn))
            return true;
    }
    return false;
}

/* Spend the generation of every plan endpoint below br. */
static void nv_rebar_churn_under(const struct nv_rebar_plan *plan,
                                 int nplan, struct pci_dev *br)
{
    struct pci_bus *sub = br->subordinate;
    int i;

    if (sub == NULL)
        return;
    for (i = 0; i < nplan; i++) {
        if (plan[i].domain == pci_domain_nr(sub) &&
            plan[i].bus >= sub->number &&
            plan[i].bus <= sub->busn_res.end)
            nv_rebar_churn_spend(plan[i].domain, plan[i].bus,
                                 plan[i].devfn);
    }
}
static int g_nv_rebar_nocc;

static int nv_rebar_occ_cmp(const void *a, const void *b)
{
    const struct nv_rebar_occ *x = a;
    const struct nv_rebar_occ *y = b;

    return (x->s > y->s) - (x->s < y->s);
}

static bool nv_rebar_occ_excluded(struct pci_dev *dev)
{
    int i;

    for (i = 0; i < g_nv_rebar_nexcl; i++) {
        if (g_nv_rebar_occ_excl[i] == dev)
            return true;
    }
    return false;
}

/*
 * What a bridge's own window REGISTERS decode right now.  The resource
 * tree lies after surgery (released struct, live registers - this
 * fabric's proven alias-crash mechanism), so emptiness of a cleared
 * window may only be believed when the registers agree.
 */
static bool nv_rebar_win_hw_decodes(struct pci_dev *br, int idx, u64 *s,
                                    u64 *e)
{
    bool pref = !!(br->resource[idx].flags & IORESOURCE_PREFETCH);
    u16 b16 = 0, l16 = 0;
    u32 bu = 0, lu = 0;

    if (pref) {
        pci_read_config_word(br, PCI_PREF_MEMORY_BASE, &b16);
        pci_read_config_word(br, PCI_PREF_MEMORY_LIMIT, &l16);
        if ((b16 & PCI_PREF_RANGE_TYPE_64) &&
            ((b16 | l16) & 0xfff0)) {
            pci_read_config_dword(br, PCI_PREF_BASE_UPPER32, &bu);
            pci_read_config_dword(br, PCI_PREF_LIMIT_UPPER32, &lu);
        }
    } else {
        pci_read_config_word(br, PCI_MEMORY_BASE, &b16);
        pci_read_config_word(br, PCI_MEMORY_LIMIT, &l16);
    }
    if ((l16 & 0xfff0) <= (b16 & 0xfff0))
        return false;   /* inverted limit: window decodes nothing */

    *s = ((u64)bu << 32) | ((u64)(b16 & 0xfff0) << 16);
    *e = ((u64)lu << 32) | ((u64)(l16 & 0xfff0) << 16) | 0xfffff;
    return true;
}

/*
 * Ghost demand: repack_side tears the side's endpoints down before
 * committing (windows must be rewritten while nothing decodes), yet
 * the plan must still size for those endpoints.  Removed functions
 * register their per-side demand here first, keyed by bus/devfn, and
 * the demand/pack walks merge ghosts in wherever the live list is
 * missing a function.  Lives only inside one repack_side call.
 */
struct nv_rebar_ghost {
    u8  bus;
    u8  devfn;
    u64 need[2];    /* [0]=mem [1]=pref */
    u64 align[2];
    u8  n[2];       /* per-side size list, for grid-aligned packing */
    u64 sz[2][6];
};

static struct nv_rebar_ghost g_nv_rebar_ghosts[24];
static int g_nv_rebar_nghosts;

/* Pool filter for nv_rebar_pack_hits: while non-zero, occupants fully
 * inside [pool_lo, pool_hi] are ignored, because that whole pool is
 * the subtree being rebuilt wholesale.  Used by the dry plan, which
 * runs while the old windows are still live. */
static bool nv_rebar_pool_active;
static u64 nv_rebar_pool_lo, nv_rebar_pool_hi;

/*
 * Verified-BAR pins.  The kernel's own window re-allocation during a
 * rescan sees only resources INSERTED in the tree: placed endpoint
 * BARs are not, so a kernel side-effect window grow happily covered
 * the verified 05 BAR1 at 4200000000 while re-adding the 0d subtree
 * (boot-13's alias, whose cleanup cost 05 the device entirely).
 * After each verified placement, claim the range with a dummy
 * resource so kernel-side allocation treats it as occupied for the
 * rest of the load.  Pins are never removed: verified geometry is
 * kept geometry (revert preserves it; nothing legitimately reclaims
 * it while the module is loaded).
 */
struct nv_rebar_pin {
    struct resource res;
    bool used;
    u16 dom;
    u16 bus;
    u8  devfn;
};
static struct nv_rebar_pin g_nv_rebar_pins[16];

static void nv_rebar_pin_bar1(struct pci_dev *gpu)
{
    struct nv_rebar_pin *pin = NULL;
    u64 s, e;
    int i;

    if (!(pci_resource_flags(gpu, NV_GPU_BAR1) & IORESOURCE_MEM))
        return;
    s = (u64)pci_resource_start(gpu, NV_GPU_BAR1);
    e = s + (u64)pci_resource_len(gpu, NV_GPU_BAR1) - 1;
    if (s == 0)
        return;

    for (i = 0; i < ARRAY_SIZE(g_nv_rebar_pins); i++) {
        if (g_nv_rebar_pins[i].used &&
            g_nv_rebar_pins[i].res.start == (resource_size_t)s)
            return;                       /* already claimed */
        if (!g_nv_rebar_pins[i].used && pin == NULL)
            pin = &g_nv_rebar_pins[i];
    }
    if (pin == NULL)
        return;

    memset(&pin->res, 0, sizeof(pin->res));
    pin->res.name = "dynbar1 verified BAR1";
    pin->res.flags = IORESOURCE_MEM | IORESOURCE_PREFETCH;
    pin->res.start = (resource_size_t)s;
    pin->res.end = (resource_size_t)e;
    if (insert_resource(&iomem_resource, &pin->res) != 0)
        return;                           /* occupied elsewhere: fine */
    pin->used = true;
    pin->dom = (u16)pci_domain_nr(gpu->bus);
    pin->bus = (u16)gpu->bus->number;
    pin->devfn = gpu->devfn;
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pin: %s BAR1 [%llx-%llx] claimed against kernel reallocation.\n",
        pci_name(gpu), s, e);
}

/* Does a live pin belong to this device at exactly this range? */
static bool nv_rebar_pin_holds(struct pci_dev *dev, u64 s)
{
    int i;

    if (s == 0)
        return false;
    for (i = 0; i < ARRAY_SIZE(g_nv_rebar_pins); i++) {
        if (g_nv_rebar_pins[i].used &&
            g_nv_rebar_pins[i].dom == (u16)pci_domain_nr(dev->bus) &&
            g_nv_rebar_pins[i].bus == (u16)dev->bus->number &&
            g_nv_rebar_pins[i].devfn == dev->devfn &&
            (u64)g_nv_rebar_pins[i].res.start == s)
            return true;
    }
    return false;
}

/*
 * De-power a BAR1 decode.  Only ever called for UNBOUND devices on
 * serialized pass paths: writing zeros to the BAR pair (lo/hi of the
 * 64-bit BAR) plus the resource entry ends a live alias without any
 * reset or bridge surgery.
 */
static void nv_rebar_zero_bar1(struct pci_dev *dev, u64 s, u64 e)
{
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: %s BAR1 [%llx-%llx] zeroed - interloper de-powered, its row fails closed at geometry.\n",
        pci_name(dev), s, e);
    /* GPU BAR0 is 32-bit: BAR1 pair at +4/+8 (was off by one slot) */
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, 0);
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 8, 0);
    dev->resource[NV_GPU_BAR1].start = 0;
    dev->resource[NV_GPU_BAR1].end = 0;
    dev->resource[NV_GPU_BAR1].flags |= IORESOURCE_UNSET;
}

/*
 * A re-staged device must be free to CLAIM its own BAR again on the
 * rescan: the kernel's assignment walk refuses ranges our pin holds
 * and would re-add the device with an UNSET BAR.  Unpin, restage,
 * and let the verify path re-pin if it lands verified.
 */
static void nv_rebar_unpin_bar1(struct pci_dev *gpu)
{
    u64 s = (u64)pci_resource_start(gpu, NV_GPU_BAR1);
    u64 e = s + (u64)pci_resource_len(gpu, NV_GPU_BAR1) - 1;
    int i;

    if (s == 0)
        return;
    for (i = 0; i < ARRAY_SIZE(g_nv_rebar_pins); i++) {
        struct resource *pr = &g_nv_rebar_pins[i].res;

        if (!g_nv_rebar_pins[i].used)
            continue;
        if ((u64)pr->start != s || (u64)pr->end != e)
            continue;
        release_resource(pr);
        g_nv_rebar_pins[i].used = false;
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pin: released claim at [%llx-%llx] for re-stage of %s.\n",
            s, e, pci_name(gpu));
        memset(pr, 0, sizeof(*pr));
    }
}

/*
 * A pin's tree parent is the bridge window containing it: removing
 * that bridge would free the parent under the pin.  Release any pins
 * under the doomed bridge's own window ranges first.
 */
static void nv_rebar_unpin_under_bridge(struct pci_dev *br)
{
    int i, k;

    for (i = 0; i < ARRAY_SIZE(g_nv_rebar_pins); i++) {
        struct resource *pr = &g_nv_rebar_pins[i].res;

        if (!g_nv_rebar_pins[i].used)
            continue;
        for (k = PCI_BRIDGE_RESOURCES; k < PCI_NUM_RESOURCES; k++) {
            struct resource *w = &br->resource[k];

            if (resource_size(w) == 0)
                continue;
            if ((u64)pr->start >= (u64)w->start &&
                (u64)pr->end <= (u64)w->end) {
                release_resource(pr);
                g_nv_rebar_pins[i].used = false;
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pin: released claim at [%llx-%llx] under removed bridge %s.\n",
                    (u64)pr->start, (u64)pr->end, pci_name(br));
                memset(pr, 0, sizeof(*pr));
                break;
            }
        }
    }
}

struct nv_rebar_memchk { bool bad; };

static int nv_rebar_memchk_fn(struct pci_dev *dev, void *data)
{
    struct nv_rebar_memchk *m = data;
    int i;

    if (dev->subordinate != NULL)
        return 0;
    for (i = 0; i < PCI_STD_NUM_BARS; i++) {
        struct resource *r = &dev->resource[i];

        if (!(r->flags & IORESOURCE_MEM) ||
            (r->flags & IORESOURCE_PREFETCH) ||
            (r->flags & IORESOURCE_WINDOW) ||
            resource_size(r) == 0)
            continue;
        if ((r->flags & IORESOURCE_UNSET) || r->start == 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: mem-side unhealthy: %s BAR%d %pR unplaced.\n",
                pci_name(dev), i, r);
            m->bad = true;
            return 0;
        }
    }
    return 0;
}

/* True when every live endpoint under br already has its 32-bit mem
 * BARs placed - the state the kernel's own boot enumeration
 * produces every single boot. */
static bool nv_rebar_side_mem_healthy(struct pci_dev *br)
{
    struct nv_rebar_memchk m = { .bad = false };

    if (br->subordinate == NULL)
        return true;
    pci_walk_bus(br->subordinate, nv_rebar_memchk_fn, &m);
    return !m.bad;
}

/*
 * Top of one PCI domain's MMIO universe: the highest end among the
 * firmware-provided host bridge windows (EFI/ACPI truth, not a config
 * read).  Every legitimately placed resource lives inside that
 * universe, so a size beyond its top can only be the known mid-rescan
 * config garble.  Returns 0 when no live truth resolves - callers must
 * then abstain from filtering (never reject what cannot be disproved).
 */
static u64 nv_rebar_domain_ap_top(unsigned int domain)
{
    struct pci_dev *bridge = pci_get_domain_bus_and_slot(domain, 0, 0);
    struct pci_host_bridge *hb;
    struct resource_entry *w;
    u64 top = 0;

    if (bridge == NULL)
        return 0;
    hb = pci_find_host_bridge(bridge->bus);
    if (hb != NULL) {
        resource_list_for_each_entry(w, &hb->windows) {
            struct resource *wr = w->res;

            if (!(wr->flags & IORESOURCE_MEM))
                continue;
            if (wr->end > top)
                top = wr->end;
        }
    }
    pci_dev_put(bridge);
    return top;
}

static void nv_rebar_collect_occupied(unsigned int domain)
{
    struct pci_dev *dev = NULL;
    u64 ap_top = nv_rebar_domain_ap_top(domain);
    int i;

    g_nv_rebar_nocc = 0;
    while ((dev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, dev)) != NULL) {
        if (pci_domain_nr(dev->bus) != domain)
            continue;
        for (i = 0; i < PCI_NUM_RESOURCES; i++) {
            struct resource *r = &dev->resource[i];

            if (g_nv_rebar_nocc >= NV_REBAR_MAX_OCC)
                break;
            if (nv_rebar_occ_excluded(dev))
                break;
            /*
             * Placed endpoint resources occupy their range.  BRIDGE
             * window resources must be treated as occupied even when
             * unplaced/UNSET: a window whose registers still decode
             * routes TLPs to its subtree, and sizing a new window over
             * it aliases the two subtrees' BARs onto the same addresses.
             * (This aliasing is what crashed this box once; do not
             * relax this rule.)
             */
            if (resource_size(r) == 0)
                continue;
            if (!(r->flags & IORESOURCE_MEM))
                continue;
            /* Mid-rescan all-ones config reads can be recorded as
             * ~2^64-byte placed resources (this box's known intermittent
             * behavior, guarded on the demand side since 6cb157a9); one
             * such record makes find_gap believe the aperture ends at
             * its start and refuse every candidate - which is how
             * arm47c's takeover "found no placeable gap" beside 240G of
             * empty chain.  M14: the plausibility bound is the domain's
             * live MMIO top (firmware host bridge windows), replacing
             * the literal 512G that only paraphrased "this box's 256G
             * host aperture" - no legitimate resource is larger than
             * every MMIO window firmware set aside.  With no firmware
             * truth, filter NOTHING: an accepted garble merely starves
             * the gap search (a safe refusal), while dropping a
             * legitimate record lets the packer place a window over
             * live root devices - the alias crash above.
             */
            if ((ap_top != 0) && (resource_size(r) > ap_top + 1))
                continue;
            /* Window-slot test WITHOUT the WINDOW flag (see
             * nv_rebar_win_overlaps): a kernel-reassigned bridge
             * window invisible to occupancy is a hole a packer will
             * happily place a sibling BAR into. */
            if ((r->flags & IORESOURCE_WINDOW) ||
                (dev->subordinate != NULL &&
                 i >= PCI_BRIDGE_RESOURCES &&
                 (r->flags & IORESOURCE_MEM) &&
                 (r->flags & IORESOURCE_PREFETCH) &&
                 r->start != 0)) {
                /*
                 * A window cleared to [0,0] in the resource tree
                 * decodes nothing only if its registers agree.  Boot
                 * deaths prove struct-released-but-register-live
                 * windows exist on this fabric, so consult the
                 * bridge registers and record the HW range when the
                 * window still decodes.  (The size-1 [0,0] artifact
                 * otherwise also anchors the repair-side union at
                 * address 0.)
                 */
                if ((r->start == 0) && (r->end == 0)) {
                    u64 hs, he;

                    if (!nv_rebar_win_hw_decodes(dev, i, &hs, &he))
                        continue;   /* cleared in tree AND registers */
                    g_nv_rebar_occs[g_nv_rebar_nocc].s = hs;
                    g_nv_rebar_occs[g_nv_rebar_nocc].e = he;
                    g_nv_rebar_nocc++;
                    continue;
                }
                g_nv_rebar_occs[g_nv_rebar_nocc].s = r->start;
                g_nv_rebar_occs[g_nv_rebar_nocc].e = r->end;
                g_nv_rebar_nocc++;
                continue;
            }
            /*
             * Endpoint BAR truth from the CONFIG REGISTERS, not the
             * resource entry.  Boot-13: the module's own packer gave
             * 0d the 8G slot 4200000000 while 05 decoded there - a
             * live-verified GPU was invisible to find_gap because
             * occupancy trusted the resource entry (parent/UNSET
             * bookkeeping lags every config-level write this module
             * and the resize path perform).  Base from config, size
             * from the trusted resource entry: no sizing writes, so
             * bound GPUs are untouched.
             */
            if (dev->hdr_type == PCI_HEADER_TYPE_NORMAL &&
                dev->subordinate == NULL && i < PCI_STD_NUM_BARS &&
                !dev->is_virtfn) {
                u32 lo = 0, hi = 0;
                u64 base = 0, sz = (u64)resource_size(r);

                pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 4 * i,
                                      &lo);
                if ((lo != 0) && (lo != 0xffffffff) && !(lo & 0x1)) {
                    base = lo & PCI_BASE_ADDRESS_MEM_MASK;
                    if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
                        PCI_BASE_ADDRESS_MEM_TYPE_64 &&
                        (i + 1) < PCI_STD_NUM_BARS) {
                        pci_read_config_dword(
                            dev, PCI_BASE_ADDRESS_0 + 4 * (i + 1),
                            &hi);
                        base |= (u64)hi << 32;
                    }
                }
                if ((base != 0) && (sz != 0) &&
                    g_nv_rebar_nocc < NV_REBAR_MAX_OCC) {
                    g_nv_rebar_occs[g_nv_rebar_nocc].s = base;
                    g_nv_rebar_occs[g_nv_rebar_nocc].e = base + sz - 1;
                    g_nv_rebar_nocc++;
                    continue;
                }
            }
            if (r->parent && !(r->flags & IORESOURCE_UNSET)) {
                if ((r->start == 0) && (r->end == 0))
                    continue;   /* cleared ghost: decodes nothing */
                g_nv_rebar_occs[g_nv_rebar_nocc].s = r->start;
                g_nv_rebar_occs[g_nv_rebar_nocc].e = r->end;
                g_nv_rebar_nocc++;
            }
        }
    }
    sort(g_nv_rebar_occs, g_nv_rebar_nocc, sizeof(g_nv_rebar_occs[0]),
         nv_rebar_occ_cmp, NULL);
}

static u64 nv_rebar_find_gap(u64 lo, u64 hi, u64 size, u64 align)
{
    u64 cur = ALIGN(lo, max(align, (u64)NV_REBAR_MB));
    bool moved = true;

    if (align < NV_REBAR_MB)     /* bridge windows decode at 1 MB */
        align = NV_REBAR_MB;

    while (moved) {
        int i;

        moved = false;
        if (cur + size - 1 > hi)
            return 0;
        for (i = 0; i < g_nv_rebar_nocc; i++) {
            if (g_nv_rebar_occs[i].e < cur)
                continue;
            if (g_nv_rebar_occs[i].s > cur + size - 1)
                break;
            cur = ALIGN(g_nv_rebar_occs[i].e + 1, align);
            moved = true;
        }
    }
    return (cur + size - 1 <= hi) ? cur : 0;
}

static const char *nv_rebar_win_name(struct pci_dev *br)
{
    struct pci_bus *sub = br->subordinate;

    /*
     * A bridge being repaired can transiently have no subordinate bus:
     * attempts #10/#11 oopsed when a repair reached 00:01.0 while its
     * child bus was torn down by the rescan machinery (the bus name
     * reached pci_domain_nr(NULL) and faulted).  The "PCI Bus %04x:%02x"
     * naming is cosmetic; when it cannot be derived the caller keeps
     * the window's existing name.
     */
    if (sub == NULL)
        return NULL;

    return devm_kasprintf(&br->dev, GFP_KERNEL, "PCI Bus %04x:%02x",
                          pci_domain_nr(sub), sub->number);
}

static int nv_rebar_win_idx(struct pci_dev *br, bool pref)
{
    int i;
    u64 want = IORESOURCE_MEM | (pref ? IORESOURCE_PREFETCH : 0);

    for (i = PCI_BRIDGE_RESOURCES; i < PCI_NUM_RESOURCES; i++) {
        struct resource *r = &br->resource[i];

        if ((r->flags & (IORESOURCE_IO | IORESOURCE_MEM |
                         IORESOURCE_PREFETCH)) == want)
            return i;
    }
    /* BIOS left it [disabled]: claim the standard blank slot */
    if (!(br->resource[PCI_BRIDGE_RESOURCES + (pref ? 3 : 2)].flags &
          (IORESOURCE_IO | IORESOURCE_MEM)))
        return PCI_BRIDGE_RESOURCES + (pref ? 3 : 2);
    return -1;
}

static void nv_rebar_wr_win_hw(struct pci_dev *br, u64 s, u64 e, bool pref)
{
    u32 chk = 0;

    /*
     * LIMIT before BASE, and the upper halves of LIMIT before BASE's:
     * an extension written in this order never passes through an
     * inverted (non-decoding) intermediate state, so a driver bound
     * below this bridge (the GPU audio functions probe exactly during
     * these windows) keeps its MMIO covered for the whole update.
     */
    pci_cfg_access_lock(br);
    if (pref) {
        u16 w;

        pci_read_config_word(br, PCI_PREF_MEMORY_LIMIT, &w);
        pci_write_config_word(br, PCI_PREF_MEMORY_LIMIT,
            (w & 0xf) | (u16)(((u32)(e >> 16) & 0xfff0) | 0xf));
        pci_write_config_dword(br, PCI_PREF_LIMIT_UPPER32, (u32)(e >> 32));
        pci_read_config_word(br, PCI_PREF_MEMORY_BASE, &w);
        pci_write_config_word(br, PCI_PREF_MEMORY_BASE,
            (w & 0xf) | (u16)((u32)(s >> 16) & 0xfff0));
        pci_write_config_dword(br, PCI_PREF_BASE_UPPER32, (u32)(s >> 32));
    } else {
        pci_write_config_word(br, PCI_MEMORY_LIMIT, (u16)(e >> 16) | 0xf);
        pci_write_config_word(br, PCI_MEMORY_BASE, (u16)(s >> 16));
    }
    /* v20 lesson: PEX chain writes can silently not land */
    if (pref)
        pci_read_config_dword(br, PCI_PREF_BASE_UPPER32, &chk);
    pci_cfg_access_unlock(br);

    if (pref && (chk != (u32)(s >> 32)))
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s prefetch window write did not land\n",
            pci_name(br));
}

/*
 * Does [s,e] overlap any bridge window on this side other than br's own
 * ancestors/descendants?  Lateral overlap of two bridge windows aliases
 * their subtrees' BARs onto the same addresses (this crashed this box
 * once).  Window resources keep their recorded range even when UNSET,
 * and the registers may still decode, so UNSET windows count too.
 */
static bool nv_rebar_win_overlaps(u64 s, u64 e, bool pref,
                                  struct pci_dev *br)
{
    struct pci_dev *dev = NULL;
    bool hit = false;

    /*
     * Reference ownership: pci_get_device() consumes the reference on the
     * @from device; the loop body must NOT put it (doing so over-drops
     * every device's refcount - which crashed this box on 2026-12-26,
     * see the kdump with "refcount_t: addition on 0" from here).  The
     * only put allowed is on the early-exit path, which releases the
     * current device because no further iterator call will.
     */
    while ((dev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, dev)) != NULL) {
        struct pci_bus *bus;
        int i;

        if (dev == br || dev == br->bus->self)
            continue;
        if ((dev->hdr_type & 0x7f) != PCI_HEADER_TYPE_BRIDGE)
            continue;

        /* Windows nested in the bus hierarchy (ancestor/descendant)
           legitimately contain each other; only lateral overlap
           aliases. */
        {
            struct pci_dev *a = br->bus->self;
            bool nested = false;

            while (a != NULL) {
                if (a == dev)
                    nested = true;
                a = a->bus->self;
            }
            a = dev->bus->self;
            while (a != NULL) {
                if (a == br)
                    nested = true;
                a = a->bus->self;
            }
            /* br's subtree under dev? (dev ancestor of br's endpoint
               bus chain) and vice versa */
            for (bus = br->bus; bus != NULL; bus = bus->parent) {
                if (bus->self == dev)
                    nested = true;
            }
            for (bus = dev->bus; bus != NULL; bus = bus->parent) {
                if (bus->self == br)
                    nested = true;
            }
            if (nested)
                continue;
        }
        for (i = PCI_BRIDGE_RESOURCES; i < PCI_NUM_RESOURCES; i++) {
            struct resource *r = &dev->resource[i];
            bool rpref = !!(r->flags & IORESOURCE_PREFETCH);

            /* NO IORESOURCE_WINDOW demand: boot-13/15 proved
             * kernel-reassigned bridge windows lack it, and a guard
             * blind to those windows is how the 4a065fffff straddles
             * were written over verified subtrees.  Index range +
             * MEM + placed is the honest window test here. */
            if (!(r->flags & IORESOURCE_MEM))
                continue;
            if (rpref != pref)
                continue;
            if (resource_size(r) == 0 || r->start == 0)
                continue;
            if (r->flags & IORESOURCE_UNSET) {
                u16 b16 = 0, l16 = 0;

                if (pref) {
                    pci_read_config_word(dev, PCI_PREF_MEMORY_BASE, &b16);
                    pci_read_config_word(dev, PCI_PREF_MEMORY_LIMIT, &l16);
                } else {
                    pci_read_config_word(dev, PCI_MEMORY_BASE, &b16);
                    pci_read_config_word(dev, PCI_MEMORY_LIMIT, &l16);
                }
                if ((l16 & 0xfff0) <= (b16 & 0xfff0))
                    continue;   /* registers show a disabled window */
            }
            if (((u64)r->end >= s) && ((u64)r->start <= e)) {
                hit = true;
                break;
            }
        }
        if (hit) {
            pci_dev_put(dev);   /* exiting early: release the held ref */
            return true;
        }
    }
    return hit;
}

static bool nv_rebar_fits(u64 ws, u64 we, u64 size, u64 align)
{
    u64 slot = ALIGN(ws, max(align, (u64)NV_REBAR_MB));

    return slot + size - 1 <= we;
}

/*
 * Set a bridge window to [s, e] under parent; callers only ever pass
 * unions of the old span and the new span, so placed children stay
 * covered (rebar_v25 set_win).
 */
/*
 * Coverage is judged from the DEVICE tree, not the resource tree:
 * the staged surgery corrupts the latter (windows with NULL parents,
 * no children) while every device below the bridge still carries its
 * real ranges.  Anything a subtree device actually decodes on this
 * side - placed BARs, register-enabled windows, but NOT unplaced
 * BARs or register-disabled windows - must lie inside the new range.
 */
struct nv_rebar_cov {
    u64 s, e;
    bool pref;
    struct pci_dev *bad;
    int bad_idx;
};

static int nv_rebar_cov_check(struct pci_dev *dev, void *data)
{
    struct nv_rebar_cov *cov = data;
    int i;

    for (i = 0; i < PCI_NUM_RESOURCES; i++) {
        struct resource *r = &dev->resource[i];

        if (resource_size(r) == 0)
            continue;
        if (!(r->flags & IORESOURCE_MEM))
            continue;
        if ((r->start == 0) && (r->end == 0)) {
            /*
             * Surgery ghost: the staged removal of this device's child
             * cleared the resource struct in place (flags left intact),
             * which printed as [mem 0x00000000 window] in attempt #17's
             * journal and made the coverage rule refuse every mem
             * repack of a live bridge.  A zero-started range decodes
             * nothing real; skip it.
             */
            continue;
        }
        {
            /*
             * Routing decides coverage: the 64-bit prefetch window
             * carries only prefetchable resources that live above 4G
             * (64-bit BARs and windows); every other MEM resource -
             * non-prefetch of any width AND prefetchable 32-bit BARs
             * placed below 4G - sits behind the memory window and has
             * no business being covered by a prefetch range.  A boot
             * that happened to place the Ada BAR3s below 4G refused
             * every legal prefetch widening as "uncovering 08:00.0
             * [mem 0x7e080000 pref]" (arm39b post-mortem 2026-12-26):
             * the coverage rule compared a sub-4G BAR against a
             * window 250 GB away.
             */
            bool rpref = !!(r->flags & IORESOURCE_PREFETCH);
            bool pref_side = rpref && ((u64)r->start >= SZ_4G);

            if (pref_side != cov->pref)
                continue;
        }
        if (r->flags & IORESOURCE_UNSET) {
            u16 b16 = 0, l16 = 0;

            if (!(r->flags & IORESOURCE_WINDOW))
                continue;   /* unplaced BAR: not decoding */
            if (r->flags & IORESOURCE_PREFETCH) {
                pci_read_config_word(dev, PCI_PREF_MEMORY_BASE, &b16);
                pci_read_config_word(dev, PCI_PREF_MEMORY_LIMIT, &l16);
            } else {
                pci_read_config_word(dev, PCI_MEMORY_BASE, &b16);
                pci_read_config_word(dev, PCI_MEMORY_LIMIT, &l16);
            }
            if ((l16 & 0xfff0) <= (b16 & 0xfff0))
                continue;   /* registers show a disabled window */
        }
        if (((u64)r->start < cov->s) || ((u64)r->end > cov->e)) {
            if (cov->bad == NULL) {
                cov->bad = dev;
                cov->bad_idx = i;
            }
            return 0;
        }
    }
    return 0;
}

/*
 * All legality checks a window write must pass: lateral window
 * aliasing, parent containment, and subtree coverage.  quiet is for
 * dry runs during gap selection, where refusing only moves on to
 * the next candidate.
 *
 * Window change is the aliasing hazard: refuse any [s,e] that
 * overlaps another bridge's live window on the same side.  The
 * chain's own bridges are repaired top-down, so a bridge already
 * rewritten this pass has its NEW range and will match a future
 * lookup legitimately; comparing against all others is the safe
 * conservative check.
 */
static int nv_rebar_win_feasible(struct pci_dev *br, u64 s, u64 e,
                                 struct resource *parent, bool pref,
                                 bool quiet)
{
    if (nv_rebar_win_overlaps(s, e, pref, br)) {
        if (!quiet)
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s %s window [%llx-%llx] would overlap another "
                "bridge window - refusing (aliasing hazard).\n", pci_name(br),
                pref ? "pref" : "mem", s, e);
        return -EADDRINUSE;
    }

    if ((parent == NULL) || (s < (u64)parent->start) ||
        (e > (u64)parent->end)) {
        if (!quiet)
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s window [%llx-%llx] outside parent %pR - skip\n",
                pci_name(br), s, e, parent);
        return -EINVAL;
    }

    /*
     * Coverage rule: a live window may only grow, never uncover what
     * it already contains.  Everything mounted under this window in
     * the resource tree - child bridge windows and placed endpoint
     * BARs - keeps decoding through the update only if the new range
     * contains it.  One armed attempt died here: a "relocate because
     * it did not fit the freshly written parent" branch shrank
     * 01:00.0's window and silently orphaned the 08 subtree, whose
     * GPUs then read all-ones for the rest of the boot.
     */
    if (br->subordinate != NULL) {
        struct nv_rebar_cov cov;

        cov.s = s;
        cov.e = e;
        cov.pref = pref;
        cov.bad = NULL;
        cov.bad_idx = 0;
        pci_walk_bus(br->subordinate, nv_rebar_cov_check, &cov);
        if (cov.bad != NULL) {
            if (!quiet)
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: %s %s window [%llx-%llx] would uncover "
                    "%s %pR - refusing (coverage rule).\n", pci_name(br),
                    pref ? "pref" : "mem", s, e, pci_name(cov.bad),
                    &cov.bad->resource[cov.bad_idx]);
            return -ENOSPC;
        }
    }

    return 0;
}

static int nv_rebar_set_win(struct pci_dev *br, int idx, u64 s, u64 e,
                            struct resource *parent, bool pref)
{
    struct resource *r = &br->resource[idx];
    const char *name;
    int ret;

    if (parent == NULL)
        parent = &iomem_resource;

    if (r->parent && (r->start == (resource_size_t)s) &&
        (r->end == (resource_size_t)e) && !(r->flags & IORESOURCE_UNSET))
        return 0;

    ret = nv_rebar_win_feasible(br, s, e, parent, pref, false);
    if (ret != 0)
        return ret;

    if (r->parent)
        release_resource(r);
    name = nv_rebar_win_name(br);
    if (name != NULL)
        r->name = name;
    r->start = s;
    r->end = e;
    r->flags = IORESOURCE_MEM | (pref ? IORESOURCE_PREFETCH : 0) |
               IORESOURCE_WINDOW;
    if (insert_resource(parent, r) != 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s insert window [%llx-%llx] failed\n",
            pci_name(br), s, e);
        r->start = 0;
        r->end = 0;
        r->flags = 0;
        return -EBUSY;
    }

    nv_rebar_wr_win_hw(br, s, e, pref);
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: %s %s window -> [%llx-%llx]\n",
        pci_name(br), pref ? "pref" : "mem", s, e);
    return 0;
}

/* Widen one side (64-bit pref or 32-bit mem) of the chain above a leaf. */
/*
 * Even when surgery orphans a bridge window out of the global
 * resource tree, the kernel still knows the host bridge's real
 * address domains in the pci_host_bridge window list (the 32-bit
 * hole, the 64-bit space).  Prefer the host window containing the
 * bridge's programmed range; otherwise the largest usable one.
 */
static struct resource *nv_rebar_host_aperture(struct pci_dev *br, bool pref,
                                               struct resource *win)
{
    struct pci_host_bridge *hb;
    struct resource_entry *w;
    struct resource *contain = NULL, *wide = NULL;

    hb = pci_find_host_bridge(br->bus);
    if (hb == NULL)
        return NULL;

    resource_list_for_each_entry(w, &hb->windows) {
        struct resource *wr = w->res;

        if (!(wr->flags & IORESOURCE_MEM))
            continue;
        if (pref && (wr->end < SZ_4G))
            continue;
        if (!pref && (wr->start >= SZ_4G))
            continue;
        if ((win != NULL) && (resource_size(win) != 0) &&
            (wr->start <= win->start) && (wr->end >= win->end)) {
            if ((contain == NULL) ||
                (resource_size(wr) < resource_size(contain)))
                contain = wr;
            continue;
        }
        if ((wide == NULL) || (resource_size(wr) > resource_size(wide)))
            wide = wr;
    }
    return (contain != NULL) ? contain : wide;
}

/*
 * M15 #5: the fabric ceiling - what the GPU's own root port window can
 * actually afford.  The boot-B incident proved the host-bridge window is
 * the OUTER WALL, not the budget: everything below a root port must tile
 * inside THAT port's programmed prefetch window (this box: 256G host
 * window, 128G root-port window, and the certified era is exactly half
 * of the root window in BARs - 4x16G - with peers, growth headroom and
 * alignment living in the other half).
 *
 * Measured rule (M15 #6: two regimes of one half-window law, see the
 * tail of this function - R/(2n) where the port window is meaningfully
 * programmed, falling back to the host-aperture share H/(2n) on a cold
 * BIOS whose port window only sizes the firmware BARs):
 *
 *   ceiling = R / (2 * n)
 *
 *   R = the prefetch window of the highest bridge under the host bridge
 *       on this GPU's chain (root-side PEX port), read LIVE from config
 *       space (boot-49: the kernel dev->resource view of bus-00 bridges
 *       is phase-dependent) and clamped into the host bridge's 64-bit
 *       aperture (garbage window contents then fail closed instead of
 *       inflating the budget).
 *   n = NVIDIA display-class GPUs present inside R's bus range - the
 *       GPUs actually sharing that budget, found by bus topology, not
 *       by BAR placement (placement is what we are deciding).
 *   The /2 is this campaign's aperture-slack law with 20+ boots of
 *   empirical pedigree: BARs claim at most half the window; the kernel's
 *   window-repack fragility (the boot-4/5/19 aliasing family) is why the
 *   other half is never spent.
 *
 * Returns 0 when no ceiling is measurable (no bridge chain, no live
 * window): callers treat that as "fabric unknown" and keep whatever the
 * typed target says - the fallback direction that has been live-certed
 * all campaign, never a guessed number.
 */
static u64 nv_rebar_fabric_ceiling(struct pci_dev *self)
{
	struct pci_dev *rootbr = NULL, *g = NULL;
	struct pci_bus *bus;
	u64 span, cap, hspan, wlo, whi;
	u8 sbb, sub;
	int n = 0;

	for (bus = self->bus; bus != NULL; ) {
		struct pci_dev *br = bus->self;

		if (br == NULL)
			break;
		rootbr = br;   /* last bridge before the host bridge */
		bus = br->bus;
	}
	if (rootbr == NULL)
		return 0;   /* device sits on the host bus: no window to budget */

	/*
	 * Boot-49 evidence: the kernel's dev->resource view of a bus-00
	 * root port is phase-dependent (empty at module init, repopulated
	 * with the GROWN window after the takeover's repack, empty again
	 * later).  Config space is what the hardware decodes and what the
	 * placement domain actually is: read the bridge prefetch window
	 * registers directly.
	 */
	{
		u16 pref, pref_limit;
		u32 base_hi, limit_hi;

		if (pci_read_config_word(rootbr, PCI_PREF_MEMORY_BASE, &pref) ||
		    pci_read_config_word(rootbr, PCI_PREF_MEMORY_LIMIT,
					 &pref_limit) ||
		    pci_read_config_dword(rootbr, PCI_PREF_BASE_UPPER32,
					  &base_hi) ||
		    pci_read_config_dword(rootbr, PCI_PREF_LIMIT_UPPER32,
					  &limit_hi))
			return 0;   /* config unreadable: fabric unknown */

		if ((pref_limit & PCI_PREF_RANGE_MASK) <
		    (pref & PCI_PREF_RANGE_MASK))
			return 0;   /* window disabled */

		/*
		 * No 64-bit type-bit guard: boot-49 caught this firmware
		 * programming the root-port window with 32-bit type bits
		 * while the UPPER32 registers hold the real above-4G
		 * address (lspci labels the 128G/261G window [32-bit]).
		 * What the registers decode IS the placement domain; the
		 * host-aperture intersection below is the real guard -
		 * garbage upper registers produce no host overlap and
		 * fail closed, whereas a type field would false-negative
		 * on demonstrably sloppy firmware.
		 */
		wlo = (((u64)(pref & PCI_PREF_RANGE_MASK) << 16) |
		       ((u64)base_hi << 32));
		whi = (((u64)(pref_limit & PCI_PREF_RANGE_MASK) << 16) |
		       ((u64)limit_hi << 32)) | 0xfffff;
	}

	/*
	 * Host bridge's 64-bit aperture H (kernel host-bridge window
	 * list - the one resource view that never lies, per the
	 * boot-49 phase-dependence note above), and the port window
	 * clamped into it (garbage upper registers -> no overlap ->
	 * fail closed).
	 */
	{
		struct resource portw;
		struct resource *hap;

		memset(&portw, 0, sizeof(portw));
		portw.start = wlo;
		portw.end = whi;
		portw.flags = IORESOURCE_MEM | IORESOURCE_PREFETCH;
		hap = nv_rebar_host_aperture(rootbr, true, &portw);
		if (hap == NULL)
			return 0;   /* host domains unknown */
		hspan = (u64)(hap->end - hap->start) + 1;
		if (hspan < SZ_4G)
			return 0;
		if ((u64)hap->start > wlo)
			wlo = (u64)hap->start;
		if ((u64)hap->end < whi)
			whi = (u64)hap->end;
		if (whi < wlo)
			return 0;   /* no host overlap: unmeasurable */
		span = whi - wlo + 1;
	}

	pci_read_config_byte(rootbr, PCI_SECONDARY_BUS, &sbb);
	pci_read_config_byte(rootbr, PCI_SUBORDINATE_BUS, &sub);

	while ((g = pci_get_device(PCI_VENDOR_ID_NVIDIA, PCI_ANY_ID, g)) != NULL) {
		if ((g->class >> 16) != PCI_BASE_CLASS_DISPLAY ||
		    pci_domain_nr(g->bus) != pci_domain_nr(self->bus))
			continue;   /* pci_get_device drops the previous reference */
		if (g->bus->number >= sbb && g->bus->number <= sub)
			n++;
	}
	if (n == 0)
		n = 1;   /* self must count even if enumeration raced */

	/*
	 * M15 #6: one half-window law, two measurement regimes.
	 *
	 * H/(2n) is the platform-maximum per-row share: the root port
	 * window is itself growable, but only inside the host aperture,
	 * and the half-window slack rule (boots 4/5/19 aliasing family;
	 * boot-B spent its entire root window on BARs) is platform law.
	 *
	 * Where the root port window is ALREADY programmed to a
	 * meaningful size (steady state, warm rebinds), R/(2n) is the
	 * budget the fabric declares right now and it governs: it
	 * measures boot-B's 32G asks illegal against the era window
	 * (16411M here) and caps a future over-typed target without
	 * ever asking the takeover for surgery.
	 *
	 * On a cold BIOS the port window is sized for the firmware BARs
	 * (boot-51: ~1.9G with the 64M-BAR baseline) - a starting
	 * condition, not a budget: the takeover grows it (certified
	 * boot-50/51 rebuilt canonical 4x16G from exactly that state).
	 * Governing cold-init by R would step a healthy 16G era down to
	 * a few hundred MB, so the ceiling falls back to the H share
	 * and the typed target passes untouched.
	 */
	cap = hspan / (2 * (u64)n);   /* platform max */
	if (span >= SZ_4G) {
		u64 now = span / (2 * (u64)n);

		if (now < cap)
			cap = now;
	}
	return cap;
}

/*
 * M15 #7 (was M15 #5/#1): resolve the DEFAULT growth target for a GPU
 * the manifest never spoke to: the largest size this GPU's ReBAR table
 * supports that fits under min(declared desirable default, fabric
 * ceiling).  Unlike the old pure-ceiling rule, an unmeasurable ceiling
 * no longer means "no target" - the operator's declaration stands and
 * the takeover's own fail-closed machinery (extent half-aperture law,
 * honest-envelope clamps, readback gates) guards placement; this also
 * retires forever the stock "largest supported" fall-through that a
 * missing manifest used to reach (32G+ BARs, boot-B class).
 * Returns 0 only when the ReBAR table yields nothing plannable.
 */
static u64 nv_rebar_derived_target(struct pci_dev *self)
{
	u64 want = (u64)NV_REBAR_DEFAULT_TARGET_MB * 1024 * 1024;
	u64 ceiling = nv_rebar_fabric_ceiling(self);
	unsigned long sizes;
	int exp;

	if ((ceiling != 0) && (ceiling < want))
		want = ceiling;

	sizes = pci_rebar_get_possible_sizes(self, NV_GPU_BAR1);
	if (sizes == 0)
		return 0;
	for (exp = fls64(sizes) - 1; exp >= 0; exp--) {
		if (test_bit(exp, &sizes) &&
		    pci_rebar_size_to_bytes(exp) <= want)
			return pci_rebar_size_to_bytes(exp);
	}
	return 0;
}

/*
 * M15 #1 (BOOT-28) corrected by M15 #5b: this gate selects the zero-link-
 * event growth route (rows grow to their own target; no bridge leaves the
 * tree).  The BOOT-28 opening condition "knob || derivable" quietly
 * assumed derivation was the only target source.  Boot-49 proved the
 * coupling fatal: the operator had typed a global target driving every
 * row, the honest M15 #5 ceiling legitimately measured 0 (kernel
 * resource view of the root port empty at that phase), the gate CLOSED,
 * the two-endpoint 02:08 pair lost its pure-growth route, and the row
 * failed closed at 64M boot geometry while the single-endpoint branches
 * grew fine.  The boot-45/46/48 era had this gate open all along - not
 * because a derivation existed (it was bogus), but because a target
 * existed.  The honest term is the ROW's own authoritative target: the
 * planner only creates plan entries for rows with a typed or derived
 * target (the !found / der == 0 continues in row planning), so a
 * nonzero row target always means growth has somewhere lawful to go.
 * Removal-as-last-resort below consequently stays exactly as unreachable
 * as it has been through the entire M15 era.
 */
static bool nv_rebar_pure_growth_open(u64 row_target_bytes)
{
    return nv_rebar_pure_grow_mb != 0 || row_target_bytes != 0;
}

/*
 * The staged removal + rescan can recreate bridges without their
 * programmed window resources being re-inserted into the global
 * resource tree: resource.parent is NULL although the range is
 * programmed in hardware and decoding.  Re-claim such a window
 * through the kernel; sizing and union logic depend on the parent
 * links, and the hardware remains the truth.
 */
static void nv_rebar_claim_window(struct pci_dev *br, int idx)
{
    struct resource *r;

    if ((br == NULL) || (idx < 0))
        return;
    r = &br->resource[idx];
    if (r->parent)
        return;
    if ((resource_size(r) == 0) || (r->flags & IORESOURCE_UNSET))
        return;
    if (pci_claim_resource(br, idx) != 0)
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s window %d re-claim failed\n",
            pci_name(br), idx);
}

static int nv_rebar_repair_side(struct pci_dev *leaf, bool pref, u64 size,
                                u64 align)
{
    struct pci_dev *chain[NV_REBAR_MAX_CHAIN];
    struct resource *ap, *top;
    struct pci_dev *b;
    int nchain = 0, i, idx, ret;
    u64 gap, ap_lo, ap_hi;
    bool ap_parent = false;

    for (b = leaf; b != NULL && nchain < NV_REBAR_MAX_CHAIN;
         b = b->bus->self)
        chain[nchain++] = b;

    if ((b != NULL) || (nchain >= NV_REBAR_MAX_CHAIN)) {
        nv_printf(NV_DBG_ERRORS, "NVRM: rebar: chain too deep for %s\n",
                  pci_name(leaf));
        return -E2BIG;
    }

    /* Surgery may have orphaned any window in the chain; re-attach
     * all of them before anything reads their tree links. */
    for (i = 0; i < nchain; i++)
        nv_rebar_claim_window(chain[i], nv_rebar_win_idx(chain[i], pref));

    idx = nv_rebar_win_idx(chain[nchain - 1], pref);
    if (idx < 0)
        return -ENODEV;
    top = &chain[nchain - 1]->resource[idx];
    ap = top->parent;
    if (ap != NULL) {
        ap_parent = true;
        ap_lo = ap->start;
        ap_hi = ap->end;
    } else {
        /*
         * Parent could not be re-attached (attempt #8: the kernel
         * refuses to claim the bus-0 window over its own live tree
         * twin).  UNSET is no reason to distrust the range - after
         * surgery the registers decode while the bookkeeping says
         * otherwise.  Use the host bridge's address domains; last
         * resort, what the bridge itself decodes right now.
         */
        ap = nv_rebar_host_aperture(chain[nchain - 1], pref,
                                    (resource_size(top) != 0) ? top : NULL);
        if (ap != NULL) {
            ap_lo = ap->start;
            ap_hi = ap->end;
        } else if (resource_size(top) != 0) {
            ap_lo = top->start;
            ap_hi = top->end;
        } else {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: no aperture above %s (%s win%d [%llx-%llx] flags %lx)\n",
                pci_name(chain[nchain - 1]), pref ? "pref" : "mem",
                idx, (u64)top->start, (u64)top->end,
                (unsigned long)top->flags);
            return -EINVAL;
        }
    }
    if (!pref && (ap_hi > 0xffffffffULL))
        ap_hi = 0xffffffffULL;   /* a 32-bit window cannot pass 4G */

    /*
     * Pick the first gap whose union EVERY bridge in the chain may
     * legally take: one ancestor refusing over lateral windows or
     * uncovered children makes the whole repair all-or-nothing, so
     * dry-run the chain before touching any register and try the
     * next gap otherwise.
     */
    {
        u64 us[NV_REBAR_MAX_CHAIN];
        u64 ue[NV_REBAR_MAX_CHAIN];
        u64 try_lo = ap_lo;
        int attempt, k;

        /*
         * The chain's own windows are what this repair grows; they
         * must not occupy the aperture against find_gap (boot-5:
         * kernel-repacked 00:01.0 window [4016000000-7e271fffff]
         * alone "occupied" 248G and starved the search).  They stay
         * policed by the union/feasibility dry-run below.
         */
        for (i = 0; i < nchain; i++)
            g_nv_rebar_occ_excl[i] = chain[i];
        g_nv_rebar_nexcl = nchain;
        nv_rebar_collect_occupied(pci_domain_nr(leaf->bus));

        gap = 0;
        for (attempt = 0; attempt < 64; attempt++) {
            u64 cand = nv_rebar_find_gap(try_lo, ap_hi, size, align);
            bool fail = false;
            int k;

            if (cand == 0)
                break;

            /* k = 0 is the bus-0 bridge, k = nchain-1 the leaf */
            for (i = nchain - 1, k = 0; i >= 0; i--, k++) {
                struct pci_dev *br = chain[i];
                struct resource par;
                struct resource *r;
                int j = nv_rebar_win_idx(br, pref);

                if (j < 0) {
                    fail = true;
                    break;
                }
                r = &br->resource[j];
                /*
                 * A programmed window is NEVER relocated, tree state
                 * or not (UNSET included - surgery sets it while the
                 * registers decode): only empty windows take the
                 * bare gap.  A cleared surgery ghost [0,0] counts as
                 * empty too: its size-1 artifact would otherwise
                 * anchor the union at address 0 (the kernel's own
                 * overlap math treats [0,0] as nothing; nv_rebar_-
                 * cov_check has known this since the attempt-#17
                 * journal, the gap loop did not).
                 */
                if ((resource_size(r) == 0) ||
                    ((r->start == 0) && (r->end == 0)) ||
                    !(r->flags & IORESOURCE_MEM)) {
                    us[k] = cand;
                    ue[k] = cand + size - 1;
                } else {
                    us[k] = min_t(u64, r->start, cand);
                    ue[k] = max_t(u64, r->end, cand + size - 1);
                }

                par.flags = IORESOURCE_MEM;
                par.name = "rebar-gap";
                if (i == nchain - 1) {
                    par.start = ap_lo;
                    par.end = ap_hi;
                } else {
                    par.start = us[k - 1];
                    par.end = ue[k - 1];
                }

                if (nv_rebar_win_feasible(br, us[k], ue[k], &par, pref,
                                          attempt > 3) != 0) {
                    fail = true;
                    break;
                }
            }
            if (!fail) {
                gap = cand;
                break;
            }
            try_lo = cand + NV_REBAR_MB;
        }

        if (gap == 0) {
            g_nv_rebar_nexcl = 0;
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: no placeable %llx-byte gap for %s (%s) ap [%llx-%llx] occ %d\n",
                size, pci_name(leaf), pref ? "pref" : "mem",
                ap_lo, ap_hi, g_nv_rebar_nocc);
            return -ENOSPC;
        }

        /* find_gap is done; the chain windows go back under occupancy
         * policing for everything downstream. */
        g_nv_rebar_nexcl = 0;

        /* Commit the validated ranges top-down (chain top first). */
        for (i = nchain - 1, k = 0; i >= 0; i--, k++) {
            struct pci_dev *br = chain[i];
            struct resource *par;
            int j = nv_rebar_win_idx(br, pref);

            if (j < 0)
                return -ENODEV;

            if (i == nchain - 1) {
                /* insert under the real parent only if it IS one */
                par = ap_parent ? ap : &iomem_resource;
            } else {
                int pj = nv_rebar_win_idx(chain[i + 1], pref);

                if (pj < 0)
                    return -ENODEV;
                par = &chain[i + 1]->resource[pj];
            }

            ret = nv_rebar_set_win(br, j, us[k], ue[k], par, pref);
            if (ret != 0)
                return ret;
        }
    }
    return 0;
}

/*
 * Subtree repack (attempt #16 lesson): a chain repair moves windows of
 * ONE endpoint's ancestry; when a surviving GPU's DSP window already
 * overlaps the broken one's, every legal move for the broken side is
 * blocked by the healthy sibling and no gap exists at any depth.  The
 * proven alternative is to rebuild ALL windows of a subtree at once,
 * sized from demand and packed without lateral overlap.  Only subtrees
 * with zero bound traffic may be repacked: a successfully probed GPU is
 * running GSP traffic through its windows right now (the audio
 * functions are the exception and stay bind-blocked/snatched).
 */

/* True when any endpoint under br already has a driver bound. */
static bool nv_rebar_subtree_bound(struct pci_dev *br)
{
    struct pci_bus *bus = br->subordinate;
    struct pci_dev *dev;

    if (bus == NULL)
        return false;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        if (pci_is_bridge(dev)) {
            if (nv_rebar_subtree_bound(dev))
                return true;
            continue;
        }
        if (dev->driver != NULL)
            return true;
    }
    return false;
}

/*
 * Highest bridge above gpu whose subtree carries no bound traffic: the
 * unit a repack may safely rebuild.  Its parent's window is the pool
 * the rebuilt windows must fit in, so it never moves.
 */
static struct pci_dev *nv_rebar_repack_root(struct pci_dev *gpu)
{
    struct pci_dev *cur, *root = NULL;

    if (gpu->bus == NULL)
        return NULL;

    for (cur = gpu->bus->self; cur != NULL; ) {
        if (nv_rebar_subtree_bound(cur))
            break;
        root = cur;
        if (cur->bus == NULL || cur->bus->self == cur)
            break;
        cur = cur->bus->self;
    }
    return root;
}

/* The plan row describing this function, if it is a planned endpoint. */
static const struct nv_rebar_plan *
nv_rebar_plan_for(const struct pci_dev *dev,
                  const struct nv_rebar_plan *plan, int nplan)
{
    int i;

    for (i = 0; i < nplan; i++) {
        if ((pci_domain_nr(dev->bus) == (int)plan[i].domain) &&
            (dev->bus->number == plan[i].bus) &&
            (dev->devfn == plan[i].devfn))
            return &plan[i];
    }
    return NULL;
}

static u64 nv_rebar_rom_need(const struct pci_dev *dev, bool pref)
{
    const struct resource *r = &dev->resource[PCI_ROM_RESOURCE];
    u64 sz = resource_size(r);

    if (sz == 0)
        return 0;
    /* disabled ROMs (flags 0) have historically been 32-bit types */
    if (r->flags == 0)
        return pref ? 0 : sz;
    if (!(r->flags & IORESOURCE_MEM))
        return 0;
    return (bool)(r->flags & IORESOURCE_PREFETCH) == pref ? sz : 0;
}

/*
 * What the functions directly on bus need on this side, including each
 * child bridge's own window demand; *max_align gets the largest single
 * alignment any block inside must be able to honor.
 */
/*
 * Plausibility for one BAR size feeding demand arithmetic.  This box
 * intermittently answers config reads mid-rescan with garbled values
 * (attempt #16's 48M non-pow2 BAR1; #21's 114 TB mem demand, from a
 * single poisoned BAR, which then drove a false "doesn't fit" into
 * the teardown path and cost the whole subtree).  The power-of-two
 * and 4K-floor rules are PCIe spec invariants and stay literal.
 * The upper bound used to be a hardcoded 16G ("nothing legitimate
 * on this hardware is over 16G") - the same era-provincialism this
 * filter exists to catch: a legitimate 32G+ BAR1 on larger silicon
 * would read as corruption and drive the exact false "no space"
 * teardown #21 cost a subtree.  Derive the ceiling from live fabric
 * truth instead: every BAR on this device's side must land inside
 * ONE host-bridge window, so a size above the widest such window can
 * not be assigned anywhere in this system - such a read is garbled
 * or describes an impossible device, and must not enter demand
 * arithmetic either way.  The host bridge windows are firmware
 * truth (not config reads), already the trusted aperture source in
 * nv_rebar_host_aperture().  With no aperture resolvable there is
 * no live truth to invoke: the filter must not reject what it
 * cannot disprove, so fall back to spec rules only - the pre-filter
 * status quo - rather than starve window sizing by rejecting real
 * BARs.
 */
static bool nv_rebar_sz_ok(struct pci_dev *dev, u64 sz, bool pref)
{
    struct resource *ap;

    if ((sz < SZ_4K) || !is_power_of_2(sz))
        return false;

    ap = (dev != NULL) ? nv_rebar_host_aperture(dev, pref, NULL) : NULL;
    if (ap == NULL)
        return true;

    return sz <= resource_size(ap);
}

static u64 nv_rebar_side_demand(struct pci_bus *bus, bool pref,
                                const struct nv_rebar_plan *plan, int nplan,
                                u64 *max_align, int depth)
{
    struct pci_dev *dev;
    u64 need = 0;
    int gi;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return 0;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        const struct nv_rebar_plan *pp;
        u64 sub_align = SZ_1M;

        if (pci_is_bridge(dev)) {
            u64 sub;

            if (dev->subordinate == NULL)
                continue;
            sub = nv_rebar_side_demand(dev->subordinate, pref, plan, nplan,
                                       &sub_align, depth + 1);
            sub += nv_rebar_rom_need(dev, pref);
            if (sub == 0)
                continue;       /* dead slot: its stale window stays */
            need += ALIGN(sub + SZ_1M, SZ_1M);
            if (sub_align > *max_align)
                *max_align = sub_align;
            continue;
        }

        pp = nv_rebar_plan_for(dev, plan, nplan);
        if (pp != NULL) {
            /*
             * Planned endpoints size from the trusted boot capture,
             * with BAR1 swapped to this device's target (the window
             * must hold the size we are RESIZING to, not to).
             */
            u64 want = pci_rebar_size_to_bytes(pp->size_exp);
            int i;

            for (i = 0; i < PCI_BRIDGE_RESOURCES; i++) {
                u64 sz = (i == NV_GPU_BAR1) ? want : pp->bar_sz[i];
                bool is_pref = (i == NV_GPU_BAR1) || (i == 3);

                if ((sz == 0) || (is_pref != pref) ||
                    !nv_rebar_sz_ok(dev, sz, is_pref))
                    continue;
                need += ALIGN(sz, SZ_1M);
                if ((sz > *max_align) && (sz <= (256ULL * SZ_1M)))
                    *max_align = sz;
            }
            need += ALIGN(nv_rebar_rom_need(dev, pref), SZ_1M);
            continue;
        }

        /* unplanned functions (audio): actual sized BARs */
        {
            int i;

            for (i = 0; i < PCI_BRIDGE_RESOURCES; i++) {
                const struct resource *r = &dev->resource[i];
                u64 sz = resource_size(r);

                if ((sz == 0) || !(r->flags & IORESOURCE_MEM))
                    continue;
                if ((bool)(r->flags & IORESOURCE_PREFETCH) != pref)
                    continue;
                if (!nv_rebar_sz_ok(dev, sz, pref))
                    continue;
                need += ALIGN(sz, SZ_1M);
            }
            need += ALIGN(nv_rebar_rom_need(dev, pref), SZ_1M);
        }
    }

    /* Demand of functions this repack already removed from this bus. */
    for (gi = 0; gi < g_nv_rebar_nghosts; gi++) {
        const struct nv_rebar_ghost *gh = &g_nv_rebar_ghosts[gi];
        bool live = false;

        if (gh->bus != bus->number)
            continue;
        list_for_each_entry(dev, &bus->devices, bus_list) {
            if ((dev->devfn == gh->devfn) && !pci_is_bridge(dev)) {
                live = true;
                break;
            }
        }
        if (live)
            continue;
        need += gh->need[pref ? 1 : 0];
        if (gh->align[pref ? 1 : 0] > *max_align)
            *max_align = gh->align[pref ? 1 : 0];
    }
    return need;
}

static void nv_rebar_clear_side(struct pci_dev *br, bool pref)
{
    int idx = nv_rebar_win_idx(br, pref);
    struct resource *r;

    if (idx < 0)
        return;
    r = &br->resource[idx];
    if (resource_size(r) == 0)
        return;

    if (r->parent != NULL)
        release_resource(r);
    r->start = 0;
    r->end = 0;
    r->flags = IORESOURCE_MEM | (pref ? IORESOURCE_PREFETCH : 0) |
               IORESOURCE_WINDOW | IORESOURCE_UNSET;
    /* inverted (limit < base) stops the bridge decoding this side */
    nv_rebar_wr_win_hw(br, 0xfffffff0, 0, pref);
}

static void nv_rebar_clear_bus_side(struct pci_bus *bus, bool pref, int depth)
{
    struct pci_dev *dev;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        if (pci_is_bridge(dev)) {
            nv_rebar_clear_bus_side(dev->subordinate, pref, depth + 1);
            nv_rebar_clear_side(dev, pref);
        }
    }
}

/* remove every endpoint function in the subtree (deepest buses first) */
static void nv_rebar_remove_bus_endpoints(struct pci_bus *bus, int depth)
{
    struct pci_dev *dev;
    unsigned short slots[16];
    int nslots = 0;
    int i, k;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        if (pci_is_bridge(dev))
            nv_rebar_remove_bus_endpoints(dev->subordinate, depth + 1);
    }

    /*
     * Collect slots first: removing by cursor would advance a list
     * cursor through the device it just freed (fn0's removal takes
     * fn1's slot along with the "next" entry).
     */
    list_for_each_entry(dev, &bus->devices, bus_list) {
        unsigned slot;

        if (pci_is_bridge(dev))
            continue;
        slot = PCI_SLOT(dev->devfn);
        for (i = 0; i < nslots; i++) {
            if (slots[i] == slot)
                break;
        }
        if ((i == nslots) && (nslots < ARRAY_SIZE(slots)))
            slots[nslots++] = slot;
    }

    for (k = 0; k < nslots; k++) {
        int fn;

        for (fn = 0; fn <= 7; fn++) {
            struct pci_dev *d = pci_get_slot(bus,
                                        PCI_DEVFN(slots[k], fn));

            if (d == NULL)
                continue;
            pci_stop_and_remove_bus_device(d);
            pci_dev_put(d);
        }
    }
}

static bool nv_rebar_pack_hits(const struct pci_dev *skip, u64 s, u64 e,
                               u64 *past)
{
    int i;

    for (i = 0; i < g_nv_rebar_nocc; i++) {
        u64 os = g_nv_rebar_occs[i].s;
        u64 oe = g_nv_rebar_occs[i].e;

        if (nv_rebar_pool_active && (os >= nv_rebar_pool_lo) &&
            (oe <= nv_rebar_pool_hi))
            continue;   /* pool's own subtree: it is being rebuilt too */

        /* the pool itself and its ancestors are ours to pack inside */
        if ((os <= s) && (oe >= e))
            continue;

        if ((os > e) || (oe < s))
            continue;

        /* the block's own bridge (already cleared) is not an occupant */
        if (skip != NULL) {
            const struct resource *r;
            int k;

            for (k = 0; k < PCI_NUM_RESOURCES; k++) {
                r = &skip->resource[k];
                if ((r->start == os) && (r->end == oe))
                    break;
            }
            if (k < PCI_NUM_RESOURCES)
                continue;
        }

        *past = oe + 1;
        return true;
    }
    return false;
}

struct nv_rebar_pack_ent {
    struct pci_dev *dev;
    int  idx;
    u64  s, e;
    u64  old_s, old_e;
    bool committed;
};

struct nv_rebar_oldwin {
    struct pci_dev *dev;
    u64 s, e;
};

#define NV_REBAR_MAX_ENTS 32

/*
 * This-side BAR demand of one function directly on a bus, with
 * planned endpoints sized from the trusted boot capture and BAR1
 * swapped to the resize target (the same rule nv_rebar_side_demand
 * applies).  *max_align receives the largest single object size.
 */
/*
 * The list of BAR sizes this function decodes on one side, filtered
 * by nv_rebar_sz_ok (config-read garble must not enter arithmetic).
 */
static int nv_rebar_ep_sizes(struct pci_dev *dev, bool pref,
                             const struct nv_rebar_plan *plan, int nplan,
                             u64 *szs, int cap)
{
    const struct nv_rebar_plan *pp = nv_rebar_plan_for(dev, plan, nplan);
    int n = 0;

    if (pp != NULL) {
        u64 want = pci_rebar_size_to_bytes(pp->size_exp);
        int i;

        for (i = 0; i < PCI_BRIDGE_RESOURCES; i++) {
            u64 sz = (i == NV_GPU_BAR1) ? want : pp->bar_sz[i];
            bool is_pref = (i == NV_GPU_BAR1) || (i == 3);

            if ((sz == 0) || (is_pref != pref) ||
                !nv_rebar_sz_ok(dev, sz, is_pref))
                continue;
            if (n < cap)
                szs[n++] = sz;
        }
    } else {
        int i;

        for (i = 0; i < PCI_BRIDGE_RESOURCES; i++) {
            struct resource *r = &dev->resource[i];
            u64 sz = resource_size(r);

            if ((sz == 0) || !(r->flags & IORESOURCE_MEM))
                continue;
            if ((bool)(r->flags & IORESOURCE_PREFETCH) != pref)
                continue;
            if (!nv_rebar_sz_ok(dev, sz, pref))
                continue;
            if (n < cap)
                szs[n++] = sz;
        }
    }
    return n;
}

static u64 nv_rebar_ep_demand1(struct pci_dev *dev, bool pref,
                               const struct nv_rebar_plan *plan, int nplan,
                               u64 *max_align)
{
    u64 szs[8];
    u64 need = 0;
    int i, n;

    n = nv_rebar_ep_sizes(dev, pref, plan, nplan, szs, 8);
    for (i = 0; i < n; i++) {
        need += ALIGN(szs[i], SZ_1M);
        if ((szs[i] > *max_align) && (szs[i] <= (256ULL * SZ_1M)))
            *max_align = szs[i];
    }
    need += ALIGN(nv_rebar_rom_need(dev, pref), SZ_1M);
    return need;
}

/*
 * Advance the pack cursor over one function's BARs, largest first:
 * each BAR lands at its own size-aligned address (PCI requires BARs
 * aligned to their own size), small BARs trail the big one at 1M
 * granularity instead of each claiming a fresh alignment grid hop,
 * and 2M of allocator slack follows.  Aligning the CONTAINING BRIDGE
 * WINDOW to the largest child BAR - the old rule - burned ~125M of
 * dead zone per 128M GPU on this box and made 4x128M prefite a
 * 938M pool that geometrically holds them (the kernel's own bridge
 * sizing likewise treats windows at page granularity, trying
 * coarser alignment only as a preference).
 */
static int nv_rebar_consume_sizes(u64 *cur, u64 hi, const u64 *szs, int n)
{
    u64 tmp[8];
    int i, j;

    for (i = 0; i < n; i++)
        tmp[i] = szs[i];
    for (i = 1; i < n; i++) {
        u64 v = tmp[i];

        for (j = i - 1; (j >= 0) && (tmp[j] < v); j--)
            tmp[j + 1] = tmp[j];
        tmp[j + 1] = v;
    }
    for (i = 0; i < n; i++) {
        u64 s = ALIGN(*cur, tmp[i]);

        if (s + tmp[i] - 1 > hi)
            return -ENOSPC;
        *cur = s + tmp[i];
    }
    /*
     * No trailing slack: every BAR is aligned to its own size in
     * place, and a few megabytes inserted after a size-aligned BAR
     * would knock the cursor off the next BAR's alignment grid and
     * waste the gap between whole grid slots instead (14M per Ada
     * BAR0 after Blackwell's 64M block on the mem side).
     */
    if (*cur - 1 > hi)
        return -ENOSPC;
    return 0;
}

/* Record every endpoint function in the subtree's demand before the
 * repack removes them; see struct nv_rebar_ghost. */
static void nv_rebar_ghost_bus(struct pci_bus *bus,
                               const struct nv_rebar_plan *plan, int nplan,
                               int depth)
{
    struct pci_dev *dev;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        struct nv_rebar_ghost *gh;
        u64 al = SZ_1M;

        if (pci_is_bridge(dev)) {
            nv_rebar_ghost_bus(dev->subordinate, plan, nplan, depth + 1);
            continue;
        }
        if (g_nv_rebar_nghosts >= (int)ARRAY_SIZE(g_nv_rebar_ghosts))
            continue;
        gh = &g_nv_rebar_ghosts[g_nv_rebar_nghosts];
        gh->bus = bus->number;
        gh->devfn = dev->devfn;
        gh->n[1] = nv_rebar_ep_sizes(dev, true, plan, nplan, gh->sz[1], 6);
        gh->n[0] = nv_rebar_ep_sizes(dev, false, plan, nplan, gh->sz[0], 6);
        gh->need[1] = nv_rebar_ep_demand1(dev, true, plan, nplan, &al);
        gh->align[1] = al;
        al = SZ_1M;
        gh->need[0] = nv_rebar_ep_demand1(dev, false, plan, nplan, &al);
        gh->align[0] = al;
        g_nv_rebar_nghosts++;
    }
}

/*
 * Bottom-up pack: a bridge's subtree is packed from the shared cursor
 * first, then the bridge's own window is set to the EXACT packed
 * extent.  Every committed window thereby contains its children's
 * decodes by construction, and each level's alignment waste is
 * visible in real cursor consumption rather than guessed from a
 * demand sum (attempt #18's mem-side -ENOSPC: 01:00.0's window was
 * sized from demand + slack, while the DSP blocks inside it had to
 * align up to their BAR sizes and overflowed the guess).  Nothing is
 * written here; entries are appended child-first so committing them
 * in reverse order gives strict parent-before-child order.
 */
static int nv_rebar_pack_walk(struct pci_bus *bus, bool pref, u64 *cur,
                              u64 hi, const struct nv_rebar_plan *plan,
                              int nplan, int depth,
                              struct nv_rebar_pack_ent *ents, int *nent,
                              u64 *lo_out)
{
    struct pci_dev *dev;
    u64 lo = ~0ull;
    int gi;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return -EINVAL;

    /*
     * Endpoint functions directly on this bus decode through the
     * parent's window: reserve their space on the cursor before any
     * sibling bridge packs, with 1M of allocator slack per function
     * group (the rescan allocator will later place the real BARs
     * inside the windows committed from this plan).
     */
    list_for_each_entry(dev, &bus->devices, bus_list) {
        u64 szs[6];
        u64 bs;
        int n, rc;

        n = nv_rebar_ep_sizes(dev, pref, plan, nplan, szs, 6);
        if (n == 0)
            continue;
        bs = ALIGN(*cur, SZ_1M);
        rc = nv_rebar_consume_sizes(cur, hi, szs, n);
        if (rc != 0)
            return rc;
        if (bs < lo)
            lo = bs;
    }

    /* Ghosts of endpoints this repack removed (see side_demand). */
    for (gi = 0; gi < g_nv_rebar_nghosts; gi++) {
        const struct nv_rebar_ghost *gh = &g_nv_rebar_ghosts[gi];
        struct pci_dev *d2;
        bool live = false;
        u64 bs;
        int rc;

        if ((gh->bus != bus->number) || (gh->n[pref ? 1 : 0] == 0))
            continue;
        list_for_each_entry(d2, &bus->devices, bus_list) {
            if ((d2->devfn == gh->devfn) && !pci_is_bridge(d2)) {
                live = true;
                break;
            }
        }
        if (live)
            continue;
        bs = ALIGN(*cur, SZ_1M);
        rc = nv_rebar_consume_sizes(cur, hi, gh->sz[pref ? 1 : 0],
                                    gh->n[pref ? 1 : 0]);
        if (rc != 0)
            return rc;
        if (bs < lo)
            lo = bs;
    }

    list_for_each_entry(dev, &bus->devices, bus_list) {
        u64 align = SZ_1M, need, s, e, past, sub_cur, sub_lo;
        int idx, ret;

        if (!pci_is_bridge(dev) || (dev->subordinate == NULL))
            continue;

        need = nv_rebar_side_demand(dev->subordinate, pref, plan, nplan,
                                    &align, depth + 1);
        need += ALIGN(nv_rebar_rom_need(dev, pref), SZ_1M);
        if (need == 0)
            continue;       /* empty subtree on this side: stays cleared */

        idx = nv_rebar_win_idx(dev, pref);
        if (idx < 0)
            return -ENODEV;

        for (;;) {
            int ent0 = *nent;

            s = ALIGN(*cur, SZ_1M);
            sub_cur = s;
            sub_lo = ~0ull;
            ret = nv_rebar_pack_walk(dev->subordinate, pref, &sub_cur, hi,
                                     plan, nplan, depth + 1, ents, nent,
                                     &sub_lo);
            if (ret != 0) {
                *nent = ent0;     /* drop speculative subtree entries */
                return ret;
            }
            if (sub_lo == ~0ull) {
                *nent = ent0;
                break;            /* nothing actually under this one */
            }

            e = sub_cur - 1;
            if (e > hi) {
                *nent = ent0;
                return -ENOSPC;
            }
            if (nv_rebar_pack_hits(dev, s, e, &past)) {
                *nent = ent0;     /* discard entries for this attempt */
                if (past <= *cur)
                    past = *cur + SZ_1M;   /* guarantee progress */
                *cur = past;
                continue;
            }
            if (*nent >= NV_REBAR_MAX_ENTS)
                return -ENOSPC;

            ents[*nent].dev = dev;
            ents[*nent].idx = idx;
            ents[*nent].s = s;
            ents[*nent].e = e;
            (*nent)++;

            if (s < lo)
                lo = s;
            *cur = e + 1;
            break;
        }
    }

    *lo_out = lo;
    return 0;
}

/*
 * M7 dry-run global planner.  Today's branch paths answer "can THIS
 * branch grow HERE" with local candidate walks, and a tainted entry
 * tree (stale kernel-placed anchors, BIOS-misplaced endpoints) can
 * deadlock them on the coverage rule: a live 8G BAR left at its old
 * home makes every window that would uncover it illegal.  The repack
 * paths already solved that with the right distinction - everything
 * this plan owns is excluded from occupancy (chain windows per the
 * boot-5 law, pool filter per the boot-17 law) because we remove and
 * re-place those ourselves; only FOREIGN resources are competition.
 * This function applies that same distinction to the WHOLE cascade at
 * once, before any decision, using the existing packer: one pass
 * computes every bridge window and (derived) every endpoint slot for
 * the full manifest, prints a fits/refuse verdict, and commits nothing.
 * Returns 0 on FITS, negative on REFUSE/unmodelled; with
 * nv_rebar_planner_gate=1 that verdict aborts the pass at the call
 * site before any mutation.  nv_rebar_planner_dryrun=1 additionally
 * makes the pre-bind pass stop right after this print, inertly.
 */
static int nv_rebar_planner_show(struct nv_rebar_plan *plan, int nplan)
{
    struct nv_rebar_pack_ent ents[NV_REBAR_MAX_ENTS];
    struct pci_dev *rp = NULL;
    struct resource *hap, *rootw = NULL;
    u64 cur, lo = ~0ull, top = 0;
    int nent = 0, i, k, wi, ret;
    bool unplanned = false;

    /* Exclude set = every planned endpoint (its stale anchors are
     * ours to move) + every bridge from each endpoint up to and
     * including the bus-0 root port.  Single root port assumed: a
     * plan spread across two RP chains is refused as unmodelled. */
    g_nv_rebar_nexcl = 0;
    for (i = 0; i < nplan; i++) {
        struct pci_dev *br;

        if (g_nv_rebar_nexcl < NV_REBAR_MAX_CHAIN)
            g_nv_rebar_occ_excl[g_nv_rebar_nexcl++] = plan[i].dev;
        for (br = pci_upstream_bridge(plan[i].dev); br != NULL;
             br = pci_upstream_bridge(br)) {
            bool dup = false;

            for (k = 0; k < g_nv_rebar_nexcl; k++)
                if (g_nv_rebar_occ_excl[k] == br)
                    dup = true;
            if (dup || g_nv_rebar_nexcl >= NV_REBAR_MAX_CHAIN)
                continue;
            g_nv_rebar_occ_excl[g_nv_rebar_nexcl++] = br;
            if (br->bus->parent == NULL) {
                if ((rp != NULL) && (rp != br)) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: planner: plan spans %s and %s on two root ports - not modelled.\n",
                        pci_name(rp), pci_name(br));
                    g_nv_rebar_nexcl = 0;
                    return -1;
                }
                rp = br;
            }
        }
    }
    if ((rp == NULL) || (rp->subordinate == NULL)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner: no root port found for plan.\n");
        g_nv_rebar_nexcl = 0;
        return -2;
    }

    wi = nv_rebar_win_idx(rp, true);
    if (wi >= 0)
        rootw = &rp->resource[wi];
    hap = nv_rebar_host_aperture(rp, true, rootw);
    if ((hap == NULL) || (resource_size(hap) == 0)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner: no host aperture above %s.\n",
            pci_name(rp));
        g_nv_rebar_nexcl = 0;
        return -3;
    }

    nv_rebar_pool_lo = (resource_size(rootw) != 0) ? (u64)rootw->start
                                                   : (u64)hap->start;
    nv_rebar_pool_hi = (resource_size(rootw) != 0) ? (u64)rootw->end
                                                   : (u64)hap->end;
    nv_rebar_pool_active = true;
    nv_rebar_collect_occupied(pci_domain_nr(rp->bus));

    cur = (u64)hap->start;
    ret = nv_rebar_pack_walk(rp->subordinate, true, &cur, (u64)hap->end,
                             plan, nplan, 0, ents, &nent, &lo);
    nv_rebar_pool_active = false;

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: planner: DRY-RUN aperture [%llx-%llx] poolfilter [%llx-%llx] occ %d excl %d nent %d -> %s\n",
        (u64)hap->start, (u64)hap->end, nv_rebar_pool_lo, nv_rebar_pool_hi,
        g_nv_rebar_nocc, g_nv_rebar_nexcl, nent,
        (ret == 0) ? "FITS" : "REFUSE");
    g_nv_rebar_nexcl = 0;
    for (i = 0; i < nent; i++) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner:   win %s res%d [%llx-%llx] %lluM\n",
            pci_name(ents[i].dev), ents[i].idx, ents[i].s, ents[i].e,
            (ents[i].e - ents[i].s + 1) >> 20);
        if (ents[i].e > top)
            top = ents[i].e;
    }
    for (i = 0; i < nplan; i++) {
        struct pci_dev *leaf = plan[i].dev->bus->self;
        u64 want = pci_rebar_size_to_bytes(plan[i].size_exp);
        u64 slot = 0;

        for (k = 0; k < nent; k++) {
            if ((leaf != NULL) && (ents[k].dev == leaf))
                slot = ALIGN(ents[k].s, want);
        }
        if (slot == 0)
            unplanned = true;
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner:   gpu %s BAR1 target %lluM -> slot %llx%s\n",
            pci_name(plan[i].dev), want >> 20, slot,
            (slot == 0) ? " (NOT PLANNED - subtree skipped)" : "");
    }
    if (ret != 0)
        return ret;
    if (nent == 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner: plan EMPTY despite %d target(s) - a real pass must refuse this tree.\n",
            nplan);
        return -4;
    }
    if (unplanned) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner: a target endpoint has no slot in a pack that claims to fit - refusing.\n");
        return -5;
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: planner: extent [%llx-%llx] used %lluM of %lluM aperture, margin %lluM.\n",
        lo, top, (top - lo + 1) >> 20,
        (u64)resource_size(hap) >> 20, ((u64)hap->end - top) >> 20);
    return 0;
}

/* Record the side's current window ranges before they are cleared, so
 * a failed commit can put every bridge back exactly as found. */
static void nv_rebar_snapshot_side(struct pci_bus *bus, bool pref,
                                   struct nv_rebar_oldwin *ows, int *n,
                                   int depth)
{
    struct pci_dev *dev;

    if ((bus == NULL) || (depth > NV_REBAR_MAX_CHAIN))
        return;

    list_for_each_entry(dev, &bus->devices, bus_list) {
        int idx;
        struct resource *r;

        if (!pci_is_bridge(dev))
            continue;
        nv_rebar_snapshot_side(dev->subordinate, pref, ows, n, depth + 1);
        idx = nv_rebar_win_idx(dev, pref);
        if (idx < 0)
            continue;
        r = &dev->resource[idx];
        if (*n < NV_REBAR_MAX_ENTS) {
            ows[*n].dev = dev;
            ows[*n].s = r->start;
            ows[*n].e = r->end;
            (*n)++;
        }
    }
}

/*
 * Slot reset law (boot-7b/9 poison, boot-10 cure): endpoints re-added
 * onto a bus whose bridge never went down keep whatever state the cfg
 * churn left inside the GPU, and RM's first MMUTest reads it back
 * bit-flipped (0xabcdabcd -> 0xabcdabdd).  EVERY clean re-add this
 * project has produced (branch-removal waves, boot-7e's chain
 * removal, boot-10's 2-GPU pass) came with link-down-then-up =
 * fundamental-reset semantics.  A repack removes endpoints from LIVE
 * leaf buses, so reset them explicitly: SBR every slot-parent bridge
 * (a bridge whose secondary bus carries no further bridges) under the
 * repacked subtree, after the removals and before the rescan.  The
 * repacked endpoints only - healthy placed GPUs are outside the
 * subtree, and the repack root is branch-local for deferred plans.
 */
static void nv_rebar_reset_slot_bridges(struct pci_bus *bus)
{
    struct pci_bus *child;

    list_for_each_entry(child, &bus->children, node) {
        if (!list_empty(&child->children)) {
            nv_rebar_reset_slot_bridges(child);
            continue;
        }
        if (child->self != NULL) {
            struct pci_dev *br = child->self;
            u16 bc = 0;

            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: slot reset: SBR %s before re-enumerating bus %02x\n",
                pci_name(br), child->number);
            pci_read_config_word(br, PCI_BRIDGE_CONTROL, &bc);
            pci_write_config_word(br, PCI_BRIDGE_CONTROL, bc | 0x0040);
            msleep(250);
            pci_write_config_word(br, PCI_BRIDGE_CONTROL, bc);
            msleep(1500);
        }
    }
}

/*
 * Grow the deferred branch DSP's window into the SIBLING-SAFE slack
 * of its parent (chain) window, so the deferred repack always finds
 * fits_now and Phase A never relocates the root window itself.
 * Boot-11 lesson: with a 96M branch pool, Phase A grew the 02:08
 * window to [4022000000-4a065fffff] - straight over the sibling
 * 02:00 branch window and the verified 05 BAR parked at
 * 4a00000000 - before the packer's occupancy check refused with
 * ENOSPC (the refusal was clean; the design was not).
 * Boundaries are the OTHER bridges' windows inside the parent's
 * range: placed BARs live inside their own DSP window and are
 * covered by it, and ancestors are containers, not siblings.
 * Growing a window only ADDS territory, so the subtree's live BARs
 * stay covered throughout - no endpoint teardown is needed first.
 */
static bool nv_rebar_bridge_under(struct pci_dev *br, struct pci_dev *anc)
{
    struct pci_bus *b;

    if (br == NULL || anc == NULL)
        return false;
    for (b = br->bus; b != NULL; b = b->parent)
        if (b->self == anc)
            return true;
    return false;
}

static void nv_rebar_grow_branch_slack(struct pci_dev *dsp, bool pref)
{
    struct pci_dev *parent = dsp->bus ? dsp->bus->self : NULL;
    int pidx = parent ? nv_rebar_win_idx(parent, pref) : -1;
    int ridx = nv_rebar_win_idx(dsp, pref);
    struct resource *pw, *rw;
    u64 gl, gh, cur_s, cur_e;
    struct pci_dev *br2 = NULL;

    if (parent == NULL || pidx < 0 || ridx < 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s slack pre-grow INERT: parent=%s pidx=%d ridx=%d.\n",
            pci_name(dsp), parent ? pci_name(parent) : "NONE", pidx, ridx);
        return;
    }
    pw = &parent->resource[pidx];
    rw = &dsp->resource[ridx];
    /* NOT IORESOURCE_WINDOW: boot-13 proved windows the KERNEL
     * (re)assigned come without it (02:08 read flags 0x102201) -
     * demanding it made the pre-grow inert on exactly its intended
     * subject.  start+size+UNSET are the honest placement checks. */
    if (resource_size(pw) == 0 || (pw->flags & IORESOURCE_UNSET) ||
        resource_size(rw) == 0 || rw->start == 0 ||
        (rw->flags & IORESOURCE_UNSET)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s slack pre-grow INERT: pw %pR flags %lx rw %pR flags %lx.\n",
            pci_name(dsp), pw, (unsigned long)pw->flags, rw,
            (unsigned long)rw->flags);
        return;
    }

    gl = pw->start;
    gh = pw->end;
    cur_s = rw->start;
    cur_e = rw->end;

    for_each_pci_dev(br2) {
        struct resource *w;
        int idx;

        if (br2 == dsp || nv_rebar_bridge_under(br2, dsp) ||
            nv_rebar_bridge_under(dsp, br2))
            continue;                       /* subtree member or ancestor */
        idx = nv_rebar_win_idx(br2, pref);
        if (idx < 0)
            continue;
        w = &br2->resource[idx];
        /* Same lesson as the entry guard: kernel-reassigned windows
         * can lack IORESOURCE_WINDOW, and a MISSED boundary here is
         * a TRAMPLED sibling - judge placement by address only. */
        if (resource_size(w) == 0 || w->start == 0 ||
            (w->flags & IORESOURCE_UNSET))
            continue;
        if (w->start < pw->start || w->end > pw->end)
            continue;                       /* outside the pool */
        if (w->end < cur_s && w->end + 1 > gl)
            gl = w->end + 1;
        else if (w->start > cur_e && w->start - 1 < gh)
            gh = w->start - 1;
    }
    /* 1 MB window granularity */
    gl &= ~((u64)SZ_1M - 1);
    gh |= (SZ_1M - 1);

    if (gl == cur_s && gh == cur_e) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s branch window already at sibling slack [%llx-%llx].\n",
            pci_name(dsp), cur_s, cur_e);
        return;
    }

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pre-growing %s pref window into branch slack [%llx-%llx] (%llx MB)\n",
        pci_name(dsp), gl, gh, (gh - gl + 1) >> 20);
    if (nv_rebar_set_win(dsp, ridx, gl, gh, pw, pref) != 0)
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s slack pre-grow refused - repack will fall back to its own sizing.\n",
            pci_name(dsp));
}

/*
 * Rebuild one side's windows under root and rescan its subtree.
 *
 * Three phases, in this order:
 *  A) demand sizing and, if the pool is too small, a non-destructive
 *     move/grow of the root window itself;
 *  B) take the side down and run the FULL plan as pure arithmetic.
 *     A plan that cannot fit fails here, after removal but before any
 *     window write - attempt #18 failed in the opposite order (it
 *     wrote 01:00.0's tightened window, then discovered its children
 *     could not fit, and left the tree half-eaten with a 34M root
 *     window that uncovered the healthy subtrees);
 *  C) commit the pre-validated windows top-down.  Any refused write
 *     rolls every committed window back to its pre-teardown range.
 * Returns 0 when the subtree was repacked.
 */
/*
 * Rebuild with patience.  SBR'd links on this fabric retrain on
 * their own schedule: boot-14 lost BOTH deferred endpoints to a
 * single rescan run ~1 s after their slot SBRs, while a presence
 * round minutes later found them with one rescan.  Rescan UNTIL
 * every plan endpoint under this root's bus range is present.
 * In-place rescans do not touch links, so they are always legal;
 * bridge-removing escalations are NOT (boot-17 law): every
 * endpoint below has already spent its one link generation with
 * the SBRs that opened this rebuild, and a second one produced
 * the 0xabcdabdd bind poison every single time it was attempted.
 * An endpoint still absent here fails its row closed - no lever.
 */
static void nv_rebar_rebuild_subtree(struct pci_bus *bus,
                                     struct pci_dev *root,
                                     const struct nv_rebar_plan *plan,
                                     int nplan)
{
    int round, j;

    for (round = 0; round < 10; round++) {
        bool missing = false;

        pci_rescan_bus(bus);
        msleep(1500);
        for (j = 0; j < nplan; j++) {
            struct pci_dev *f;

            if (plan[j].domain != pci_domain_nr(bus))
                continue;
            if (plan[j].bus < bus->number ||
                plan[j].bus > bus->busn_res.end)
                continue;               /* not in this subtree */
            f = pci_get_domain_bus_and_slot(plan[j].domain,
                                            plan[j].bus,
                                            plan[j].devfn);
            if (f != NULL) {
                pci_dev_put(f);
                continue;
            }
            missing = true;
        }
        if (!missing) {
            if (round > 0)
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: repack rebuild: subtree present after %d rounds.\n",
                    round + 1);
            return;
        }
        msleep(2000);
    }

    /* Still missing: name them, spend nothing further. */
    for (j = 0; j < nplan; j++) {
        struct pci_dev *f;

        if (plan[j].domain != pci_domain_nr(bus))
            continue;
        if (plan[j].bus < bus->number ||
            plan[j].bus > bus->busn_res.end)
            continue;
        f = pci_get_domain_bus_and_slot(plan[j].domain,
                                        plan[j].bus,
                                        plan[j].devfn);
        if (f != NULL) {
            pci_dev_put(f);
            continue;
        }
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: repack rebuild: %04x:%02x:%02x.%x still absent under %s - no second link generation (link-death law): row fails closed.\n",
            plan[j].domain, plan[j].bus,
            PCI_SLOT(plan[j].devfn), PCI_FUNC(plan[j].devfn),
            pci_name(root));
    }
}

static int nv_rebar_repack_side(struct pci_dev *gpu, struct pci_dev *root,
                                bool pref,
                                const struct nv_rebar_plan *plan, int nplan)
{
    struct pci_bus *bus = root->subordinate;
    /* Single-threaded: the resize pass and repair run serialized
     * under pci_lock_rescan_remove.  Kept off the stack because the
     * plan arrays together outweigh a comfortable frame. */
    static struct nv_rebar_pack_ent ents[NV_REBAR_MAX_ENTS];
    static struct nv_rebar_oldwin ows[NV_REBAR_MAX_ENTS];
    u64 need, align = SZ_1M, cur, lo, hi, extent_lo;
    struct resource *rootw, *ap;
    bool fits_now;
    int ridx, ret, nent = 0, nold = 0, i;

    if (bus == NULL)
        return -ENODEV;

    /*
     * MEM SIDE NEVER.  Four machine deaths (#37, arm47c-era, boot-4
     * group pass, boot-6 verify) all end at a mem-side window being
     * rewritten on this fabric; boot-6's was the loudest: the 670M
     * mem window committed on 00:01.0 spanned the ROOT COMPLEX's own
     * NVMe (80000000) and onboard NIC (80180000) BARs - bridge
     * windows that overlap placed root devices eat their traffic -
     * and the box died seconds later with the classic #22 signature.
     * Note nv_rebar_win_overlaps polices bridge windows only, NOT
     * endpoint BARs, so a mem window of ANY width here can silently
     * cover a root device.  Mem-side needs are refused globally;
     * callers treat that as "not repacked" and fall back to pref
     * repair / demote.  The module has never needed a mem repack to
     * succeed; it has needed them refused four times.
     */
    if (!pref) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s mem side under %s NOT repacked: mem surgery forbidden (see boot-6; caller will demote).\n",
            pci_name(gpu), pci_name(root));
        return -EOPNOTSUPP;
    }

    need = nv_rebar_side_demand(bus, pref, plan, nplan, &align, 0);
    if (need == 0)
        return 0;
    /* M14: impossible demand is measured against the live fabric, not
     * the literal 64G (another era's "surely nothing legit is that
     * big"): every repacked window must fit this domain's aperture, so
     * demand beyond the WIDEST firmware window on this side can not be
     * placed by definition - it is the garbled-BAR class (#21's 114 TB
     * from one poisoned read) and must not enter packer arithmetic.
     * With no resolvable aperture, abstain: garbled demand then dies
     * at the gap search's "no placeable gap" refusal instead, which is
     * the same outcome minus the informative print.
     */
    ap = nv_rebar_host_aperture(gpu, pref, NULL);
    if ((ap != NULL) && (need > resource_size(ap))) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s %s demand %llx exceeds aperture 0x%llx - geometry input garbled, refusing repack.\n",
            pci_name(gpu), pref ? "pref" : "mem", need,
            (u64)resource_size(ap));
        return -EIO;
    }

    ridx = nv_rebar_win_idx(root, pref);
    if (ridx < 0)
        return -ENODEV;
    rootw = &root->resource[ridx];

    /*
     * ONE link generation per endpoint per load (boot-17 law): the
     * repack SBRs every slot bridge in its subtree, so it may run
     * only while NO plan endpoint below has spent its generation.
     * boot-17's 0d got perfect geometry from a SECOND generation and
     * still died at bind 0xabcdabdd; the row that needs a second
     * repack simply fails closed - the first generation was already
     * the branch's whole lot.
     */
    if (nv_rebar_churned_under(plan, nplan, root)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: second repack generation under %s refused - endpoints there already spent their one link reset this load (link-death law): row fails closed.\n",
            pci_name(root));
        return -EBUSY;
    }

    fits_now = nv_rebar_fits(rootw->start, rootw->end,
                             need + SZ_1M, align);

    lo = rootw->start;
    hi = rootw->end;

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: repacking %s %s side under %s [%llx-%llx] need %llx align %llx\n",
        pci_name(gpu), pref ? "pref" : "mem", pci_name(root),
        lo, hi, need, align);

    if (fits_now) {
        /*
         * Dry plan while every endpoint is still on its bus and every
         * old window is still live: the pool filter makes the subtree
         * we are about to rebuild invisible to the occupancy check,
         * and everything else in the domain is real competition.  If
         * this plan cannot fit, NOTHING has been touched yet (attempt
         * #20's lesson: a plan computed after the teardown sees only
         * leftover bridge ROMs, sizes windows for ghosts, and its
         * silent nent==0 return even skipped the final rescan - the
         * endpoints removed by that repack never came back).
         */
        cur = lo;
        extent_lo = ~0ull;
        nent = 0;
        nv_rebar_pool_lo = lo;
        nv_rebar_pool_hi = hi;
        nv_rebar_pool_active = true;
        nv_rebar_collect_occupied(pci_domain_nr(root->bus));
        ret = nv_rebar_pack_walk(bus, pref, &cur, hi, plan, nplan,
                                 0, ents, &nent, &extent_lo);
        nv_rebar_pool_active = false;
        if (ret != 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: repack PLAN for %s side under %s failed (%d) "
                "- pool [%llx-%llx] cannot hold it; nothing touched.\n",
                pref ? "pref" : "mem", pci_name(root), ret, lo, hi);
            return ret;
        }
        if (nent == 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s %s plan EMPTY despite demand %llx - "
                "refusing to tear down blind.\n",
                pci_name(root), pref ? "pref" : "mem", need);
            return -ENOSPC;
        }
    }

    g_nv_rebar_nghosts = 0;
    nv_rebar_snapshot_side(bus, pref, ows, &nold, 0);
    nv_rebar_ghost_bus(bus, plan, nplan, 0);
    nv_rebar_remove_bus_endpoints(bus, 0);
    nv_rebar_reset_slot_bridges(bus);
    /* this repack IS the one link generation of everything below */
    nv_rebar_churn_under(plan, nplan, root);
    nv_rebar_clear_bus_side(bus, pref, 0);
    nv_rebar_collect_occupied(pci_domain_nr(root->bus));

    if (!fits_now) {
        /*
         * ROOT MOVE, NEVER UNION GROW (boot-11/15 law): growing the
         * root toward a far gap produced [4016000000-4a065fffff],
         * straddling the verified 02:00/02:04 windows both times.
         * The subtree is down and its side windows cleared, so a
         * MOVE of the root window inside the parent pool is legal
         * exactly where a grow is not.
         *
         * DEMAND-PACKED MOVE (boot-17 law): boot-17 sized its gap
         * from `need` - an ALIGNMENT-BLIND sum - moved the root to
         * [4602000000-4a07ffffff], and only then let the packer
         * (which aligns every BAR to its own size) discover the
         * plan needs ~32G: -ENOSPC AFTER the teardown, burning the
         * branch's single link generation for nothing.  So: pack
         * the parent pool FIRST, with the pool filter on the OLD
         * root bounds (our old occupants ignored, siblings and pins
         * respected) and the chain's windows excluded from
         * occupancy (boot-5 law).  The window then moves to exactly
         * the packed extent - validated before anything is written.
         */
        struct resource *par = rootw->parent;
        u64 r_s = rootw->start, r_e = rootw->end;
        struct pci_dev *anc;

        if (par == NULL)
            par = nv_rebar_host_aperture(root, pref, rootw);
        if (par == NULL) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s no parent pool for root move.\n",
                pci_name(root));
            nv_rebar_rebuild_subtree(bus, root, plan, nplan);
            return -EINVAL;
        }
        g_nv_rebar_nexcl = 0;
        for (anc = root; anc != NULL &&
             g_nv_rebar_nexcl < NV_REBAR_MAX_CHAIN; anc = anc->bus->self)
            g_nv_rebar_occ_excl[g_nv_rebar_nexcl++] = anc;
        nv_rebar_pool_lo = r_s;
        nv_rebar_pool_hi = r_e;
        nv_rebar_pool_active = true;
        nv_rebar_collect_occupied(pci_domain_nr(root->bus));
        g_nv_rebar_nexcl = 0;

        cur = (u64)par->start;
        extent_lo = ~0ull;
        nent = 0;
        ret = nv_rebar_pack_walk(bus, pref, &cur, (u64)par->end,
                                 plan, nplan, 0, ents, &nent,
                                 &extent_lo);
        nv_rebar_pool_active = false;
        if (ret != 0 || nent == 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: no laterally-safe aligned layout for %s %s move in parent pool [%llx-%llx] (need %llx, pack %d) - endpoints restored, row fails closed.\n",
                pci_name(root), pref ? "pref" : "mem",
                (u64)par->start, (u64)par->end, need, ret);
            nv_rebar_rebuild_subtree(bus, root, plan, nplan);
            return ret ? ret : -ENOSPC;
        }

        ret = nv_rebar_set_win(root, ridx, extent_lo, cur - 1, par,
                               pref);
        if (ret != 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s root move to packed extent [%llx-%llx] refused (%d) - endpoints restored, row fails closed.\n",
                pci_name(root), extent_lo, cur - 1, ret);
            nv_rebar_rebuild_subtree(bus, root, plan, nplan);
            return ret;
        }
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s root moved to packed extent [%llx-%llx] in parent pool [%llx-%llx] (%d windows).\n",
            pci_name(root), extent_lo, cur - 1,
            (u64)par->start, (u64)par->end, nent);

        lo = rootw->start;
        hi = rootw->end;
    }

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: %s %s plan: %d windows, extent [%llx-%llx]\n",
        pci_name(root), pref ? "pref" : "mem", nent, extent_lo, cur - 1);

    /* Phase C: commit parent-before-child (entries are child-first). */
    for (i = nent - 1; i >= 0; i--) {
        struct pci_dev *pb = ents[i].dev->bus->self;
        struct resource *pr = &iomem_resource;
        int pidx;

        ents[i].committed = false;
        pidx = (pb != NULL) ? nv_rebar_win_idx(pb, pref) : -1;
        if (pidx >= 0)
            pr = &pb->resource[pidx];

        ents[i].old_s = 0;
        ents[i].old_e = 0;
        for (int k = 0; k < nold; k++) {
            if (ows[k].dev == ents[i].dev) {
                ents[i].old_s = ows[k].s;
                ents[i].old_e = ows[k].e;
                break;
            }
        }

        ret = nv_rebar_set_win(ents[i].dev, ents[i].idx,
                               ents[i].s, ents[i].e, pr, pref);
        if (ret != 0)
            break;
        ents[i].committed = true;
    }

    if (ret != 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s %s commit failed (%d) - rolling back all "
            "committed windows.\n",
            pci_name(root), pref ? "pref" : "mem", ret);
        for (i = nent - 1; i >= 0; i--) {
            struct pci_dev *pb = ents[i].dev->bus->self;
            struct resource *pr = &iomem_resource;
            int pidx;

            if (!ents[i].committed)
                continue;
            pidx = (pb != NULL) ? nv_rebar_win_idx(pb, pref) : -1;
            if (pidx >= 0)
                pr = &pb->resource[pidx];
            if (ents[i].old_s == ents[i].old_e)
                continue;   /* it held nothing before: leave cleared */
            nv_rebar_set_win(ents[i].dev, ents[i].idx,
                             ents[i].old_s, ents[i].old_e, pr, pref);
        }
        /* Endpoints go back regardless of the rollback's own fate:
         * a plan that died mid-commit must still leave the boot
         * geometry re-enumerated, not a subtree of ghosts (boot-15). */
        nv_rebar_rebuild_subtree(bus, root, plan, nplan);
        return ret;
    }

    /*
     * Tighten the root to the packed extent.  A stale wide root
     * window can keep overlapping a SIBLING branch's window, and
     * requests for the healthy GPU under that sibling would then
     * also be forwarded into this (empty over there) subtree and
     * answered with URs - i.e. the healthy GPU's MMIO starts
     * failing although nothing under this root is wrong.
     */
    if (extent_lo != ~0ull &&
        ((extent_lo != rootw->start) || (cur - 1 != rootw->end))) {
        /*
         * Keep a little headroom past the packed extent, inside the
         * old pool: a later per-device chain repair may need a small
         * gap here, and headroom inside our own pool cannot collide
         * with any window outside it.
         */
        u64 tend = cur - 1 + min((u64)SZ_64M, hi - (cur - 1));

        ret = nv_rebar_set_win(root, ridx, extent_lo, tend,
                               rootw->parent ? rootw->parent :
                               &iomem_resource, pref);
        if (ret != 0)
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s root tighten failed (%d)\n",
                pci_name(root), ret);
    }

    msleep(500);
    nv_rebar_rebuild_subtree(bus, root, plan, nplan);
    msleep(500);
    return 0;
}

static int nv_rebar_repair_one(struct pci_dev *gpu, struct nv_rebar_ep *ep)
{
    struct pci_dev *leaf = ep->leaf;
    int idx, ret64 = 0;

    if (ep->need64 != 0) {
        idx = nv_rebar_win_idx(leaf, true);
        nv_rebar_claim_window(leaf, idx);
        if ((idx >= 0) &&
            (resource_size(&leaf->resource[idx]) != 0) &&
            nv_rebar_fits(leaf->resource[idx].start,
                          leaf->resource[idx].end,
                          ep->need64, ep->align64))
            ep->need64 = 0;
    }
    if (ep->need32 != 0) {
        idx = nv_rebar_win_idx(leaf, false);
        nv_rebar_claim_window(leaf, idx);
        if ((idx >= 0) &&
            (resource_size(&leaf->resource[idx]) != 0) &&
            nv_rebar_fits(leaf->resource[idx].start,
                          leaf->resource[idx].end,
                          ep->need32, ep->align32))
            ep->need32 = 0;
    }
    if ((ep->need64 == 0) && (ep->need32 == 0))
        return 0;

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: %s needs pref=%llx(align %llx) mem=%llx(align %llx)\n",
        pci_name(gpu), ep->need64, ep->align64, ep->need32, ep->align32);

    /*
     * The sides are independent.  A failing prefetch repair must not
     * skip a memory repair that could rescue an unplaced BAR0
     * (attempt #7: 0c's spurious pref need - its leaf window fitted
     * but the fits check distrusted the orphaned tree link - aborted
     * the pass before the mem side was even attempted).
     */
    if (ep->need64 != 0)
        ret64 = nv_rebar_repair_side(leaf, true, ep->need64, ep->align64);
    /*
     * MEM-SIDE SURGERY IS GLOBALLY FORBIDDEN (#37, arm47c, and boot-4
     * arm48 post-mortems: "repacking mem side under 02:00.0/02:08.0"
     * froze three boxes; the module has never NEEDED a mem repair to
     * succeed).  The kernel sizes mem windows correctly at boot and
     * re-places mem BARs fine in its own re-add repacks; when an
     * L2 race starves a mem window at re-add, the correct answer is
     * to re-stage the subtree with links up, not to rewrite windows.
     * Report the need but never service it; the caller's placement
     * verification sees the unplaced BAR0 and re-stages or demotes.
     */
    if (ep->need32 != 0)
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s mem-side need %llx(align %llx) NOT serviced: mem surgery forbidden - caller must re-stage or demote.\n",
            pci_name(gpu), ep->need32, ep->align32);
    return ret64;
}

//
// Remove all functions of an endpoint slot and re-scan its (still
// present) parent bus so the kernel allocator re-places the BARs inside
// the repaired windows.  Caller must hold pci_lock_rescan_remove().
//
static void nv_rebar_replace_endpoint(struct pci_dev *gpu)
{
    struct pci_bus *bus = gpu->bus;
    struct pci_dev *up = (bus && bus->self) ? pci_dev_get(bus->self) : NULL;
    unsigned slot = PCI_SLOT(gpu->devfn);
    struct pci_dev *found;
    int fn, round;

    if (bus == NULL)
        return;

    /* ONE link generation per load (boot-17 law): this function
     * SBRs the endpoint's slot parent - the second such generation
     * on a slot has poisoned the bind in every case observed. */
    if (nv_rebar_churn_used(pci_domain_nr(bus), bus->number,
                            gpu->devfn)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s re-stage REFUSED - its single link generation is already spent this load (link-death law).\n",
            pci_name(gpu));
        return;
    }
    nv_rebar_churn_spend(pci_domain_nr(bus), bus->number, gpu->devfn);

    /* The device must be free to re-claim its own BAR on the rescan:
     * a lingering pin would make the kernel re-add it UNSET. */
    nv_rebar_unpin_bar1(gpu);

    for (fn = 0; fn <= 7; fn++) {
        struct pci_dev *d = pci_get_slot(bus, PCI_DEVFN(slot, fn));

        if (d == NULL)
            continue;
        pci_stop_and_remove_bus_device(d);
        pci_dev_put(d);
    }
    msleep(500);

    /* Slot-reset law (see nv_rebar_reset_slot_bridges): an endpoint
     * re-added onto a bridge that never dropped keeps dirty GPU
     * state and poisons its next bind (MMUTest 0xabcdabdd).  This is
     * the OTHER no-reset re-add site - the generic re-stage used by
     * repair and revert - so the slot parent gets the same SBR the
     * repack path got. */
    if (up != NULL) {
        u16 bc = 0;

        pci_read_config_word(up, PCI_BRIDGE_CONTROL, &bc);
        pci_write_config_word(up, PCI_BRIDGE_CONTROL, bc | 0x0040);
        msleep(250);
        pci_write_config_word(up, PCI_BRIDGE_CONTROL, bc);
        msleep(1500);
        pci_dev_put(up);
    }

    /*
     * Rescan UNTIL PRESENT: boot-13 lost 05:00.0 for the rest of the
     * boot over a single pci_rescan_bus run ~2 s after the slot SBR,
     * before this fabric's downstream port had retrained (a later
     * presence round never covered it because the row was counted
     * verified).  Rescan is idempotent; poll by BDF.
     */
    for (round = 0; round < 8; round++) {
        pci_rescan_bus(bus);
        msleep(1500);
        found = pci_get_domain_bus_and_slot(pci_domain_nr(bus),
                                            bus->number, gpu->devfn);
        if (found != NULL) {
            pci_dev_put(found);
            break;
        }
        msleep(2000);
    }
    if (round == 8)
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: re-stage of %s: still absent after %d rescan rounds.\n",
            pci_name(gpu), round);
    else
        msleep(500);
}

// ReBAR ctrl entry offset for BAR1, or -1.
static int nv_rebar_find_bar1_ctrl(struct pci_dev *dev)
{
    int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
    u32 cap, ctrl;
    int i, entries;

    if (pos == 0)
        return -1;

    pci_read_config_dword(dev, pos + PCI_REBAR_CTRL, &cap);
    entries = (cap >> 8) & 0x1f;

    for (i = 0; i < entries; i++) {
        int off = pos + PCI_REBAR_CTRL + 8 * i;

        pci_read_config_dword(dev, off, &ctrl);
        if ((ctrl & 0x7) == NV_GPU_BAR1)
            return off;
    }
    return -1;
}

// Size exponent the BAR1 ReBAR ctrl register currently reports, or -1.
static int nv_rebar_current_ctrl_exp(struct pci_dev *dev)
{
    u32 ctrl;
    int off = nv_rebar_find_bar1_ctrl(dev);

    if (off < 0)
        return -1;
    if (pci_read_config_dword(dev, off, &ctrl) != 0)
        return -1;
    return (int)((ctrl >> 8) & 0x3f);
}

/*
 * Is every memory BAR the device actually decodes in config space
 * present in the kernel resource tree?  A rescan can leave a BAR with
 * tree flags==0 after a transient read failure even though the device
 * implements it; RM then fails probe ("BAR0 is 0M @ 0x0") while a
 * tree-only completeness check passes.  Config space is the ground
 * truth for what the device implements.
 */
static bool nv_rebar_all_decoded_bars_placed(struct pci_dev *dev,
                                             const struct nv_rebar_plan *plan)
{
    int i;

    /*
     * What is "implemented" comes from the boot capture, NOT from
     * config or resource records here: a rescan-time scan can read a
     * flaky BAR as all-zero and record it as absent (exactly how 0c
     * ended up "verified" with an unplaced BAR0 and was then rejected
     * by RM).  Anything the device had at boot must be placed now.
     */
    for (i = 0; i < 6; i++) {
        if (plan->bar_sz[i] == 0)
            continue;
        if (!nv_rebar_bar_placed(dev, i))
            return false;
    }
    return true;
}

// Are all the device's memory BARs placed, BAR1 at the planned size?
static bool nv_rebar_geometry_ok(struct pci_dev *dev, int size_exp)
{
    int i;

    for (i = 0; i < PCI_STD_NUM_BARS; i++) {
        if (!(dev->resource[i].flags & IORESOURCE_MEM))
            continue;
        if (!nv_rebar_bar_placed(dev, i))
            return false;
    }
    if (nv_rebar_bar_placed(dev, NV_GPU_BAR1) &&
        (pci_resource_len(dev, NV_GPU_BAR1) ==
         pci_rebar_size_to_bytes(size_exp)))
        return true;
    return false;
}

/*
 * Post-rescan pass: verify every planned device came back live, fully
 * placed, and at the planned BAR1 size.  Unplaced-but-responsive devices
 * get the chain-window repair above followed by endpoint re-placement.
 * A device that fails liveness is declared lost and all further PCI
 * action in this pass stops: such devices need a power cycle, and
 * touching PCI further is what turns one lost GPU into several.
 */
/*
 * BOOT-25 pure-growth pass (knob nv_rebar_pure_grow_mb) for
 * multi-endpoint branches.  The poison taxonomy proved the teardown+SBR storm lethal
 * (boot-13..18, isolated boot-19) and boot-20 proved the cascade must
 * never enter ANY removal wave (kernel nested-MEM sizing bug starves
 * the leaf GPU's BAR0 on every re-add, restore included).  The one
 * growth class never yet executed on this fabric is PREF-side pure
 * config-space writes with no link event at all: no removals, no
 * rescans, no SBRs, no endpoint replacement.  This pass decides it.
 *
 * Endpoints are UNBOUND and the whole row loop runs serialized under
 * pci_lock_rescan_remove(); traffic is zero by construction.  The MEM
 * side (BAR0s, audio, mem windows) is never touched - doctrine law.
 *
 * Choreography, per branch:
 *   Phase 0  demand-pack two target-aligned blocks from the parent
 *            window's free space (find_gap on fresh occupancy).
 *   Phase 1  PARK each endpoint: save COMMAND + raw PREF BAR regs
 *            (BAR1/BAR3/ROM) and their kernel resources; disable
 *            decode; zero regs and resources; release from tree.
 *   Phase 2  clear the chain PREF windows bottom-up, then re-write
 *            them top-down at the new extent via nv_rebar_set_win
 *            (feasibility + kernel-resource sync + HW write per
 *            bridge, one range shared by the whole chain).
 *   Phase 3  PLACE each endpoint: ensure ctrl == target, raw-write
 *            the BAR pairs at the new bases (ROM relocated disabled),
 *            re-attach kernel resources under their new parent
 *            window, restore COMMAND.
 *   Phase 4  read back everything; verify geometry and placement;
 *            pin BAR1.  ANY failure unwinds strictly in reverse,
 *            config-only, to the boot geometry and the row fails
 *            closed - the boot-19 fail-closed discipline unchanged.
 */
struct nv_pg_ep {
    struct pci_dev *gpu;
    int row;                /* owning plan row (boot bar_sz[] capture) */
    u16 cmd;
    u32 bar1_lo, bar1_hi, bar3_lo, bar3_hi, rom;
    int coff;               /* ReBAR ctrl offset, for ctrl restore */
    u32 octrl;
    bool rom_placed;
    resource_size_t r1s, r1e, r1f;
    resource_size_t r3s, r3e, r3f;
    resource_size_t ros, roe, rof;
    u64 nb1, nb3, nrom;
    /*
     * SR-IOV VF BAR cluster (boot-28, the 0d deadlock): the kernel
     * enumerates a PF's VF BARs in the PF's own resource array (the
     * el10 6.12 box carries them at slots 7/9/11 = VF BAR0/2/4), and
     * the coverage rule scans that array - so a window move that only
     * parks BAR1/BAR3/ROM deadlocks forever on the Blackwells' 256M
     * VF BAR2 sitting mid-window (boot-4 post-mortem: every pure-grow
     * attempt on a Blackwell leg refused "would uncover ... 256M
     * pref").  VF BARs must park and travel with their PF.  Legal to
     * touch only while VF Enable is off (gated at membership).
     * Indexed by member, vfn = VF BAR number (0/2/4).
     */
    u8 vfn[3];              /* VF BAR number: record slot 7 + vfn   */
    u16 vfreg[3];           /* absolute config reg offset of VF BAR */
    resource_size_t avs[3], ave[3], avf[3];   /* boot record        */
    u32 avlo[3], avhi[3];   /* saved VF BAR register pair           */
    u64 vfoff[3];           /* block offset, decided at plan time   */
    u64 nvf[3];             /* new base = nb1 + vfoff               */
    int nvf_bar;            /* cluster members                      */
    int st;                 /* 0 orig, 1 parked, 2 placed */
};

/*
 * The kernel's PF resource-array slot for VF BAR n (n = 0/2/4):
 * the SR-IOV extension slots mirror the standard BAR layout, so
 * VF BAR n lives at slot NV_PG_VF_RES_SLOT + n.  Capture verifies
 * each record against its config register and refuses rather than
 * acting on a wrong assumption.
 */
#define NV_PG_VF_RES_SLOT 7

/*
 * Capture the endpoint's relocatable VF BAR cluster, fail-closed.
 * Relocatable = present in the PF resource array, prefetchable, and
 * placed above 4G (a sub-4G VF BAR routes through the memory window,
 * which pure-grow never touches, and must be left alone).  Requires
 * no bound driver and VF Enable clear: with VFs live the BAR registers
 * are untouchable and there is nothing to gain - the row fails closed.
 */
static int nv_pg_vf_capture(struct nv_pg_ep *ep)
{
    struct pci_dev *g = ep->gpu;
    int sriov, vf;

    ep->nvf_bar = 0;
    sriov = pci_find_ext_capability(g, PCI_EXT_CAP_ID_SRIOV);
    if (sriov == 0)
        return 0;           /* no cap (Ada): nothing to park */
    if (g->driver != NULL) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: %s (SR-IOV PF) has a bound driver - refused.\n",
            pci_name(g));
        return -1;
    }
    {
        u32 cv = 0;

        pci_read_config_dword(g, sriov + PCI_SRIOV_CTRL, &cv);
        if (cv & PCI_SRIOV_CTRL_VFE) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s has VFs enabled - refused.\n",
                pci_name(g));
            return -1;
        }
    }
    for (vf = 0; vf < PCI_STD_NUM_BARS; vf += 2) {
        struct resource *r = &g->resource[NV_PG_VF_RES_SLOT + vf];
        u16 reg = (u16)(sriov + PCI_SRIOV_BAR + 4 * vf);
        u32 lo = 0, hi = 0;
        u64 base;

        pci_read_config_dword(g, reg, &lo);
        pci_read_config_dword(g, reg + 4, &hi);
        base = (u64)hi << 32 | (lo & PCI_BASE_ADDRESS_MEM_MASK);
        if (resource_size(r) == 0 || (r->flags & IORESOURCE_UNSET) ||
            !(r->flags & IORESOURCE_PREFETCH) || base < SZ_4G)
            continue;       /* absent, unset, or mem-side: not ours */
        if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) !=
            PCI_BASE_ADDRESS_MEM_TYPE_64) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s VF BAR%d is 32-bit above 4G - refused.\n",
                pci_name(g), vf);
            return -1;
        }
        if (base != (u64)r->start) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s VF BAR%d reg/record mismatch (%llx vs %pa) - refused.\n",
                pci_name(g), vf, base, &r->start);
            return -1;
        }
        if (ep->nvf_bar >= 3) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s has more than three VF BARs - refused.\n",
                pci_name(g));
            return -1;
        }
        ep->vfn[ep->nvf_bar] = (u8)vf;
        ep->vfreg[ep->nvf_bar] = reg;
        ep->nvf_bar++;
    }
    return 0;
}

struct nv_pg_win {
    struct pci_dev *br;
    int idx;
    u64 os, oe;             /* boot range (unwind target)             */
    u64 ns, ne;             /* new range: intermediates span all blocks,
                             * a leaf DSP covers only ITS endpoint's block -
                             * lateral sibling windows alias (refused by
                             * nv_rebar_win_overlaps). */
    struct resource *parent;
    int st;                 /* 0 orig, 1 cleared, 2 set(new) */
};

static void nv_pg_park_ep(struct nv_pg_ep *e)
{
    struct pci_dev *g = e->gpu;
    struct resource *r;
    int m;

    pci_cfg_access_lock(g);
    pci_read_config_word(g, PCI_COMMAND, &e->cmd);
    pci_write_config_word(g, PCI_COMMAND,
                          e->cmd & ~(u16)(PCI_COMMAND_MEMORY |
                                          PCI_COMMAND_IO));
    e->coff = nv_rebar_find_bar1_ctrl(g);
    if (e->coff >= 0)
        pci_read_config_dword(g, e->coff, &e->octrl);
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 4, &e->bar1_lo);
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 8, &e->bar1_hi);
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 12, &e->bar3_lo);
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 16, &e->bar3_hi);
    pci_read_config_dword(g, PCI_ROM_ADDRESS, &e->rom);
    /* GPU BAR0 is 32-bit: BAR1 pair lives at +4/+8, BAR3 pair at
     * +12/+16 (boot-27 readback decode: +8/+12 hits BAR1_HI/BAR3_LO). */
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 4, 0);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 8, 0);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 12, 0);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 16, 0);
    /* a disabled ROM is not ours: it stays in the mem-side cluster */
    if (e->rom_placed)
        pci_write_config_dword(g, PCI_ROM_ADDRESS, 0);
    /* VF BARs travel with their PF: save regs, zero them (VF Enable
     * is off - capture guaranteed it - so the pair is writable). */
    for (m = 0; m < e->nvf_bar; m++) {
        pci_read_config_dword(g, e->vfreg[m], &e->avlo[m]);
        pci_read_config_dword(g, e->vfreg[m] + 4, &e->avhi[m]);
        pci_write_config_dword(g, e->vfreg[m], 0);
        pci_write_config_dword(g, e->vfreg[m] + 4, 0);
    }
    pci_cfg_access_unlock(g);

    r = &g->resource[NV_GPU_BAR1];
    e->r1s = r->start; e->r1e = r->end; e->r1f = r->flags;
    if (r->parent)
        release_resource(r);
    r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;

    r = &g->resource[3];
    e->r3s = r->start; e->r3e = r->end; e->r3f = r->flags;
    if (r->parent)
        release_resource(r);
    r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;

    r = &g->resource[PCI_ROM_RESOURCE];
    e->ros = r->start; e->roe = r->end; e->rof = r->flags;
    /* rom_placed decided at membership (enabled bit + record): do NOT
     * re-derive here, the enabled test must not be lost. */
    if (e->rom_placed) {
        if (r->parent)
            release_resource(r);
        r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
    }
    /* park the VF BAR records too: the coverage rule reads this array
     * and a zeroed record decodes nothing. */
    for (m = 0; m < e->nvf_bar; m++) {
        r = &g->resource[NV_PG_VF_RES_SLOT + e->vfn[m]];
        e->avs[m] = r->start; e->ave[m] = r->end; e->avf[m] = r->flags;
        if (r->parent)
            release_resource(r);
        r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pure-grow: %s parked (BAR1 [%llx-%llx] VF %d cmd %04x).\n",
        pci_name(g), (u64)e->r1s, (u64)e->r1e, e->nvf_bar, e->cmd);
    e->st = 1;
}

static void nv_pg_restore_ep(struct nv_pg_ep *e, struct resource *win)
{
    struct pci_dev *g = e->gpu;
    struct resource *r;
    int m;

    /* ctrl FIRST: the saved BAR regs are sized for the boot ctrl. */
    if (e->coff >= 0) {
        pci_cfg_access_lock(g);
        pci_write_config_dword(g, e->coff, e->octrl);
        pci_cfg_access_unlock(g);
    }
    pci_cfg_access_lock(g);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 4, e->bar1_lo);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 8, e->bar1_hi);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 12, e->bar3_lo);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 16, e->bar3_hi);
    if (e->rom_placed)
        pci_write_config_dword(g, PCI_ROM_ADDRESS, e->rom);
    for (m = 0; m < e->nvf_bar; m++) {
        pci_write_config_dword(g, e->vfreg[m], e->avlo[m]);
        pci_write_config_dword(g, e->vfreg[m] + 4, e->avhi[m]);
    }
    pci_write_config_word(g, PCI_COMMAND, e->cmd);
    pci_cfg_access_unlock(g);

    r = &g->resource[NV_GPU_BAR1];
    r->start = e->r1s; r->end = e->r1e; r->flags = e->r1f;
    if (win && r->start)
        insert_resource(win, r);
    r = &g->resource[3];
    r->start = e->r3s; r->end = e->r3e; r->flags = e->r3f;
    if (win && r->start)
        insert_resource(win, r);
    if (e->rom_placed) {
        r = &g->resource[PCI_ROM_RESOURCE];
        r->start = e->ros; r->end = e->roe; r->flags = e->rof;
        if (win)
            insert_resource(win, r);
    }
    /* VF BAR records home to the (restored) boot window: same
     * boot-address discipline as the BARs above. */
    for (m = 0; m < e->nvf_bar; m++) {
        r = &g->resource[NV_PG_VF_RES_SLOT + e->vfn[m]];
        r->start = e->avs[m]; r->end = e->ave[m]; r->flags = e->avf[m];
        if (win && r->start)
            insert_resource(win, r);
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pure-grow: %s restored to boot geometry (VF %d).\n",
        pci_name(g), e->nvf_bar);
    e->st = 0;
}

static void nv_pg_place_ep(struct nv_pg_ep *e, u64 target,
                           struct resource *win, int size_exp, int *bad)
{
    struct pci_dev *g = e->gpu;
    struct resource *r;
    u32 lo, hi, ctrl;
    int off, m;

    off = nv_rebar_find_bar1_ctrl(g);
    if (off < 0) {
        *bad = 1;
        return;
    }
    pci_read_config_dword(g, off, &ctrl);
    if (((ctrl >> 8) & 0x3f) != (u32)size_exp) {
        pci_cfg_access_lock(g);
        pci_write_config_dword(g, off,
                               (ctrl & ~(u32)0x3f00) |
                               ((u32)size_exp << 8));
        pci_cfg_access_unlock(g);
        pci_read_config_dword(g, off, &ctrl);
        if (((ctrl >> 8) & 0x3f) != (u32)size_exp) {
            *bad = 1;
            return;
        }
        msleep(20);     /* resize propagation before BAR programming */
    }

    pci_cfg_access_lock(g);
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 4,
                           (u32)e->nb1 | (e->bar1_lo & 0xfu));
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 8,
                           (u32)(e->nb1 >> 32));
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 12,
                           (u32)e->nb3 | (e->bar3_lo & 0xfu));
    pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 16,
                           (u32)(e->nb3 >> 32));
    if (e->rom_placed)
        pci_write_config_dword(g, PCI_ROM_ADDRESS,
                               (u32)e->nrom | (e->rom & 1u));
    /* VF BARs follow their PF into the block (plan-time offsets). */
    for (m = 0; m < e->nvf_bar; m++) {
        e->nvf[m] = e->nb1 + e->vfoff[m];
        pci_write_config_dword(g, e->vfreg[m], (u32)e->nvf[m]);
        pci_write_config_dword(g, e->vfreg[m] + 4,
                               (u32)(e->nvf[m] >> 32));
    }
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 4, &lo);
    pci_read_config_dword(g, PCI_BASE_ADDRESS_0 + 8, &hi);
    pci_write_config_word(g, PCI_COMMAND, e->cmd);
    pci_cfg_access_unlock(g);

    if (((u64)hi << 32 | (lo & 0xfffffff0u)) != e->nb1) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: %s BAR1 readback %08x:%08x != %llx - refusing.\n",
            pci_name(g), hi, lo, e->nb1);
        *bad = 1;
        return;
    }

    r = &g->resource[NV_GPU_BAR1];
    r->start = (resource_size_t)e->nb1;
    r->end = (resource_size_t)(e->nb1 + target - 1);
    r->flags &= ~IORESOURCE_UNSET;
    if (insert_resource(win, r) != 0) {
        r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
        *bad = 1;
        return;
    }
    if (e->r3s != 0) {
        r = &g->resource[3];
        r->start = (resource_size_t)e->nb3;
        r->end = (resource_size_t)(e->nb3 + (u64)(e->r3e - e->r3s));
        r->flags &= ~IORESOURCE_UNSET;
        if (insert_resource(win, r) != 0) {
            r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
            *bad = 1;
            return;
        }
    }
    if (e->rom_placed) {
        r = &g->resource[PCI_ROM_RESOURCE];
        r->start = (resource_size_t)e->nrom;
        r->end = (resource_size_t)(e->nrom + (u64)(e->roe - e->ros));
        r->flags &= ~(IORESOURCE_UNSET | IORESOURCE_PCI_FIXED);
        if (insert_resource(win, r) != 0) {
            r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
            *bad = 1;
            return;
        }
    }
    for (m = 0; m < e->nvf_bar; m++) {
        u32 vlo = 0, vhi = 0;

        pci_read_config_dword(g, e->vfreg[m], &vlo);
        pci_read_config_dword(g, e->vfreg[m] + 4, &vhi);
        if (((u64)vhi << 32 | (vlo & 0xfffffff0u)) != e->nvf[m]) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s VF BAR%d readback %08x:%08x != %llx - refusing.\n",
                pci_name(g), e->vfn[m], vhi, vlo, e->nvf[m]);
            *bad = 1;
            return;
        }
        r = &g->resource[NV_PG_VF_RES_SLOT + e->vfn[m]];
        r->start = (resource_size_t)e->nvf[m];
        r->end = (resource_size_t)(e->nvf[m] +
                                   (u64)(e->ave[m] - e->avs[m]));
        r->flags &= ~IORESOURCE_UNSET;
        if (insert_resource(win, r) != 0) {
            r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
            *bad = 1;
            return;
        }
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pure-grow: %s placed BAR1 [%llx-%llx] BAR3 [%llx-%llx] VF %d.\n",
        pci_name(g), e->nb1, e->nb1 + target - 1, e->nb3,
        e->nb3 + (u64)(e->r3e - e->r3s), e->nvf_bar);
    e->st = 2;
}

/* Config-only total unwind, strict reverse order. */
static void nv_pg_unwind(struct nv_pg_ep *eps, int nq,
                         struct nv_pg_win *ws, int nw, u64 target)
{
    int j, k, m;

    for (k = nq - 1; k >= 0; k--) {
        if (eps[k].st == 2) {
            struct pci_dev *g = eps[k].gpu;

            pci_cfg_access_lock(g);
            pci_write_config_word(g, PCI_COMMAND,
                                  eps[k].cmd & ~(u16)(PCI_COMMAND_MEMORY |
                                                      PCI_COMMAND_IO));
            pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 4, 0);
            pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 8, 0);
            pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 12, 0);
            pci_write_config_dword(g, PCI_BASE_ADDRESS_0 + 16, 0);
            pci_write_config_dword(g, PCI_ROM_ADDRESS, 0);
            for (m = 0; m < eps[k].nvf_bar; m++) {
                pci_write_config_dword(g, eps[k].vfreg[m], 0);
                pci_write_config_dword(g, eps[k].vfreg[m] + 4, 0);
            }
            pci_cfg_access_unlock(g);
            {
                struct resource *r = &g->resource[NV_GPU_BAR1];

                if (r->parent)
                    release_resource(r);
                r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
                r = &g->resource[3];
                if (r->parent)
                    release_resource(r);
                r->start = 0; r->end = 0; r->flags |= IORESOURCE_UNSET;
                if (eps[k].rom_placed) {
                    r = &g->resource[PCI_ROM_RESOURCE];
                    if (r->parent)
                        release_resource(r);
                    r->start = 0; r->end = 0;
                    r->flags |= IORESOURCE_UNSET;
                }
                for (m = 0; m < eps[k].nvf_bar; m++) {
                    r = &g->resource[NV_PG_VF_RES_SLOT +
                                     eps[k].vfn[m]];
                    if (r->parent)
                        release_resource(r);
                    r->start = 0; r->end = 0;
                    r->flags |= IORESOURCE_UNSET;
                }
            }
            eps[k].st = 1;
        }
    }
    /* Windows bottom-up: an intermediate may only retreat once its
     * children are already back inside the boot range (coverage rule
     * refuses a shrink that would uncover a child; endpoints are
     * already zeroed above, so the raw fallback there is tree repair
     * only, never a live-decode hazard). */
    for (j = nw - 1; j >= 0; j--) {
        if (ws[j].st != 2)
            continue;
        if (nv_rebar_set_win(ws[j].br, ws[j].idx, ws[j].os, ws[j].oe,
                             ws[j].parent, true) != 0) {
            struct resource *r = &ws[j].br->resource[ws[j].idx];

            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: UNWIND set_win(%s) refused - raw window write.\n",
                pci_name(ws[j].br));
            if (r->parent)
                release_resource(r);
            r->start = (resource_size_t)ws[j].os;
            r->end = (resource_size_t)ws[j].oe;
            r->flags = IORESOURCE_MEM | IORESOURCE_PREFETCH |
                       IORESOURCE_WINDOW;
            insert_resource(ws[j].parent ? ws[j].parent : &iomem_resource,
                            r);
            nv_rebar_wr_win_hw(ws[j].br, ws[j].os, ws[j].oe, true);
        }
        ws[j].st = 0;
    }
    for (k = 0; k < nq; k++) {
        struct pci_dev *imbr;
        struct resource *win = NULL;

        if (eps[k].st != 1)
            continue;
        imbr = eps[k].gpu->bus->self;
        if (imbr != NULL) {
            int idx = nv_rebar_win_idx(imbr, true);

            if (idx >= 0)
                win = &imbr->resource[idx];
        }
        nv_pg_restore_ep(&eps[k], win);
    }
    (void)target;
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pure-grow: UNWOUND to boot geometry (config-only); rows fail closed.\n");
}

/*
 * BOOT-29 (M11-b2, the fabric-escalation law): boot-29 proved both
 * halves.  Removal count hit ZERO and the config-only routes took
 * every branch - then pure-grow starved because THIS boot's BIOS
 * had cached last boot's fail-closed 64M ctrl reverts in NVRAM and
 * enumerated the whole fabric at 64M geometry: the RP/USP prefetch
 * windows came up 92M wide, the pass's own rescan rewrote the
 * planner's takeover back to that BIOS truth, and grow_pure -
 * correctly forbidden to touch windows above its branch DSP - found
 * "no 17G block free under [92M]" and failed four rows closed.
 * grow_pure's DSP-parent window is where the branch must live, so
 * when it is too small there is exactly one lawful remedy: EXTEND
 * the shared ancestor windows (USP, root port) - never move or
 * shrink them.  That is safe here by construction: every endpoint
 * on the fabric is unbound at module-init time, the growth direction
 * keeps every descendant window and placed BAR covered at every
 * intermediate register write, the precedent is boot-25's proven
 * root-port growth, and nv_rebar_win_feasible independently enforces
 * the coverage rule + lateral aliasing law on every write.  The new
 * envelope per ancestor is the current window widened to the nearest
 * foreign occupancy on each side inside the host aperture (foreign =
 * the occupancy list minus our excluded chain; windows nested under
 * the bridge are contained and constrain nothing).  If any ancestor
 * cannot extend lawfully, refuse: rows fail closed exactly as
 * before, the escalation can only ever ADD room.
 */
static int nv_rebar_fabric_extend(struct pci_dev *dsp, u64 need)
{
    struct pci_dev *anc[NV_REBAR_MAX_CHAIN];
    struct pci_dev *br;
    struct resource *parent = NULL;
    int n = 0, i, j;

    for (br = dsp->bus->self; br != NULL; br = br->bus->self) {
        if (n >= NV_REBAR_MAX_CHAIN)
            return -1;
        anc[n++] = br;
        if (br->bus->parent == NULL)
            break;
    }
    /* walk top-down: a child window may only widen inside its
     * parent's ALREADY widened window */
    for (i = n - 1; i >= 0; i--) {
        struct resource *hap, *w;
        u64 cs, ce, lo_lim, hi_lim, ns, ne;
        int idx;

        br = anc[i];
        idx = nv_rebar_win_idx(br, true);
        if (idx < 0)
            return -1;
        w = &br->resource[idx];
        if (resource_size(w) >= need) {   /* already roomy: chain through */
            parent = w;
            continue;
        }
        if ((w->flags & IORESOURCE_UNSET) || resource_size(w) == 0)
            return -1;        /* no honest record to widen */
        hap = nv_rebar_host_aperture(br, true, w);
        if (hap == NULL)
            return -1;
        cs = (u64)w->start;
        ce = (u64)w->end;
        lo_lim = (u64)hap->start;
        hi_lim = (u64)hap->end;
        if (cs >= SZ_4G && lo_lim < SZ_4G)
            lo_lim = SZ_4G;   /* never drag 64-bit space down */
        for (j = 0; j < g_nv_rebar_nocc; j++) {
            u64 os = g_nv_rebar_occs[j].s;
            u64 oe = g_nv_rebar_occs[j].e;

            if (oe < cs) {
                if (oe + 1 > lo_lim)
                    lo_lim = oe + 1;
            } else if (os > ce) {
                if (os - 1 < hi_lim)
                    hi_lim = os - 1;
            } else if (os >= cs && oe > ce) {
                if (os - 1 < hi_lim)
                    hi_lim = os - 1;
            } else if (oe <= ce && os < cs) {
                if (oe + 1 > lo_lim)
                    lo_lim = oe + 1;
            }
            /* fully contained: already covered, constrains nothing */
        }
        ns = ALIGN(lo_lim, (u64)SZ_1M);
        ne = hi_lim & ~((u64)SZ_1M - 1);
        if (parent != NULL) {
            if ((u64)parent->start > ns)
                ns = (u64)parent->start;
            if ((u64)parent->end < ne)
                ne = (u64)parent->end;
        }
        if (ns > cs || ne < ce || ne - ns + 1 < need)
            return -1;        /* cannot cover, or gains nothing */
        if (nv_rebar_set_win(br, idx, ns, ne,
                             parent == NULL ? hap : parent, true) != 0)
            return -1;
        /* set_win updated the resource record; re-derive w's new
         * range (pwin in the caller points at exactly these records) */
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: fabric escalation: %s pref window extended [%llx-%llx] -> [%llx-%llx] (extension-only, descendants stay covered, need %llx).\n",
            pci_name(br), cs, ce, ns, ne, need);
        parent = w;
    }
    return 0;
}

static int nv_rebar_grow_pure(struct nv_rebar_plan *plan, int nplan,
                              int i, struct pci_dev **fresh)
{
    struct nv_pg_ep eps[NV_REBAR_MAX_CHAIN];
    struct nv_pg_win ws[NV_REBAR_MAX_CHAIN];
    struct pci_dev *dsp, *anc, *g;
    int nq = 0, nw = 0, j, k, m, rc = -1, bad = 0, dom;
    u64 target, fp, span, b0, wbase, wend;
    struct resource *pwin;
    int pidx;

    memset(eps, 0, sizeof(eps));
    memset(ws, 0, sizeof(ws));

    dsp = pci_get_domain_bus_and_slot(plan[i].domain, plan[i].dsp_bus,
                                      plan[i].dsp_devfn);
    if (dsp == NULL || !plan[i].dsp_valid || plan[i].size_exp < 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: branch identity missing for %s - refused.\n",
            pci_name(plan[i].dev));
        return -1;
    }
    target = pci_rebar_size_to_bytes(plan[i].size_exp);

    /* branch membership: every pure-grow plan under this dsp */
    for (k = 0; k < nplan; k++) {
        if (!plan[k].pure_grow || plan[k].pg_done)
            continue;
        if (!plan[k].dsp_valid || plan[k].dsp_bus != plan[i].dsp_bus ||
            plan[k].dsp_devfn != plan[i].dsp_devfn)
            continue;
        if (pci_rebar_size_to_bytes(plan[k].size_exp) != target) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s targets a different size than the branch - refused.\n",
                pci_name(plan[k].dev));
            pci_dev_put(dsp);
            return -1;
        }
        /* Only the verify loop's own references: a fresh pci_get here
         * would leak (the loop owns fresh[]) or race (a device the
         * loop could not find is not ours to touch). */
        g = fresh[k];
        if (g == NULL || !nv_rebar_config_alive(g)) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: branch member %s not alive - refused.\n",
                pci_name(plan[k].dev));
            pci_dev_put(dsp);
            return -1;
        }
        nv_rebar_wake(g);
        eps[nq].gpu = g;
        eps[nq].row = k;
        if (nv_pg_vf_capture(&eps[nq]) != 0) {
            pci_dev_put(dsp);
            return -1;
        }
        /* Aux footprint must be known BEFORE layout: park has not run
         * yet, read the same resource records it will save.  ROM only
         * counts when ENABLED in the register: a disabled 32-bit ROM
         * (this box: 0c @7c080000, 0d @7a080000) lives in the MEM-side
         * cluster we never touch, and a ROM BAR cannot reach a block
         * above 4G at all - leave such records exactly where they are. */
        {
            struct resource *r = &g->resource[3];
            u32 rv = 0;

            eps[nq].r3s = r->start;
            eps[nq].r3e = r->end;
            r = &g->resource[PCI_ROM_RESOURCE];
            eps[nq].ros = r->start;
            eps[nq].roe = r->end;
            pci_read_config_dword(g, PCI_ROM_ADDRESS, &rv);
            eps[nq].rom_placed = (rv & 1) && (r->start != 0) &&
                                 !(r->flags & IORESOURCE_UNSET);
        }
        if (++nq >= NV_REBAR_MAX_CHAIN) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: too many branch members - refused.\n");
            pci_dev_put(dsp);
            return -1;
        }
    }
    /*
     * BOOT-28 (M11-b law 2b): the original refusal demanded two
     * planned endpoints per branch ("a lone endpoint is what the
     * staged path is for") - that is precisely what routed every
     * single-GPU leg to the removal storm.  The layout math here is
     * nq-generic (span = (nq-1)*stride + block) and the chain-
     * exclusion law protects siblings regardless of nq, so a lone
     * endpoint is legal; only an empty branch is not.
     */
    if (nq < 1) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: no plan members on this branch - refused.\n");
        pci_dev_put(dsp);
        return -1;
    }
    msleep(20);

    /* bridge chain, top-down: every ancestor window from head-child to
     * the leaf DSPs feeding the endpoints */
    for (k = 0; k < nq; k++) {
        for (anc = eps[k].gpu->bus->self; anc != NULL;
             anc = anc->bus->self) {
            bool seen = false;

            for (m = 0; m < nw; m++) {
                if (ws[m].br == anc)
                    seen = true;
            }
            if (!seen && nw < NV_REBAR_MAX_CHAIN)
                ws[nw++].br = anc;
            if (anc == dsp)
                break;
        }
    }
    /* sort top-down by the bus the bridge sits on */
    for (j = 1; j < nw; j++) {
        for (m = j; m > 0 &&
             ws[m - 1].br->bus->number > ws[m].br->bus->number; m--) {
            struct nv_pg_win t = ws[m - 1];

            ws[m - 1] = ws[m];
            ws[m] = t;
        }
    }
    for (j = 0; j < nw; j++) {
        ws[j].idx = nv_rebar_win_idx(ws[j].br, true);
        if (ws[j].idx < 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s has no pref window - refused.\n",
                pci_name(ws[j].br));
            pci_dev_put(dsp);
            return -1;
        }
        ws[j].os = ws[j].br->resource[ws[j].idx].start;
        ws[j].oe = ws[j].br->resource[ws[j].idx].end;
        ws[j].parent = ws[j].br->resource[ws[j].idx].parent;
    }
    if (dsp->bus->self == NULL) {
        pci_dev_put(dsp);
        return -1;
    }
    pidx = nv_rebar_win_idx(dsp->bus->self, true);
    if (pidx < 0) {
        pci_dev_put(dsp);
        return -1;
    }
    pwin = &dsp->bus->self->resource[pidx];

    /* layout: target-aligned blocks, aux (BAR3+ROM+slack) after each */
    /*
     * Aux footprint (boot-28, VF-aware): BAR3 + ROM + each endpoint's
     * VF BAR cluster.  Block layout is [BAR1: target][BAR3][ROM slot],
     * then the VF cluster at size-aligned offsets - the cluster MUST
     * start beyond the target aperture (first cut counted offsets from
     * the block start and parked the Blackwell VF BAR2 inside the PF's
     * own BAR1 span: inert while VFs are disabled, but a lie that
     * would decode-conflict the moment anyone enabled SR-IOV).
     * nb1 is always target-aligned (gap base and stride both are) and
     * every cluster member is a power of two at most target, so these
     * plan-time block offsets are exactly aligned in hardware.  fp
     * grows to the next power of two that holds the worst endpoint's
     * aux past the aperture.
     */
    fp = SZ_64M;
    for (k = 0; k < nq; k++) {
        u64 cur = target;
        int mm;

        if (eps[k].r3s != 0)
            cur += (u64)(eps[k].r3e - eps[k].r3s) + 1;
        if (eps[k].rom_placed && cur < target + SZ_64M)
            cur = target + SZ_64M;   /* the nrom = nb3 + SZ_32M slot */
        for (mm = 0; mm < eps[k].nvf_bar; mm++) {
            struct resource *vr =
                &eps[k].gpu->resource[NV_PG_VF_RES_SLOT +
                                      eps[k].vfn[mm]];
            u64 vs = (u64)(vr->end - vr->start) + 1;

            if (vs > target) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pure-grow: %s VF BAR%d (%llx) exceeds target %llx - refused.\n",
                    pci_name(eps[k].gpu), eps[k].vfn[mm], vs, target);
                pci_dev_put(dsp);
                return -1;
            }
            cur = ALIGN(cur, vs);
            eps[k].vfoff[mm] = cur;
            cur += vs;
        }
        cur -= target;
        if (cur > fp) {
            fp = roundup_pow_of_two(cur);
            if (fp > SZ_2G) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pure-grow: %s aux footprint %llx too large - refused.\n",
                    pci_name(eps[k].gpu), cur);
                pci_dev_put(dsp);
                return -1;
            }
        }
    }
    span = (u64)(nq - 1) * ALIGN(target + fp, target) + target + fp;
    dom = pci_domain_nr(dsp->bus);
    /* Chain-exclusion law (boot-5, the root-move precedent): the search
     * area IS our parent window's resource, and the wave's demand packer
     * already excludes our chain - so the parent's own window (and the
     * identical window of every ancestor above it) sit in the occupancy
     * list and would cover the entire search space.  Exclude the chain
     * (about to be rewritten wholesale), both endpoints (parked), and
     * every ancestor of the parent.  What MUST remain in occupancy:
     * verified sibling windows and the pins of placed GPUs. */
    g_nv_rebar_nexcl = 0;
    /* parent window owner (01:00.0) and every ancestor above it */
    for (anc = dsp->bus->self; anc != NULL; anc = anc->bus->self) {
        if (g_nv_rebar_nexcl >= NV_REBAR_MAX_CHAIN)
            break;
        g_nv_rebar_occ_excl[g_nv_rebar_nexcl++] = anc;
    }
    /* chain bridges (leaf DSPs up to and including branch DSP) and the
     * parked endpoints */
    for (k = 0; k < nq && g_nv_rebar_nexcl < NV_REBAR_MAX_CHAIN; k++) {
        struct pci_dev *exq[NV_REBAR_MAX_CHAIN];
        int nexq = 0, mm;
        bool dup;

        exq[nexq++] = eps[k].gpu;
        for (anc = eps[k].gpu->bus->self; anc != NULL;
             anc = anc->bus->self) {
            if (nexq >= NV_REBAR_MAX_CHAIN)
                break;
            exq[nexq++] = anc;
            if (anc == dsp)
                break;
        }
        for (mm = 0; mm < nexq; mm++) {
            int pp;

            dup = false;
            for (pp = 0; pp < g_nv_rebar_nexcl; pp++)
                if (g_nv_rebar_occ_excl[pp] == exq[mm])
                    dup = true;
            if (!dup && g_nv_rebar_nexcl < NV_REBAR_MAX_CHAIN)
                g_nv_rebar_occ_excl[g_nv_rebar_nexcl++] = exq[mm];
        }
    }
    nv_rebar_collect_occupied(dom);
    b0 = nv_rebar_find_gap((u64)pwin->start, (u64)pwin->end, span,
                           target);
    if (b0 == 0) {
        /* M11-b2: the branch itself cannot be fed from its parent
         * window - lawfully widen the shared fabric windows above it
         * (extension-only) and search again.  pwin aliases the
         * widened record set_win just committed. */
        if (nv_rebar_fabric_extend(dsp, span) == 0)
            b0 = nv_rebar_find_gap((u64)pwin->start, (u64)pwin->end,
                                   span, target);
    }
    if (b0 == 0) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: pure-grow: no %llx block free under %pR - refused, rows fail closed.\n",
            span, pwin);
        pci_dev_put(dsp);
        return -1;
    }
    wbase = b0;
    wend = b0 + span - 1;
    for (k = 0; k < nq; k++) {
        eps[k].nb1 = b0 + (u64)k * ALIGN(target + fp, target);
        eps[k].nb3 = eps[k].nb1 + target;
        eps[k].nrom = eps[k].nb3 + SZ_32M;
        if (eps[k].rom_placed &&
            eps[k].nrom + (u64)(eps[k].roe - eps[k].ros) > (u64)SZ_4G) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s has an ENABLED ROM that cannot reach above 4G - refused.\n",
                pci_name(eps[k].gpu));
            pci_dev_put(dsp);
            return -1;
        }
    }
    if (wend > (u64)pwin->end) {
        pci_dev_put(dsp);
        return -1;
    }
    /* per-bridge new range: a leaf DSP takes only its own endpoint's
     * block (sibling windows must not overlap laterally); every other
     * bridge in the chain spans all blocks. */
    for (j = 0; j < nw; j++) {
        ws[j].ns = wbase;
        ws[j].ne = wend;
        for (k = 0; k < nq; k++) {
            if (eps[k].gpu->bus->self == ws[j].br) {
                ws[j].ns = eps[k].nb1;
                ws[j].ne = eps[k].nb1 + target + fp - 1;
            }
        }
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: pure-grow: branch %s %d endpoint(s) target %llx, chain pref [%llx-%llx] -> [%llx-%llx] (pure writes, zero link events).\n",
        pci_name(dsp), nq, target, ws[0].os, ws[0].oe, wbase, wend);

    /* phase 1: park */
    for (k = 0; k < nq; k++)
        nv_pg_park_ep(&eps[k]);

    /* phase 2: clear bottom-up, set top-down */
    for (j = nw - 1; j >= 0; j--) {
        nv_rebar_clear_side(ws[j].br, true);
        ws[j].st = 1;
    }
    for (j = 0; j < nw && !bad; j++) {
        struct resource *parent = ws[j].parent;

        for (m = 0; m < j; m++) {
            if (ws[m].br == ws[j].br->bus->self)
                parent = &ws[m].br->resource[ws[m].idx];
        }
        if (nv_rebar_set_win(ws[j].br, ws[j].idx, ws[j].ns, ws[j].ne,
                             parent, true) != 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: pure-grow: %s window move refused.\n",
                pci_name(ws[j].br));
            bad = 1;
        } else {
            ws[j].st = 2;
        }
    }

    /* phase 3: place endpoints */
    for (k = 0; k < nq && !bad; k++) {
        struct pci_dev *imbr = eps[k].gpu->bus->self;
        struct resource *win = NULL;
        int idx = imbr ? nv_rebar_win_idx(imbr, true) : -1;

        if (idx >= 0)
            win = &imbr->resource[idx];
        if (win == NULL) {
            bad = 1;
            break;
        }
        nv_pg_place_ep(&eps[k], target, win, plan[i].size_exp, &bad);
    }

    /* phase 4: verify every endpoint against its own plan row's boot
     * footprint (bar_sz[]), and the chain at the new ranges. */
    if (!bad) {
        for (k = 0; k < nq; k++) {
            if (!nv_rebar_geometry_ok(eps[k].gpu,
                                      plan[eps[k].row].size_exp) ||
                !nv_rebar_all_decoded_bars_placed(eps[k].gpu,
                                                  &plan[eps[k].row])) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: pure-grow: %s geometry/placement verify FAILED.\n",
                    pci_name(eps[k].gpu));
                bad = 1;
                break;
            }
        }
    }

    if (bad) {
        nv_pg_unwind(eps, nq, ws, nw, target);
        goto out;
    }

    for (k = 0; k < nq; k++) {
        plan[eps[k].row].pg_done = true;
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s pure-growth BAR1 %lldM verified.\n",
            pci_name(eps[k].gpu),
            (u64)pci_resource_len(eps[k].gpu, NV_GPU_BAR1) >> 20);
        nv_rebar_pin_bar1(eps[k].gpu);
    }
    rc = 0;

out:
    pci_dev_put(dsp);
    return rc;
}

static bool nv_rebar_verify_and_repair(struct nv_rebar_plan *plan, int nplan,
                                       unsigned int domain)
{
    struct pci_dev *fresh[NV_MAX_REBAR_PLAN];
    bool needs_repair[NV_MAX_REBAR_PLAN];
    bool lost = false;
    bool all_ok = true;
    int i, nrepair = 0;

    memset(fresh, 0, sizeof(fresh));
    memset(needs_repair, 0, sizeof(needs_repair));

    for (i = 0; i < nplan; i++) {
        fresh[i] = pci_get_domain_bus_and_slot(plan[i].domain, plan[i].bus,
                                               plan[i].devfn);
        if (fresh[i] == NULL) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %04x:%02x:%02x.%x did not return from the "
                "rescan!\n", plan[i].domain, plan[i].bus,
                PCI_SLOT(plan[i].devfn), PCI_FUNC(plan[i].devfn));
            continue;
        }

        /*
         * Staged removal of an ancestor puts every unbound GPU under
         * it into D3hot in the kernel's stop path: config space then
         * reads normally (unbound devices answer even in D3hot) but
         * MMIO through their BARs returns ~0u - attempt #16 misread
         * that as dead silicon and RM's probe ENODEV'd the whole
         * module over it.  Drive D0 before any aliveness test.
         */
        nv_rebar_wake(fresh[i]);
        msleep(20);

        if (!nv_rebar_config_alive(fresh[i]) ||
            !nv_rebar_mmio_alive(fresh[i])) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s is NOT RESPONDING after the rescan - "
                "declared lost; it needs a power cycle. Stopping all BAR "
                "repair; remaining devices keep whatever geometry the "
                "rescan delivered.\n", pci_name(fresh[i]));
            lost = true;
            break;
        }

        if (nv_rebar_geometry_ok(fresh[i], plan[i].size_exp) &&
            nv_rebar_all_decoded_bars_placed(fresh[i], &plan[i])) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s BAR1 %lldM verified.\n", pci_name(fresh[i]),
                (u64)pci_resource_len(fresh[i], NV_GPU_BAR1) >> 20);
            nv_rebar_pin_bar1(fresh[i]);
            continue;
        }

        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s incomplete after rescan (BAR1 %lldM of %lldM "
            "planned) - repairing bridge chain.\n", pci_name(fresh[i]),
            (u64)pci_resource_len(fresh[i], NV_GPU_BAR1) >> 20,
            pci_rebar_size_to_bytes(plan[i].size_exp) >> 20);
        needs_repair[i] = true;
        nrepair++;
    }

    if (lost) {
        all_ok = false;
        goto out;
    }

    if (nrepair > 0) {
        pci_lock_rescan_remove();

        /*
         * BOOT-30 (bin-packing law): branch growth attempts run
         * BIGGEST-DEMAND-FIRST.  Boot-30 did the arithmetic against
         * us: a two-GPU 16G branch needs a 49G span (the stride is
         * a target-multiple, so ANY aux past the block doubles the
         * stride), and the escalated 128G fabric window held no
         * 16G-aligned 49G gap left once the two single-GPU rows had
         * taken their slots in plan order - the pair starved 4G
         * short of the envelope's foreign-occupancy cap.  Placing
         * the hardest geometry first is the deterministic packing
         * law; a refusal unwinds config-only and cannot disturb a
         * later attempt.  Whatever this pass leaves undone falls to
         * the main loop below, which skips pg_done branches and
         * never re-attempts a pg_tried row: exactly one attempt per
         * branch either way.
         */
        {
            int guard = 0;

            while (guard++ < nplan) {
                int best = -1;
                int j2;
                u64 best_key = 0;

                for (i = 0; i < nplan; i++) {
                    u64 t, key;
                    int nq = 0;

                    if (!needs_repair[i] || !plan[i].deferred ||
                        !plan[i].pure_grow || plan[i].pg_done ||
                        plan[i].pg_tried || !plan[i].dsp_valid)
                        continue;
                    for (j2 = 0; j2 < nplan; j2++)
                        if (plan[j2].pure_grow && !plan[j2].pg_done &&
                            plan[j2].dsp_valid &&
                            plan[j2].dsp_bus == plan[i].dsp_bus &&
                            plan[j2].dsp_devfn == plan[i].dsp_devfn)
                            nq++;
                    /* upper-bound span with aux of SZ_2G: the aux of
                     * a branch is always < target, so this key orders
                     * any two branches that exist on this fabric */
                    t = pci_rebar_size_to_bytes(plan[i].size_exp);
                    key = (u64)(nq - 1) * ALIGN(t + SZ_2G, t) +
                          t + SZ_2G;
                    if (best < 0 || key > best_key) {
                        best = i;
                        best_key = key;
                    }
                }
                if (best < 0)
                    break;
                /* one attempt per BRANCH: refusal is deterministic
                 * geometry, the sibling row would repeat it exactly */
                for (j2 = 0; j2 < nplan; j2++)
                    if (plan[j2].pure_grow && plan[j2].dsp_valid &&
                        plan[j2].dsp_bus == plan[best].dsp_bus &&
                        plan[j2].dsp_devfn == plan[best].dsp_devfn)
                        plan[j2].pg_tried = true;
                if (nv_rebar_grow_pure(plan, nplan, best, fresh) != 0 &&
                    fresh[best] != NULL)
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s pure growth refused at attempt head (span-first order): its branch fails closed.\n",
                        pci_name(fresh[best]));
            }
        }

        for (i = 0; i < nplan; i++) {
            struct nv_rebar_ep ep;
            u64 want;

            if (!needs_repair[i])
                continue;

            /*
             * Re-collect every iteration: the previous iteration's
             * windows and freshly placed endpoint BARs are not in an
             * older snapshot, and sizing against a stale occupied set
             * can hand out a range the previous repair already claims.
             */
            nv_rebar_collect_occupied(domain);

            /*
             * Deferred rows may sit directly under a cascade another
             * row's repack just SBR'd (the branch repack takes both
             * GPUs and resets both slots).  This fabric's config
             * paths return slowly after a reset; waiting for them
             * here prevents the "BAR regs never settled"
             * misclassification that skipped 0d's repair on boot-12
             * seven seconds after its own reset.
             */
            if (plan[i].deferred && fresh[i] != NULL) {
                int t;

                for (t = 0; t < 15 && !nv_rebar_config_alive(fresh[i]); t++)
                    msleep(3000);
            }

            /* A rescan of a not-yet-settled device is what records
             * its BARs as absent; never replace one mid-recovery. */
            if (!nv_rebar_bars_settling(fresh[i])) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: %s BAR regs never settled - cannot "
                    "size its windows; leaving it for final verification "
                    "to fail.\n", pci_name(fresh[i]));
                continue;
            }
            /* Size from the boot capture, swapping the BAR1 term to
             * this device's (possibly reprogrammed) target size. */
            bool repacked = false;
            bool repack_attempted = false;

            ep = plan[i].boot_ep;
            want = pci_rebar_size_to_bytes(plan[i].size_exp);
            if (ep.need64 >= plan[i].boot_bar1_sz)
                ep.need64 -= plan[i].boot_bar1_sz;
            ep.need64 += want;
            ep.align64 = max(ep.align64, want);

            /*
             * Chain repairs cannot escape windows the healthy
             * siblings already took; try a whole-subtree repack of
             * the movable (unbound) region first.  It rescans under
             * the root, so re-lookup our device afterwards.
             */
            {
                struct pci_dev *root;
                bool root_ref = false;

                /* Row whose branch already pure-grew (sibling did the
                 * whole cascade): verified + pinned there. */
                if (plan[i].deferred && plan[i].pg_done)
                    continue;

                /* BOOT-19 pure-wave law: with the repack disabled,
                 * a deferred row keeps its working boot geometry
                 * and fails closed - no mem-gate, no pre-grow, no
                 * teardown, no SBR (poison isolation experiment).
                 * BOOT-25: with the pure-grow knob set, grow the
                 * branch with pref-side config writes ONLY first; a
                 * refusal or a mid-sequence failure unwinds
                 * config-only and the row then fails closed exactly
                 * as the pure-wave law requires. */
                if (plan[i].deferred && !nv_rebar_deferred_repack) {
                    if (plan[i].pure_grow && !plan[i].pg_tried &&
                        nv_rebar_grow_pure(plan, nplan, i, fresh) == 0)
                        continue;
                    if (fresh[i] != NULL)
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %s deferred repack DISABLED (pure-wave law): boot geometry kept, row fails closed WITHOUT teardown.\n",
                            pci_name(fresh[i]));
                    continue;
                }

                /*
                 * DEFERRED rows repack BRANCH-LOCAL (their DSP): a
                 * chain-rooted repack tears down the ALREADY-VERIFIED
                 * GPUs' endpoints too and re-adds everyone over links
                 * that never dropped - the boot-7b/9 bind-poison
                 * (cured per-device by the repack's slot SBRs, but a
                 * verified GPU should never be churned at all).  With
                 * root = the branch DSP the churn is exactly this
                 * pair, the pool is the branch's own window (grown
                 * non-destructively into the chain slack the removal
                 * wave already made), and 02:00/02:04 windows stay
                 * untouched under 05/08's feet.
                 */
                if (plan[i].deferred && plan[i].dsp_valid) {
                    root = pci_get_domain_bus_and_slot(plan[i].domain,
                                                       plan[i].dsp_bus,
                                                       plan[i].dsp_devfn);
                    root_ref = true;
                } else {
                    root = nv_rebar_repack_root(fresh[i]);
                }

                if (plan[i].deferred && fresh[i] != NULL &&
                    nv_rebar_geometry_ok(fresh[i], plan[i].size_exp) &&
                    nv_rebar_all_decoded_bars_placed(fresh[i], &plan[i])) {
                    /* The SIBLING deferred row's repack of the same
                     * branch already delivered this device: repacking
                     * the branch a second time would be pure link
                     * roulette. */
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s already fully placed by the branch repack - row done.\n",
                        pci_name(fresh[i]));
                    if (root_ref)
                        pci_dev_put(root);
                    root_ref = false;
                    root = NULL;
                    nv_rebar_pin_bar1(fresh[i]);
                }
                if (root != NULL && plan[i].deferred && ep.need32 != 0) {
                    /*
                     * MEM-SIDE GATE (boot-12/13/14 law): the mem term
                     * of the boot-footprint model is phantom in every
                     * observed boot - the kernel places these mem BARs
                     * inside the untouched boot windows on every boot.
                     * But a mem repack is globally forbidden, and in
                     * three boots the refusal arrived AFTER the pref
                     * repack had already torn the subtree down: the
                     * presence levers then let the kernel's subtree
                     * re-add stomp verified siblings.  So: mem demand
                     * is dropped when the live mem state is healthy
                     * (normal); when it is NOT healthy the row fails
                     * CLOSED here - no pre-grow, no teardown, the
                     * branch keeps its working boot geometry.
                     */
                    if (!nv_rebar_side_mem_healthy(root)) {
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %s deferred branch mem side live-unhealthy - failing closed WITHOUT teardown: boot geometry kept (boot-14 law).\n",
                            pci_name(fresh[i]));
                        if (root_ref)
                            pci_dev_put(root);
                        continue;
                    } else {
                        ep.need32 = 0;
                        ep.align32 = 0;
                    }
                }
                if ((root != NULL) && ((ep.need64 != 0) || (ep.need32 != 0))) {
                    bool rp = false;

                    /* Deferred branches get their pool from the
                     * deterministic slack pre-grow; the repack then
                     * runs its proven fits_now path and Phase A -
                     * which in boot-11 trampled a sibling window -
                     * never executes. */
                    if (plan[i].deferred && ep.need64 != 0)
                        nv_rebar_grow_branch_slack(root, true);

                    if (ep.need64 != 0) {
                        repack_attempted = true;
                        rp |= (nv_rebar_repack_side(fresh[i], root, true,
                                                    plan, nplan) == 0);
                    }
                    if (ep.need32 != 0)
                        rp |= (nv_rebar_repack_side(fresh[i], root, false,
                                                    plan, nplan) == 0);
                    if (rp) {
                        repacked = true;
                        pci_dev_put(fresh[i]);
                        fresh[i] = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);
                        if (fresh[i] == NULL) {
                            if (root_ref)
                                pci_dev_put(root);
                            continue;
                        }
                        /*
                         * The ep demand is a BOOT-FOOTPRINT MODEL, and
                         * its mem term over-counts (audio BARs, align
                         * slabs): boot-8's 0c/0d "need32 19M" exceeded
                         * their perfectly healthy 17M boot windows, so
                         * the (forbidden) mem repack was asked at all.
                         * The repack's own rescan re-places mem BARs
                         * inside the untouched boot windows - which is
                         * what the kernel does every single boot.  If
                         * placement after the repack is COMPLETE, the
                         * mem demand was phantom: done.  Only a truly
                         * unplaced BAR0 goes on to re-staging below.
                         */
                        if (nv_rebar_geometry_ok(fresh[i], plan[i].size_exp) &&
                            nv_rebar_all_decoded_bars_placed(fresh[i],
                                                             &plan[i])) {
                            nv_printf(NV_DBG_ERRORS,
                                "NVRM: rebar: %s pref repack delivered full placement - mem-side demand was phantom, repair done.\n",
                                pci_name(fresh[i]));
                            if (root_ref)
                                pci_dev_put(root);
                            continue;
                        }
                    }
                }
                if (root_ref)
                    pci_dev_put(root);
            }

            /*
             * A repack ATTEMPT tears the subtree's endpoints off
             * whether or not its rebuild lands. Re-look the device
             * up before touching it further: boot-12 ran repair_one
             * and replace_endpoint against an endpoint its own
             * failed repack had removed - the "prefetch window write
             * did not land" chaos and the stale pci_dev followed.
             * If the repack failed to bring the device back, the
             * presence-recovery tail of the pass is the only thing
             * allowed to touch it.
             */
            if (repack_attempted) {
                struct pci_dev *q = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);

                if (q != fresh[i]) {
                    if (fresh[i] != NULL)
                        pci_dev_put(fresh[i]);
                    fresh[i] = q;
                }
                if (q == NULL) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %04x:%02x:%02x.%x: repack removed it and failed to rebuild - leaving to presence recovery.\n",
                        plan[i].domain, plan[i].bus,
                        PCI_SLOT(plan[i].devfn), PCI_FUNC(plan[i].devfn));
                    continue;
                }
            }

            if (nv_rebar_repair_one(fresh[i], &ep) == 0 && !repacked) {
                nv_rebar_replace_endpoint(fresh[i]);
            }

            pci_dev_put(fresh[i]);
            fresh[i] = pci_get_domain_bus_and_slot(plan[i].domain,
                                                   plan[i].bus,
                                                   plan[i].devfn);
            if (fresh[i] != NULL) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: %s final BAR1 %lldM (target %lldM).\n",
                    pci_name(fresh[i]),
                    (u64)pci_resource_len(fresh[i], NV_GPU_BAR1) >> 20,
                    pci_rebar_size_to_bytes(plan[i].size_exp) >> 20);
            }
        }

        pci_unlock_rescan_remove();
    }

    /*
     * Repairs above rescan-and-remove bridges re-parked the other
     * planned GPUs in D3hot; wake the whole set again before the
     * coherence pass reads their BARs and before any later stage
     * mistakes a parked device for dead.
     */
    for (i = 0; i < nplan; i++) {
        if (fresh[i] != NULL)
            nv_rebar_wake(fresh[i]);
    }
    msleep(20);

    /*
     * ReBAR ctrl coherence: whatever BAR1 size the kernel actually owns
     * must match the device's ctrl exponent.  A mismatch (e.g. ctrl at
     * 256M while the kernel placed 64M) leaves the device decoding a
     * range no window covers, and misleads any later resize; fix it to
     * agree with the kernel's view.  Only for responsive devices.
     */
    for (i = 0; i < nplan; i++) {
        u64 len;
        int exp, off;
        u32 ctrl;

        if (fresh[i] == NULL)
            continue;
        if (!nv_rebar_config_alive(fresh[i]) ||
            !nv_rebar_mmio_alive(fresh[i]))
            continue;

        if (!nv_rebar_bar_placed(fresh[i], NV_GPU_BAR1))
            continue;

        len = pci_resource_len(fresh[i], NV_GPU_BAR1);
        if ((len == 0) || !is_power_of_2(len) || (len < SZ_1M))
            continue;
        exp = pci_rebar_bytes_to_size(len);
        if (exp < 0)
            continue;

        off = nv_rebar_find_bar1_ctrl(fresh[i]);
        if (off < 0)
            continue;

        pci_read_config_dword(fresh[i], off, &ctrl);
        if (((ctrl >> 8) & 0x3f) == exp)
            continue;

        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s: ReBAR ctrl (exp %d) disagrees with placed "
            "BAR1 (%lldM, exp %d); realigning.\n", pci_name(fresh[i]),
            (int)((ctrl >> 8) & 0x3f), len >> 20, exp);
        pci_cfg_access_lock(fresh[i]);
        pci_write_config_dword(fresh[i], off,
                               (ctrl & ~(u32)0x3f00) | ((u32)exp << 8));
        pci_cfg_access_unlock(fresh[i]);

        pci_read_config_dword(fresh[i], off, &ctrl);
        if (((ctrl >> 8) & 0x3f) != exp)
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s: ctrl realign failed\n",
                pci_name(fresh[i]));
    }

    /*
     * Placement settling (boot-9 law): a repack's rescan re-adds the
     * endpoints it tore down, and the kernel is STILL WRITING their
     * BAR registers when this check first runs - boot-9's final truth
     * read "BAR1 placed 0x2000M vs target 0x2000M ... FAIL" on three
     * devices whose sizes were EQUAL (momentarily unset start),
     * dragged a perfect four-at-target pass through the revert path,
     * and handed the driver a mid-flight tree.  Give re-placements the
     * time they take before judging them, re-looking the devices up as
     * the kernel re-creates them.
     */
    {
        int t;

        for (t = 0; t < 24; t++) {
            bool pending = false;

            for (i = 0; i < nplan; i++) {
                struct pci_dev *q;

                if (fresh[i] != NULL &&
                    nv_rebar_geometry_ok(fresh[i], plan[i].size_exp) &&
                    nv_rebar_all_decoded_bars_placed(fresh[i], &plan[i]))
                    continue;
                q = pci_get_domain_bus_and_slot(plan[i].domain, plan[i].bus,
                                                plan[i].devfn);
                if (q != fresh[i]) {
                    if (fresh[i] != NULL)
                        pci_dev_put(fresh[i]);
                    fresh[i] = q;
                }
                if (q == NULL ||
                    !nv_rebar_geometry_ok(q, plan[i].size_exp) ||
                    !nv_rebar_all_decoded_bars_placed(q, &plan[i]))
                    pending = true;
            }
            if (!pending) {
                if (t > 0)
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: placements settled after %d ms.\n",
                        t * 5000);
                break;
            }
            msleep(5000);
        }
    }

    /* Final truth: every planned device must be fully placed at target
     * (config-space BARs included) or the pass is incomplete. */
    for (i = 0; i < nplan; i++) {
        if (fresh[i] == NULL) {
            all_ok = false;
            continue;
        }
        if (!nv_rebar_geometry_ok(fresh[i], plan[i].size_exp)) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s FINAL-CHECK fail: BAR1 placed %lldM vs target %lldM.\n",
                pci_name(fresh[i]),
                (u64)pci_resource_len(fresh[i], NV_GPU_BAR1) >> 20,
                pci_rebar_size_to_bytes(plan[i].size_exp) >> 20);
            all_ok = false;
        } else if (!nv_rebar_all_decoded_bars_placed(fresh[i], &plan[i])) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s FINAL-CHECK fail: a decoded BAR is unplaced (see placement trace).\n",
                pci_name(fresh[i]));
            all_ok = false;
        }
    }

out:
    for (i = 0; i < nplan; i++) {
        if (fresh[i] != NULL)
            pci_dev_put(fresh[i]);
    }
    return all_ok;
}

/*
 * Restore the pre-resize ReBAR ctrl values for every device this pass
 * actually programmed (ctrl_saved records the writes; devices left at
 * their original values need no restore).
 */
/*
 * The staged removal + rescan sequence (v5b latch + root-port
 * re-enumeration), run with whatever sizes the ReBAR ctrls currently
 * carry.  Used for the resize pass and, after a failed attempt whose
 * ctrls have been restored, to return the whole tree to the previous
 * known-good geometry.  Caller must not hold pci_lock_rescan_remove().
 */
/* Plan snapshot for the staged sequence below (whose placement polling
 * reads it): the caller sets it right before invoking; never used after
 * it returns.  (Historical name: it fed the retired audio snatcher,
 * which also needed the plan count.)
 */
static struct nv_rebar_plan *g_nv_rebar_snatch_plan;

/*
 * Tear the GPU subtree down for a staged rescan: every display/audio
 * endpoint under the target chains, then the chain heads themselves
 * (removing a chain head takes its whole subordinate segment with it,
 * which is the point - the kernel must forget every bridge window in
 * the subtree so the rescan re-derives them from live demand).
 * Caller holds pci_lock_rescan_remove().  Idempotent: safe to run
 * again against a freshly re-enumerated tree (warm re-stage).
 */
static void nv_rebar_stage_removals(void)
{
    struct pci_dev *dev = NULL;
    int i;

    for_each_pci_dev(dev) {
        if (!nv_under_rebar_bridges(dev))
            continue;
        if (!nv_is_display_endpoint(dev) && !nv_is_audio_endpoint(dev))
            continue;
        nv_printf(NV_DBG_ERRORS,
            "NVRM: resize: removed endpoint %s\n", pci_name(dev));
        pci_stop_and_remove_bus_device(dev);
    }
    msleep(2000);

    for (i = 0; i < g_nv_rebar_nbridges; i++) {
        struct pci_dev *br;

        if (g_nv_rebar_brid_id[i].parent_bus != 0)
            continue;   /* chain heads only */
        br = pci_get_domain_bus_and_slot(g_nv_rebar_brid_id[i].domain,
                                         g_nv_rebar_brid_id[i].bus,
                                         g_nv_rebar_brid_id[i].devfn);
        if (br == NULL)
            continue;   /* already gone from the tree */
        nv_printf(NV_DBG_ERRORS,
            "NVRM: resize: removed chain head %s\n", pci_name(br));
        pci_stop_and_remove_bus_device(br);
        pci_dev_put(br);
    }
    msleep(1500);
}

static void nv_rebar_staged_rescan(unsigned int domain, int nplan)
{
    int stage, i;

    (void)domain;

    nv_printf(NV_DBG_ERRORS,
        "NVRM: resize: staged removal + rescan of %d target chain(s); "
        "expect a ~15 second pause.\n", nplan);

    pci_lock_rescan_remove();

    nv_rebar_stage_removals();

    /*
     * Rescan ONLY the GPU subtree - the bus the chain heads lived on.
     * The old form rescanned the ROOT bus and additionally dropped the
     * bus-0 root ports first, which let the kernel size root windows
     * from scratch.  Both walk (or re-roll) the WHOLE domain: the
     * reassignment storm poisoned CPU-attached MMIO twice (#23: e1000e
     * kernel BUG with 0xffffffff register reads right after a global
     * rescan; #22: NVMe CSTS=0xffffffff, XFS shutdown), and in #25 the
     * root rescan renumbered bus 0d -> 04 mid-pass, destroyed plan
     * identity, and inflated demand (406M mem into a 133M pool) until
     * a blind revert re-place took all four GPUs off the bus.
     *
     * Root-port windows do not need the kernel: repack/repair write
     * them directly, under occupancy checks against the rest of the
     * system.  Non-NVIDIA devices must not be touched by this pass at
     * all - user directive after #25.
     */
    {
        struct pci_bus *sub = NULL;
        int attempt;

        for (i = 0; i < g_nv_rebar_nbridges; i++)
            if (g_nv_rebar_brid_id[i].parent_bus == 0)
                sub = pci_find_bus(g_nv_rebar_brid_id[i].domain,
                                   g_nv_rebar_brid_id[i].bus);
        if (sub == NULL) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: resize: no subtree bus to rescan - tree left as removed.\n");
        } else {
            /* The chain-head link stays in L2 recovery for a while
             * after the removal: a scan issued ~2 s later finds an
             * empty bus and returns silently (observed: rescans 2 s
             * post-removal found nothing, the same rescan minutes
             * later restored the full tree).  Retry until every
             * planned endpoint is back in the tree; the devices
             * themselves need the re-added bridges to finish their
             * own re-enumeration before BARs read sane.
             *
             * Attempt #28 measured the real recovery time: ten
             * attempts (~45 s) all found the bus empty, yet a
             * manual rescan ~2 min after the removal restored the
             * whole tree at once.  #31 with 45 attempts (~3.5 min)
             * still gave up ~15 s BEFORE the link came back: a
             * manual rescan seconds later restored the tree.
             * Measured 2026-12-26 (boots 16:07-17:56): recovery on
             * this PEX880xx fabric is 8-9.5 MIN - three passes with a
             * 90-attempt (~6.75 min) budget all gave up minutes short;
             * budget 160 attempts (~12 min).
             *
             * #28/#31/#32 then showed the SECOND failure, the one
             * that placement-presence checks used to miss: the
             * first successful rescan lands while the deeper links
             * are still training, so the kernel sizes the new
             * bridge windows from the demand it can SEE at scan
             * time - often zero for the far branch - and the
             * endpoints that appear seconds later find no space:
             * present, responsive, BARs unassigned (#34 console:
             * 02:08.0 re-added with an IO-only window, 0c/0d at
             * BAR0 0M while 64M-aligned demand sat unfed).  The
             * kernel never re-derives windows for bridges that
             * already exist, so tear the subtree down AGAIN - the
             * links are warm now and endpoints reappear within
             * seconds - and rescan once more with full demand
             * visible, the way POST always does.
             */
            for (stage = 0; stage < 3; stage++) {
                bool returned_unplaced = false;
                bool placed_ok = false;

                for (attempt = 1; attempt <= 160; attempt++) {
                    bool all_back = true;
                    bool all_placed = true;

                    pci_rescan_bus(sub);
                    msleep(1500);
                    for (i = 0; i < nplan; i++) {
                        struct pci_dev *p = pci_get_domain_bus_and_slot(
                                            g_nv_rebar_snatch_plan[i].domain,
                                            g_nv_rebar_snatch_plan[i].bus,
                                            g_nv_rebar_snatch_plan[i].devfn);

                        if (p == NULL) {
                            all_back = false;
                            all_placed = false;
                            break;
                        }
                        if (!pci_resource_start(p, NV_GPU_BAR1) ||
                            !pci_resource_start(p, 0))
                            all_placed = false;
                        pci_dev_put(p);
                    }
                    if (all_back && all_placed) {
                        placed_ok = true;
                        break;
                    }
                    if (all_back)
                        returned_unplaced = true;
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: resize: rescan pass %d: %s%s\n",
                        attempt,
                        all_back ? "returned with unassigned BARs"
                                 : "subtree not back yet",
                        attempt < 160 ? " - retrying" : " - giving up");
                    msleep(3000);
                }

                if (placed_ok)
                    break;
                /* Never returned at all: re-removing links that
                 * will not train changes nothing; let the verify
                 * pass declare them lost. */
                if (!returned_unplaced)
                    break;
                if (stage == 2)
                    break;

                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: warm re-stage %d: tearing down again with links up so the rescan sees full demand.\n",
                    stage + 1);
                msleep(2000);
                nv_rebar_stage_removals();
            }
        }
    }
    pci_unlock_rescan_remove();
    msleep(2000);
}

/*
 * Branch-scope grow: automates the manually-proven single-branch
 * procedure (2026-12-26, three clean 128M runs).  The staged
 * chain-head pass is the right scope for multi-GPU re-geometry, but
 * for ONE GPU it removes the chain head and drags every sibling
 * branch through the PEX880xx multi-stage recovery (8-11 min per
 * stage), and #35 proved it also rips unplanned sibling endpoints out
 * with the subtree (nv_under_rebar_bridges matches the whole chain
 * below the head).
 *
 * Here only the planned GPU's parent DSP leaves the tree: its window
 * is released, then the chain ABOVE it is widened in-module by
 * nv_rebar_repair_side - the one mechanism the kernel's allocator
 * respects, because it moves the struct resource tree and the bridge
 * registers together (raw config writes leave the kernel's view
 * stale; see the KERNEL RESOURCE VIEW law).  One rescan of the
 * branch bus (the same path a sysfs rescan of the chain head takes:
 * pci_rescan_bus() ends in pci_assign_unassigned_bridge_resources on
 * the parent, sizing new bridge windows from demand VISIBLE at scan
 * time, POST-style) re-adds the DSP into the now-larger parent range.
 * The chain head, the root port, and every sibling GPU never leave
 * the tree; sibling windows are never relocated (the assign pass
 * touches only unassigned resources).
 */
/*
 * Resolve the grow chain for one planned GPU: the bus-0 root port, the
 * chain head under it, and the branch-root DSP to remove.  This fabric
 * nests a switch inside each root-port branch (GPU <- DSP <- UP <- DSP
 * <- chain head <- root port), so the branch root is NOT the GPU's
 * direct parent: it is the child of the chain head, exactly what the
 * manual procedure removed.  False = not one head-branch under a bus-0
 * root port.
 */
static bool nv_rebar_chain_of(const struct pci_dev *gpu,
                              struct pci_dev **rpp, struct pci_dev **headp,
                              struct pci_dev **dspp)
{
    struct pci_dev *anc[NV_REBAR_MAX_CHAIN];
    struct pci_dev *dev;
    int nanc = 0;

    for (dev = gpu->bus ? gpu->bus->self : NULL; dev != NULL;
         dev = dev->bus->self) {
        if (nanc == NV_REBAR_MAX_CHAIN)
            return false;
        anc[nanc++] = dev;
    }
    if (nanc < 3)
        return false;
    if (anc[nanc - 1]->bus == NULL || anc[nanc - 1]->bus->self != NULL ||
        anc[nanc - 2]->bus == NULL ||
        anc[nanc - 2]->bus->self != anc[nanc - 1] ||
        anc[nanc - 3]->bus == NULL || anc[nanc - 3]->subordinate == NULL ||
        anc[nanc - 3]->bus != anc[nanc - 2]->subordinate)
        return false;
    *rpp = anc[nanc - 1];
    *headp = anc[nanc - 2];
    *dspp = anc[nanc - 3];
    return true;
}

/* Fail-closed tail shared by every branch-grow refusal: hand each
 * device its old ctrl back and demote its plan, or verify_and_repair
 * would chase sizes the chain cannot host (see arm39 post-mortem). */
static void nv_rebar_plans_restore_demote(struct nv_rebar_plan *plan,
                                          int nplan)
{
    int i;

    for (i = 0; i < nplan; i++) {
        if (plan[i].ctrl_saved && plan[i].rebar_off >= 0) {
            pci_cfg_access_lock(plan[i].dev);
            pci_write_config_dword(plan[i].dev, plan[i].rebar_off,
                                   plan[i].old_ctrl);
            pci_cfg_access_unlock(plan[i].dev);
            plan[i].ctrl_saved = false;
        }
        {
            int old_exp = (int)((plan[i].old_ctrl >> 8) & 0x3f);

            if (old_exp >= 0 && pci_rebar_size_to_bytes(old_exp) != 0)
                plan[i].size_exp = old_exp;
        }
        plan[i].need_program = false;
    }
}

/*
 * arm47b post-mortem: the re-add repack also aliased 08's new 8G BAR1
 * ON TOP of 05's placed 8G BAR1 (both assigned 4200000000-43ffffffff,
 * the driver bound to both) - yet pci_resource_start() was non-zero,
 * so the placement check called it placed.  A placed BAR1 must not
 * OVERLAP any BAR of any other display endpoint in the tree.
 */
static bool nv_rebar_aliased_bar1(struct pci_dev *gpu)
{
    u64 s = (u64)pci_resource_start(gpu, NV_GPU_BAR1);
    u64 e = s + (u64)pci_resource_len(gpu, NV_GPU_BAR1);
    struct pci_dev *q = NULL;
    int r;

    if (s == 0)
        return false;       /* unplaced: reported by the size check */

    for_each_pci_dev(q) {
        bool mine, his;

        if (q == gpu || !nv_is_display_endpoint(q))
            continue;
        for (r = 0; r < 6; r++) {
            u64 qs = (u64)pci_resource_start(q, r);
            u64 qe = qs + (u64)pci_resource_len(q, r);

            if (qs != 0 && !(qe <= s || qs >= e)) {
                /*
                 * Resolve, do not churn (boot-13/14 law: the old
                 * "re-place the victim" cleanup killed 05's device
                 * outright and correlates with 08's bind poisoning
                 * every time it ran).  The PINNED side is verified
                 * geometry and survives; the interloper's BAR1 is
                 * de-powered on the spot - a bare config write on an
                 * unbound device, no reset, no bridge touched.  The
                 * interloper's row then fails closed on size.
                 */
                mine = nv_rebar_pin_holds(gpu, s);
                his = nv_rebar_pin_holds(q, qs);
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: %s BAR1 [%llx-%llx) ALIASES %s BAR%d [%llx-%llx) (pinned %d/%d).\n",
                    pci_name(gpu), s, e - 1, pci_name(q), r, qs, qe - 1,
                    mine, his);
                if (mine || !his) {
                    if (r == NV_GPU_BAR1) {
                        nv_rebar_zero_bar1(q, qs, qe - 1);
                    } else {
                        /* not a BAR1-vs-BAR1 pair: cannot resolve
                         * by de-powering an endpoint BAR1 we do not
                         * own here - report and let the row fail. */
                        pci_dev_put(q);
                        return true;
                    }
                    continue;             /* alias gone, keep scanning */
                }
                nv_rebar_zero_bar1(gpu, s, e - 1);
                pci_dev_put(q);
                return true;              /* we were the interloper */
            }
        }
    }
    return false;
}

/*
 * arm48 post-mortem: re-adding the removed DSP lets the kernel's
 * assignment pass repack the chain head's whole subtree, and it gave
 * the new branch windows OVER the siblings' placed BARs (02:08.0
 * assigned [41fc000000-45ffffffff] covering 05's and 08's placed 8G
 * BAR1s, then starved 0b:10.0 "can't assign; no space").  Plain
 * rescans replay the same garbage every time.  When that happens,
 * take the branch's window layout under our own authority: clear the
 * re-added branch's bridge windows (its endpoints are ALL plan
 * members by the guard above, so nothing healthy lives under them),
 * then re-lay them with the proven claim/feasibility-checked repair
 * (which never overlaps a placed resource), and replace the endpoints
 * so their BARs are placed inside the repaired windows.
 * Caller holds pci_lock_rescan_remove().
 */
static void nv_rebar_branch_place(struct nv_rebar_plan *plan, int nplan,
                                  struct pci_dev *head, u64 target)
{
    struct pci_dev *dsp = NULL;
    struct pci_dev *qs[NV_MAX_REBAR_PLAN];
    struct pci_dev *d;
    int nq = 0, i, ret = 0;

    memset(qs, 0, sizeof(qs));
    for (i = 0; i < nplan; i++) {
        struct pci_dev *q = pci_get_domain_bus_and_slot(plan[i].domain,
                                                        plan[i].bus,
                                                        plan[i].devfn);
        struct pci_bus *b;

        if (q == NULL)
            continue;
        for (b = q->bus; b != NULL; b = b->parent) {
            if (b == head->subordinate)
                break;
        }
        if (b == NULL) {        /* not (yet) under the chain: retry */
            pci_dev_put(q);
            continue;
        }
        for (d = q->bus->self; d != NULL && d->bus != head->subordinate;
             d = d->bus->self)
            ;
        if (d == NULL) {
            pci_dev_put(q);
            continue;
        }
        if (dsp == NULL)
            dsp = d;
        if (nq < (int)ARRAY_SIZE(qs))
            qs[nq++] = q;
        else
            pci_dev_put(q);
    }
    if (dsp == NULL || nq < nplan) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-place: branch/GPUs not all present (%d of %d) - plain retries resume.\n",
            nq, nplan);
        for (i = 0; i < nq; i++)
            pci_dev_put(qs[i]);
        return;
    }
    /* Arm47c post-mortem: never touch a branch with bound traffic.
     * The GPU endpoints are pre-bind during the resize pass, but any
     * non-display device that rode in on the cascade (the chipset
     * MMIO-poisoning deaths of #22/#23/#25 all had non-GPU victims)
     * makes this surgery lethal. */
    if (nv_rebar_subtree_bound(dsp)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-place: %s subtree has bound traffic - takeover refused, plain retries resume.\n",
            pci_name(dsp));
        for (i = 0; i < nq; i++)
            pci_dev_put(qs[i]);
        return;
    }

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: branch-place: taking over %s's subtree (%d GPU(s) at %lldM).\n",
        pci_name(dsp), nq, target >> 20);

    /* claim orphaned-but-programmed windows so the clear sees them,
     * then clear every pref window in the branch: top-down layout
     * starts from nothing of ours in the way. */
    nv_rebar_claim_window(dsp, nv_rebar_win_idx(dsp, true));
    nv_rebar_clear_side(dsp, true);
    nv_rebar_clear_bus_side(dsp->subordinate, true, 0);

    for (i = 0; i < nq; i++) {
        struct nv_rebar_ep ep;

        ep = plan[i].boot_ep;
        ep.leaf = qs[i]->bus->self;       /* stale boot leaf is dead */
        if (ep.need64 >= plan[i].boot_bar1_sz)
            ep.need64 -= plan[i].boot_bar1_sz;
        ep.need64 += target;
        ep.align64 = max((u64)SZ_1M, target);
        /* MEM side stays untouched: the 32-bit windows under this
         * chain are healthy (the repacks place them fine) and the
         * mem-side repair is the known hang path (#37 died on
         * "repacking mem side under 02:00.0", arm47c went dark
         * seconds into the takeover's mem repair). */
        ep.need32 = 0;
        ep.align32 = 0;

        nv_rebar_collect_occupied(pci_domain_nr(head->bus));
        if (nv_rebar_repair_one(qs[i], &ep) != 0) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch-place: %s chain repair failed - plain retries resume.\n",
                pci_name(qs[i]));
            ret = -1;
            break;
        }
    }

    if (ret == 0) {
        for (i = 0; i < nq; i++)
            nv_rebar_replace_endpoint(qs[i]);
    }
    for (i = 0; i < nq; i++)
        pci_dev_put(qs[i]);
}

/*
 * Raw-config link readiness for a device just removed from the kernel
 * tree (no pci_dev): walk capability list on bus/devfn directly and
 * report the PCIe Link Status register.  Returns the LnkSta word, or
 * 0 when the config space is unreadable (device still retraining).
 */
static u16 nv_rebar_raw_lnksta(struct pci_bus *bus, unsigned devfn)
{
    u32 ven = 0, lnk = 0;
    u8 cap, pos = 0;
    int hops = 0;

    if (pci_bus_read_config_dword(bus, devfn, PCI_VENDOR_ID, &ven) != 0 ||
        ven == 0xffffffffu)
        return 0;
    if (pci_bus_read_config_byte(bus, devfn, PCI_CAPABILITY_LIST,
                                 &cap) != 0)
        return 0;
    pos = cap & 0xfc;
    while (pos >= 0x40 && hops++ < 48) {
        u8 id = 0, next = 0;

        if (pci_bus_read_config_byte(bus, devfn, pos, &id) != 0 ||
            pci_bus_read_config_byte(bus, devfn, pos + 1, &next) != 0)
            return 0;
        if (id == PCI_CAP_ID_EXP) {
            if (pci_bus_read_config_dword(bus, devfn, pos + 0x12,
                                          &lnk) != 0)
                return 0;
            return (u16)lnk;
        }
        pos = next & 0xfc;
    }
    return 0;
}

/*
 * Wait for every branch link below head to be data-link active and
 * not training, 3 consecutive agreeing samples (2 s apart), capped at
 * `cap_ms`.  Replaces the inherited fixed 150000 ms settle: on this
 * fabric links train in well under a minute and the rescan loop below
 * is the backstop either way, but early boots proved rescans fired
 * mid-retrain misplace BARs, so links must be PROVEN quiet, not
 * assumed quiet by a stopwatch.
 */
static void nv_rebar_wait_branch_links(struct pci_bus *bus,
                                       const unsigned *devfns, int n,
                                       int cap_ms)
{
    int waited = 0, ok = 0, ready = 0;

    while (waited < cap_ms) {
        int i;

        ready = 0;
        for (i = 0; i < n; i++) {
            u16 sta = nv_rebar_raw_lnksta(bus, devfns[i]);

            if (sta && (sta & PCI_EXP_LNKSTA_DLLLA) &&
                !(sta & PCI_EXP_LNKSTA_LT))
                ready++;
        }
        if (ready == n) {
            if (++ok >= 3)
                break;
        } else {
            ok = 0;
        }
        msleep(2000);
        waited += 2000;
    }
    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: branch links settled after %d ms (%d/%d up)\n",
        waited, ready, n);
}

/*
 * Remove every live head-level branch DSP that hosts a planned GPU
 * (after a rescan they are back in the tree, possibly holding
 * unplaced/aliased BARs at the too-large ctrl size; re-stage and
 * old-size restore both re-add them afterwards).  Multi-branch safe.
 */
static void nv_rebar_remove_planned_dsps(struct nv_rebar_plan *plan,
                                         int nplan, struct pci_dev *head,
                                         const char *why)
{
    struct pci_dev *seen[NV_REBAR_MAX_CHAIN];
    int nseen = 0;
    int i, k;

    memset(seen, 0, sizeof(seen));
    for (i = 0; i < nplan; i++) {
        struct pci_dev *p = pci_get_domain_bus_and_slot(plan[i].domain,
                                                        plan[i].bus,
                                                        plan[i].devfn);
        struct pci_dev *d;
        bool done = false;

        if (p == NULL)
            continue;
        d = p->bus->self;
        while (d != NULL && d->bus != head->subordinate)
            d = d->bus->self;
        if (d != NULL) {
            for (k = 0; k < nseen; k++) {
                if (seen[k] == d)
                    done = true;
            }
            if (!done && nseen < NV_REBAR_MAX_CHAIN) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: removed branch DSP %s (%s)\n",
                    pci_name(d), why);
                seen[nseen++] = d;
            }
        }
        pci_dev_put(p);
    }
    for (k = 0; k < nseen; k++)
        pci_stop_and_remove_bus_device(seen[k]);
}

/* Count display endpoints in a bridge's subtree (plan-time scope rule). */
static int nv_rebar_subtree_display_count(struct pci_dev *br)
{
    struct pci_bus *bus = br->subordinate;
    struct pci_dev *dev;
    int n = 0;

    if (bus == NULL)
        return 0;
    list_for_each_entry(dev, &bus->devices, bus_list) {
        if (pci_is_bridge(dev)) {
            n += nv_rebar_subtree_display_count(dev);
            continue;
        }
        if (nv_is_display_endpoint(dev))
            n++;
    }
    return n;
}

/*
 * BOOT-28 (blind-spot law 1): Before deciding to tear down a branch
 * to place a single-endpoint target, prove the device cannot land in
 * the branch's windows right now.  The old selector handed EVERY
 * single-endpoint branch to the removal storm without asking what
 * was already busy behind those windows; the storm then risked the
 * links and burned hundreds of seconds doing what could have been a
 * handful of config writes.  This attempt is strictly local: no
 * window writes, no chain moves, no link events - BAR1 resizes onto
 * an aligned slot inside ALL the chain's existing windows (their
 * intersection is the search space) and every other decoder of the
 * device (header BARs, ROM, SR-IOV VF BAR cluster) stays at its boot
 * address.  Overlap is judged from the CONFIG registers - not the
 * kernel records - because the BIOS map lottery leaves records and
 * hardware free to disagree.  On refusal the row takes the removal
 * path unchanged: this attempt can spare a branch, never strand a
 * row.  Call context: branch_grow's removal-set builder, display
 * count of the branch is 1, no driver is bound anywhere (module
 * init), and nothing else has been touched under this bus.
 */
static bool nv_rebar_inplace_clash_cfg(struct pci_dev *d, u64 s, u64 e,
                                       bool skip_bar1)
{
    int rb;

    for (rb = 0; rb < PCI_STD_NUM_BARS; rb++) {
        u32 lo32 = 0, hi32 = 0;
        u64 bs, be;

        if (skip_bar1 && rb == NV_GPU_BAR1)
            continue;
        pci_read_config_dword(d, PCI_BASE_ADDRESS_0 + 4 * rb, &lo32);
        if (lo32 == 0 || lo32 == 0xffffffffu || (lo32 & 0x1))
            continue;       /* absent or I/O: cannot clash above 4G */
        bs = lo32 & PCI_BASE_ADDRESS_MEM_MASK;
        if (((lo32 >> 1) & 0x3) == 0x2 && rb + 1 < PCI_STD_NUM_BARS) {
            pci_read_config_dword(d, PCI_BASE_ADDRESS_0 + 4 * (rb + 1),
                                  &hi32);
            bs |= (u64)hi32 << 32;
        }
        if (resource_size(&d->resource[rb]) == 0)
            continue;       /* size unknown: nothing to clash with */
        be = bs + (u64)resource_size(&d->resource[rb]) - 1;
        if (bs < e + 1 && be >= s)
            return true;
    }
    /* ROM BAR decodes only while enabled */
    {
        u32 rom = 0;

        pci_read_config_dword(d, PCI_ROM_ADDRESS, &rom);
        if ((rom & 0x1) && (rom & PCI_ROM_ADDRESS_MASK)) {
            u64 bs = (u64)(rom & PCI_ROM_ADDRESS_MASK);
            u64 sz = (u64)resource_size(&d->resource[PCI_ROM_RESOURCE]);

            if (sz != 0 && bs < e + 1 && bs + sz - 1 >= s)
                return true;
        }
    }
    return false;
}

static bool nv_rebar_inplace_vf_clash(struct pci_dev *d, u64 s, u64 e,
                                      bool *refuse)
{
    int cap = pci_find_ext_capability(d, PCI_EXT_CAP_ID_SRIOV);
    int vf;
    u16 ctrl = 0;

    if (cap == 0)
        return false;
    pci_read_config_word(d, cap + PCI_SRIOV_CTRL, &ctrl);
    if (ctrl & PCI_SRIOV_CTRL_VFE) {
        *refuse = true;     /* VFs alive: hands off the whole attempt */
        return true;
    }
    for (vf = 0; vf < PCI_STD_NUM_BARS; vf += 2) {
        u32 lo32 = 0, hi32 = 0;
        u64 bs;
        struct resource *r = &d->resource[NV_PG_VF_RES_SLOT + vf];

        pci_read_config_dword(d, cap + PCI_SRIOV_BAR + 4 * vf, &lo32);
        pci_read_config_dword(d, cap + PCI_SRIOV_BAR + 4 * vf + 4, &hi32);
        if (lo32 == 0 || lo32 == 0xffffffffu)
            continue;
        bs = ((u64)hi32 << 32) | (lo32 & PCI_BASE_ADDRESS_MEM_MASK);
        if (resource_size(r) == 0) {
            if (bs >= SZ_4G) {
                *refuse = true;   /* decoding VF BAR the kernel does
                                   * not know: cannot certify a slot */
                return true;
            }
            continue;             /* mem-side: cannot clash here */
        }
        if (bs < e + 1 &&
            bs + (u64)resource_size(r) - 1 >= s)
            return true;
    }
    return false;
}

static bool nv_rebar_inplace_single(struct nv_rebar_plan *plan, int i)
{
    struct pci_dev *dev = plan[i].dev;
    struct pci_dev *imbr = dev->bus->self;
    struct pci_dev *anc, *other;
    u64 target = pci_rebar_size_to_bytes(plan[i].size_exp);
    u64 lo, hi, cand, best = 0;
    struct resource *win, *r1;
    struct resource *r1p;
    u16 cmd = 0;
    u32 olo = 0, ohi = 0, octrl = 0, nctrl = 0, lo2 = 0, hi2 = 0;
    resource_size_t r1s, r1e, r1f;
    bool refuse = false;
    int idx, coff;

    if (imbr == NULL || target == 0)
        return false;
    idx = nv_rebar_win_idx(imbr, true);
    if (idx < 0)
        return false;
    win = &imbr->resource[idx];
    if (resource_size(win) == 0 || (win->flags & IORESOURCE_UNSET))
        return false;

    /* intersection of every chain window up to bus 0: no window
     * write happens, so the slot must ALREADY be legal everywhere */
    lo = (u64)win->start;
    hi = (u64)win->end;
    for (anc = imbr->bus->self; anc != NULL; anc = anc->bus->self) {
        int ai = nv_rebar_win_idx(anc, true);
        struct resource *aw;

        if (ai < 0)
            return false;
        aw = &anc->resource[ai];
        if (resource_size(aw) == 0 || (aw->flags & IORESOURCE_UNSET))
            return false;
        if ((u64)aw->start > lo)
            lo = (u64)aw->start;
        if ((u64)aw->end < hi)
            hi = (u64)aw->end;
        if (anc->bus->parent == NULL)
            break;          /* passed bus 0 (head bridge included) */
    }
    if (hi < lo || hi - lo + 1 < target)
        return false;

    /* first target-aligned slot the whole chain holds and that
     * nothing (this device's own aux decoders, VF cluster, ROM,
     * sibling functions) clashes with.  Bounded walk: this runs at
     * module init on the config path; a slot that is not found
     * within 64 aligned candidates is geometry for the growth
     * routes, not a needle to hunt here. */
    {
        unsigned int tries = 0;

    for (cand = ALIGN(lo, target); cand + target - 1 <= hi;
         cand += target) {
        bool bad = false;

        if (nv_rebar_inplace_clash_cfg(dev, cand, cand + target - 1, true))
            bad = true;
        else if (nv_rebar_inplace_vf_clash(dev, cand, cand + target - 1,
                                           &refuse))
            bad = true;
        if (!bad) {
            list_for_each_entry(other, &imbr->subordinate->devices,
                                bus_list) {
                if (other == dev || pci_is_bridge(other))
                    continue;
                if (nv_rebar_inplace_clash_cfg(other, cand,
                                               cand + target - 1, false)) {
                    bad = true;
                    break;
                }
            }
        }
        if (!bad) {
            best = cand;
            break;
        }
        if (refuse)
            return false;
        if (++tries > 64)
            break;
    }
    }
    if (best == 0)
        return false;

    coff = nv_rebar_find_bar1_ctrl(dev);
    if (coff < 0)
        return false;
    r1 = &dev->resource[NV_GPU_BAR1];
    r1s = r1->start; r1e = r1->end; r1f = r1->flags;
    r1p = r1->parent;

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: branch-grow: %s IN-PLACE resize %lldM -> %llx within chain [%llx-%llx] (windows untouched, aux kept) - branch spared from removal.\n",
        pci_name(dev), target >> 20, best, lo, hi);

    /* ctrl first, MEM off, exactly the proven park/place order */
    pci_cfg_access_lock(dev);
    pci_read_config_word(dev, PCI_COMMAND, &cmd);
    pci_write_config_word(dev, PCI_COMMAND,
                          cmd & ~(u16)(PCI_COMMAND_MEMORY |
                                       PCI_COMMAND_IO));
    pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, &olo);
    pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 8, &ohi);
    pci_read_config_dword(dev, coff, &octrl);
    pci_write_config_dword(dev, coff,
                           (octrl & ~(u32)0x3f00) |
                           ((u32)plan[i].size_exp << 8));
    pci_read_config_dword(dev, coff, &nctrl);
    pci_cfg_access_unlock(dev);
    if (((nctrl >> 8) & 0x3f) != (u32)plan[i].size_exp) {
        pci_cfg_access_lock(dev);
        pci_write_config_dword(dev, coff, octrl);
        pci_write_config_word(dev, PCI_COMMAND, cmd);
        pci_cfg_access_unlock(dev);
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: %s in-place ctrl resize refused - row falls through to the next route.\n",
            pci_name(dev));
        return false;
    }
    msleep(20);         /* resize propagation before BAR programming */

    pci_cfg_access_lock(dev);
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 4,
                           (u32)best | (olo & 0xfu));
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 8,
                           (u32)(best >> 32));
    pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, &lo2);
    pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 8, &hi2);
    if (((u64)hi2 << 32 | (lo2 & 0xfffffff0u)) != best) {
        pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, olo);
        pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 8, ohi);
        pci_write_config_word(dev, PCI_COMMAND, cmd);
        pci_cfg_access_unlock(dev);
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: %s in-place BAR readback %08x:%08x != %llx - row falls through to the next route.\n",
            pci_name(dev), hi2, lo2, best);
        return false;
    }
    pci_write_config_word(dev, PCI_COMMAND, cmd);
    pci_cfg_access_unlock(dev);

    /* kernel bookkeeping: home the BAR1 record under the (unchanged)
     * window it already decodes through */
    if (r1->parent)
        release_resource(r1);
    r1->start = (resource_size_t)best;
    r1->end = (resource_size_t)(best + target - 1);
    r1->flags &= ~IORESOURCE_UNSET;
    if (insert_resource(win, r1) != 0) {
        pci_cfg_access_lock(dev);
        pci_write_config_word(dev, PCI_COMMAND,
                              cmd & ~(u16)(PCI_COMMAND_MEMORY |
                                            PCI_COMMAND_IO));
        pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 4, olo);
        pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + 8, ohi);
        pci_write_config_word(dev, PCI_COMMAND, cmd);
        pci_cfg_access_unlock(dev);
        r1->start = r1s; r1->end = r1e; r1->flags = r1f;
        if (r1s && r1p)
            insert_resource(r1p, r1);
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: %s in-place record insert refused - row falls through to the next route.\n",
            pci_name(dev));
        return false;
    }

    nv_rebar_pin_bar1(dev);
    plan[i].deferred = true;
    plan[i].pg_done = true;     /* verify loop skips; demand model
                                 * charges the placed footprint */
    return true;
}

static bool nv_rebar_branch_grow(struct nv_rebar_plan *plan, int nplan)
{
    struct pci_dev *rp, *head;
    struct pci_dev *dsps[NV_REBAR_MAX_CHAIN];
    unsigned dsp_devfn[NV_REBAR_MAX_CHAIN];
    int ndsp = 0;
    struct pci_dev *dev;
    u64 target, need;
    u64 hard_floor = 0;
    int i, stage, attempt;

    memset(dsps, 0, sizeof(dsps));

    /*
     * One pass may grow a GROUP of GPUs when every plan lives under
     * the SAME root port and chain head, in one or several of the
     * head's branch DSPs: the removals take exactly the branches
     * whose GPUs are all plan members (guard below), one chain widen
     * hosts the whole demand, and ONE rescan re-places every branch
     * from scratch - the mode where the kernel's packer has never
     * misplaced anything, because nothing healthy is left inside to
     * alias over.  Plans spanning different heads decline.
     */
    rp = head = NULL;
    for (i = 0; i < nplan; i++) {
        struct pci_dev *rp_i, *head_i, *dsp_i;
        int k;

        if (!nv_rebar_chain_of(plan[i].dev, &rp_i, &head_i, &dsp_i)) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch-grow declined: %s is not one head-branch under a bus-0 root port.\n",
                pci_name(plan[i].dev));
            return false;
        }
        if (i == 0) {
            rp = rp_i;
            head = head_i;
        } else if (rp_i != rp || head_i != head) {
            // dsps[0] is not populated yet if the first plan was deferred.
            // The plan devices are always valid for this diagnostic.
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch-grow declined: plans span different chains (%s vs %s).\n",
                pci_name(plan[0].dev), pci_name(plan[i].dev));
            return false;
        }
        if (plan[i].size_exp != plan[0].size_exp) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch-grow declined: %s targets a different size than %s.\n",
                pci_name(plan[i].dev), pci_name(plan[0].dev));
            return false;
        }
        for (k = 0; k < ndsp; k++) {
            if (dsps[k] == dsp_i)
                break;
        }
        if (k == ndsp) {
            /*
             * A branch hosting MORE THAN ONE display endpoint is
             * NEVER removable.  boot-4 + boot-6 first proved it;
             * boot-20 re-proved it under ELIMINATED-CONFOUND
             * conditions (repack fully OFF, pure clean wave, exactly
             * one link generation) and pinned the mechanism byte-
             * exactly: the kernel's re-add sizes 0b:00.0's MEM window
             * from the bus-0c endpoints alone (17M) and never folds
             * in its child bridge 0b:10.0's own 17M window demand -
             * "bridge window [mem size 0x01100000]: failed to
             * assign", 0d BAR0 unassigned, its HW-programmed boot
             * address (0x79000000) silently ORPHANED outside the new
             * 34M cluster at 7a000000.  The starvation then recurs on
             * the OLD-SIZE RESTORE itself: the cascade poisons its
             * own retreat, leaving a present-but-dead endpoint until
             * reboot, and (boot-20) drags every healthy sibling plan
             * down to boot geometry with it.  No legitimate fix
             * exists: recovery needs mem-window surgery, globally
             * forbidden.  Such plans DEFER: ctrl stays programmed at
             * target, the device stays put, and verify_and_repair
             * grows the branch PREF windows in place via the subtree
             * repack (mem side untouched, no bridge ever leaves the
             * tree).  (boot-19 note: the deferred repack is itself
             * poison-prone - nv_rebar_deferred_repack defaults OFF
             * and these rows fail closed at boot geometry, the
             * proven-best 2x8G + 2xboot end state.)
             */
            if (nv_rebar_subtree_display_count(dsp_i) > 1) {
                plan[i].deferred = true;
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: branch-grow: %s deferred to pref-repack path (branch %s hosts multiple endpoints).\n",
                    pci_name(plan[i].dev), pci_name(dsp_i));
                continue;
            }
            /*
             * BOOT-28 (M11-b law 2 - grow before remove): a single-
             * endpoint branch used to go straight onto the removal
             * set, paying SBR + link roulette + minutes of blind
             * waits for what config writes can do directly.  Route:
             *   (a) IN-PLACE: resize where the chain's existing
             *       windows already have a clean slot (branch fully
             *       untouched);
             *   (b) PURE GROWTH: defer the row like a multi-endpoint
             *       branch - verify_and_repair grows the branch with
             *       config-only window writes (no bridge leaves the
             *       tree);
             *   (c) removal remains only when pure growth is open for
             *       neither reason (knob 0 and no row target; planned
             *       rows always carry one, so this leg stands exactly as
             *       unreachable as it has been all M15 era):
             *       boot-19 law stands, a deferred row without a
             *       growth route must not silently fail closed where
             *       demolition would have serviced it.
             */
            if (nv_rebar_inplace_single(plan, i))
                continue;
            if (nv_rebar_pure_growth_open(pci_rebar_size_to_bytes(plan[i].size_exp))) {
                plan[i].deferred = true;
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: branch-grow: %s single endpoint: deferred to PURE GROWTH first (branch %s stays intact - removal retired for this row).\n",
                    pci_name(plan[i].dev), pci_name(dsp_i));
                continue;
            }
            if (ndsp == NV_REBAR_MAX_CHAIN) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: branch-grow declined: too many branches.\n");
                return false;
            }
            dsps[ndsp++] = dsp_i;
        } else if (nv_rebar_subtree_display_count(dsp_i) > 1) {
            plan[i].deferred = true;   /* sibling of a deferred plan */
        }
    }

    /*
     * BOOT-25 pure-grow selection: deferred rows take the zero-link-
     * event pref growth instead of failing closed, at the knob's size
     * (the manifest's 8G target is unreachable for this cascade; the
     * knob size must be a size the endpoints' ReBAR caps support -
     * place_ep readback-gates it and unwinds fail-closed otherwise).
     */
    for (i = 0; i < nplan; i++) {
        if (!plan[i].deferred || plan[i].pg_done)
            continue;
        if (!nv_rebar_pure_growth_open(pci_rebar_size_to_bytes(plan[i].size_exp)))
            continue;
        plan[i].pure_grow = true;
        /* BOOT-28 (M11-b): grow to the ROW TARGET, not the knob
         * size.  The old clobber to order_base_2(knob) existed
         * because pre-M10 geometry made the manifest target
         * unreachable for a full cascade; gate12 compares ctrl to
         * the MANIFEST exponent, so anything but the row target
         * fails the binding gate.  size_exp already carries the
         * MB-based ctrl exponent (8192M = 13).  The knob remains
         * as the enable switch for the whole route. */
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: %s selected for PURE GROWTH to %lluM (row target, zero link events).\n",
            pci_name(plan[i].dev),
            (u64)pci_rebar_size_to_bytes(plan[i].size_exp) >> 20);
    }

    if (ndsp == 0) {
        /*
         * Every plan lives on a multi-endpoint branch: nothing is
         * removable.  Claim the pass (do NOT fall to the staged
         * rescan - it removes DSPs too) and let verify_and_repair
         * grow the branch pref-side in place via subtree repack.
         */
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: all plans deferred (nothing removable); growth proceeds via the config-only routes (in-place / pure growth), no bridge removal.\n");
        return true;
    }

    /*
     * Every display endpoint under ANY DSP being removed must be a
     * plan member: the removal takes the whole branch, and anything
     * unplanned would re-enter the tree with no authority over it
     * (arm43-era guard, generalized from the single-target case -
     * the 0c/0d pair under 02:08.0 each decline ALONE because the
     * other sits in the same branch; together they are fully
     * authorized).
     */
    for_each_pci_dev(dev) {
        struct pci_bus *b;
        bool under = false, planned = false;
        int k;

        for (k = 0; k < ndsp && !under; k++) {
            for (b = dev->bus; b != NULL; b = b->parent) {
                if (b == dsps[k]->subordinate) {
                    under = true;
                    break;
                }
            }
        }
        if (!under || !nv_is_display_endpoint(dev))
            continue;
        for (i = 0; i < nplan; i++) {
            if (plan[i].dev == dev) {
                planned = true;
                break;
            }
        }
        if (!planned) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch grow declined: a removed branch also feeds unplanned %s.\n",
                pci_name(dev));
            pci_dev_put(dev);
            return false;
        }
    }

    target = pci_rebar_size_to_bytes(plan->size_exp);
    /*
     * The kernel reallocates the GPU's BAR itself at rescan time, and
     * its allocator demands a BAR-size-ALIGNED address, not merely a
     * window with enough bytes: arm45 widened the chain to 10G
     * [4016000000-428fffffff] for an 8G BAR1 and every rescan said
     * "BAR 1 [mem size 0x200000000]: can't assign; no space" - the
     * only 8G-aligned address in range was 0x4200000000, leaving
     * 2.25G short of the BAR's end.  Any window of size >= 2*target
     * contains at least one target-aligned slot of target size (some
     * multiple of S lies in (g, g+S]), so size the demand that way;
     * the gap search may then land anywhere.
     *
     * Siblings already parked at target size CONSUME aligned slots
     * the new BAR cannot use, and each planned GPU needs its own
     * slot: m slots need (m+1)*S of window.
     */
    {
        int slots = 0;  /* boot footprints already at/over target size */
        u64 small_need = 0;
        struct pci_dev *g2 = NULL;

        /*
         * A consumer kills an ENTIRE aligned block it touches, however
         * small the touch: arm48 planning showed 08's 32M BAR3 parked
         * at 4600000000 poisoning the whole 4600000000-47ffffffff
         * block for 8G BAR1s.  Charge (size/S + 1) blocks per placed
         * prefetch BAR of every unplanned display endpoint under the
         * chain (worst-case straddle), so ANY window of
         * (blocked + nplan + 1)*S is guaranteed >= nplan free blocks.
         */
        for_each_pci_dev(g2) {
            struct pci_bus *b;
            bool under = false, planned = false;
            int rb;

            if (!nv_is_display_endpoint(g2))
                continue;
            for (b = g2->bus; b != NULL; b = b->parent) {
                if (b == rp->subordinate) {
                    under = true;
                    break;
                }
            }
            if (!under)
                continue;
            for (i = 0; i < nplan; i++) {
                if (plan[i].dev == g2) {
                    planned = true;
                    break;
                }
            }
            /* a DEFERRED plan keeps its placed footprint during this
             * pass: its BARs consume aligned slots like any unplanned
             * endpoint and must be charged. */
            if (planned && !plan[i].deferred)
                continue;
            for (rb = 0; rb < PCI_NUM_RESOURCES; rb++) {
                struct resource *r = &g2->resource[rb];

                if (!(r->flags & IORESOURCE_MEM) ||
                    !(r->flags & IORESOURCE_PREFETCH) ||
                    (r->flags & (IORESOURCE_WINDOW | IORESOURCE_UNSET)) ||
                    resource_size(r) == 0)
                    continue;
                if (resource_size(r) >= target)
                    slots += (int)(resource_size(r) / target) + 1;
                else
                    small_need += ALIGN(resource_size(r), SZ_1M);
            }
        }
        /*
         * Boot-33: the old (slots+1)*S charged every sub-target BAR (boot
         * footprints, aux BARs, audio) as a FULL target block - invisible
         * at 8G where it over-charged 10 small BARs into a lucky 88G ask,
         * fatal at 16G where the same count demanded 176G and no aperture
         * on this host has that gap.  Honest envelope, never an undersize
         * (boot-6 law: silent alignalloc failure is worse than a refusal):
         * every planned BAR1 lands as a 2*target aligned block at re-add,
         * small BARs cost their true bytes, plus one target of slack.
         */
        need = (u64)(slots + nplan * 2 + 1) * target + small_need + SZ_128M;
        /*
         * 1x-density floor (M10): what the wave provably needs when the
         * kernel's re-add packs BARs target-aligned and adjacent
         * (this box, 2026-12-29 18:48 wave: 05@4200000000-43ffffffff
         * + 08@4400000000-45ffffffff, no padding).  The 2*target model
         * above is boot-6 lore; this floor is what a clamp may never
         * undershoot.
         */
        hard_floor = (u64)(slots + nplan) * target + small_need + SZ_128M;
    }

    /*
     * Boot-6: with 4 planned GPUs the kernel's re-add repack needs
     * roughly a 2*target ALIGNED BLOCK per big BAR (its alignalloc
     * pads each 8G BAR to a 16G block) and the nested cascade branch
     * (02:08 -> 0a:00 -> 0b pair) nests those blocks through two more
     * window levels - true demand ~64G.  My tight (slots+1)*S = 40G
     * ask made alignalloc fail EVERY 8G BAR1 silently (branch windows
     * kept their boot-size programming, all BAR1s unplaced, not even
     * a "can't assign" line) - an undersize is not a clean refusal,
     * it is a puzzle for the takeover to fail on.  Beyond a single
     * GPU, stop second-guessing the kernel's allocator: offer the
     * whole upper aperture (the 256G host window less slack; only
     * this chain's prefetch traffic lives above 4G).  The nplan==1
     * proven formula is untouched.
     */
    if (nplan > 1) {
        struct resource *hap = nv_rebar_host_aperture(head, true, NULL);

        if (hap != NULL && resource_size(hap) > SZ_64G) {
            u64 wide = resource_size(hap) - SZ_2G;

            /* The root complex parks iGPU + xHCI/MEI/audio deep in
             * the aperture (boot-7: 601e000000-601f11cfff); the
             * contiguous free span is what it is (207G here).  Ask
             * for exactly the largest gap that exists: probe the
             * current occupancy FIRST (the removable branches still
             * count then - their records sit inside the cluster, so
             * the landing point is the same or smaller than after
             * removal).  The repair_side re-collect after the
             * removals can only find the gap cheaper. */
            nv_rebar_collect_occupied(pci_domain_nr(head->bus));
            {
                u64 g = nv_rebar_find_gap(hap->start, hap->end, wide,
                                          SZ_1M);

                if (g == 0) {
                    /* `wide` cannot fit the aperture at all; find the
                     * largest power-of-2 span that can. */
                    u64 sz = SZ_128G;

                    while (sz > SZ_1G &&
                           nv_rebar_find_gap(hap->start, hap->end,
                                             sz, SZ_1M) == 0)
                        sz >>= 1;
                    wide = sz;
                    g = nv_rebar_find_gap(hap->start, hap->end,
                                          wide, SZ_1M);
                    if (g == 0)
                        wide = 0;
                }
                if (wide > need)
                    need = wide;
            }
        }
    }

    nv_printf(NV_DBG_ERRORS,
        "NVRM: rebar: branch-grow: removing %d branch(es) for %lldM BAR1 on %d GPU(s) (need %llx).\n",
        ndsp, target >> 20, nplan, need);

    pci_lock_rescan_remove();

    /*
     * M7.3 reorder (boot 2026-12-29 01:04 lesson): the hard link verdict
     * does NOT belong here.  On this fabric the links are always down at
     * pass entry - the driver detach that precedes this load (script
     * rmmod, or the runtime-PM latch after coldplug) drops them, the
     * entry devices are D3cold-latched, and NEITHER a pm-runtime wake
     * NOR a LinkControl retrain kick revives them (live experiment:
     * RetrainLink set on a dead-but-powered DSP, LnkSta unchanged for
     * 20 s).  The ONLY proven recovery is the re-init this very function
     * performs - remove-DSP + rescan retrained the branch on every
     * heroick boot ever certified.  A refusal before the storm therefore
     * refuses CERTIFIED-SUCCESSFUL boots into honest 4x64M degradation.
     * The judgment moves to after the wave's first re-init cycle (see
     * the rescan loop); here we only record the entry state - the audit
     * line the whole M7 arc was built for.  (The 30 s cap doubles as the
     * minimum seam spacing: nv-rebar's own law that two link-generation
     * events of one load must not arrive <~130 s apart, boot-16.)
     */
    for (i = 0; i < ndsp; i++)
        dsp_devfn[i] = dsps[i]->devfn;
    nv_rebar_wait_branch_links(dsps[0]->bus, dsp_devfn, ndsp, 30000);
    {
        int up = 0;

        for (i = 0; i < ndsp; i++) {
            u16 sta = nv_rebar_raw_lnksta(dsps[0]->bus, dsp_devfn[i]);

            if (sta && (sta & PCI_EXP_LNKSTA_DLLLA))
                up++;
        }
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: %d/%d branch links up at entry (audit; verdict after first re-init cycle).\n",
            up, ndsp);
    }

    /* The wave IS the one link generation for every endpoint under a
     * removed branch (boot-17 law): spend their budget now so no
     * later path (repair re-stage, presence lever, anything) dares
     * drop those links a second time. */
    {
        int j;

        for (j = 0; j < ndsp; j++)
            nv_rebar_churn_under(plan, nplan, dsps[j]);
    }

    for (i = 0; i < ndsp; i++) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: resize: removed branch DSP %s\n", pci_name(dsps[i]));
        pci_stop_and_remove_bus_device(dsps[i]);
    }
    msleep(3000);

    /* find_gap sizes candidates from the global occupancy snapshot;
     * it must be rebuilt NOW (removed DSP's windows gone, everything
     * else real) or candidate selection scans stale/empty data. */
    nv_rebar_collect_occupied(pci_domain_nr(head->bus));

    {
        int ret = nv_rebar_repair_side(head, true, need, SZ_1M);

        if (ret != 0 && hard_floor != 0 && hard_floor < need) {
            /*
             * M10 honest-envelope overshoot clamp.  The 2*target-block
             * demand model asks (slots + 2n + 1)*target; at 16G/4 GPUs
             * that is 144.3 GiB while this host's 256G aperture simply
             * cannot present one contiguous span that big to a single
             * chain (root complex pins a 1 GiB iGPU BAR + LPSS at its
             * head and parks iGPU-BAR/xHCI/MEI/audio at
             * 601e000000-601f11cfff, leaving ~128.1 GiB below /
             * ~127.1 GiB above; boot 2026-12-29 18:36 "no placeable
             * 2414200000-byte gap" occ 39).  A too-big ASK converts a
             * placeable geometry into a guaranteed refusal.  Bisect
             * the largest span the fresh (post-removal) occupancy
             * really can offer, re-ask for that, but never below the
             * 1x-density floor - and if even the clamped ask will not
             * repair, the ctrl-restore bail below stands exactly as
             * before.  A failed repair_side is side-effect-free (the
             * gap-loop precedes every register write), so the probe
             * call costs nothing.
             */
            struct resource *hap =
                nv_rebar_host_aperture(head, true, NULL);
            u64 lo = hard_floor, hi = need - SZ_1M, best = 0;

            while (hap != NULL && lo <= hi) {
                u64 mid = (lo + ((hi - lo) / 2)) & ~(u64)(SZ_1M - 1);

                if (mid < hard_floor)
                    break;
                if (nv_rebar_find_gap(hap->start, hap->end, mid,
                                      SZ_1M) != 0) {
                    best = mid;
                    lo = mid + SZ_1M;
                    if (lo < mid)   /* u64 wrap */
                        break;
                } else {
                    hi = mid - SZ_1M;
                }
            }
            if (best != 0 && best < need) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: branch-grow: honest envelope %llx exceeds any placeable span - clamped ask to measured gap %llx (floor %llx).\n",
                    need, best, hard_floor);
                need = best;
                ret = nv_rebar_repair_side(head, true, need, SZ_1M);
            }
        }
        if (ret != 0) {
            /* The chain cannot host the target: put the ctrl back NOW
             * (the device then sizes itself to the old footprint and
             * re-places into the untouched layout on the rescan
             * below); the verify pass finds it at old geometry and
             * reverts cleanly.  head stays valid: it is never
             * removed here. */
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: branch-grow: chain cannot host %lldM - ctrl restored, branch returns at its old size.\n",
                target >> 20);
            nv_rebar_plans_restore_demote(plan, nplan);
        }
    }

    /* Let the branch cascade train before the first scan: windows are
     * sized from the demand VISIBLE at the re-add moment (the manual
     * law).  The manual procedure waited 3 min for exactly this; poll
     * the real link state instead (capped at the old fixed wait - the
     * stage loop below is the backstop).  M7.3: briefly deleted on the
     * theory it was information-free - RESTORED verbatim: this is
     * certified wave timing (removal -> settle -> first scan) and
     * timing experiments do not ride on production boots. */
    nv_rebar_wait_branch_links(head->subordinate, dsp_devfn, ndsp, 150000);

    bool placed = false;
    bool any_placed = false;
    for (stage = 0; stage < 3; stage++) {
        bool returned_unplaced = false;
        bool placed_ok = false;
        bool took_over = false;
        for (attempt = 1; attempt <= 160; attempt++) {
            bool all_here = true, all_placed = true;

            pci_rescan_bus(head->subordinate);
            msleep(1500);
            for (i = 0; i < nplan; i++) {
                struct pci_dev *p = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);

                if (p == NULL) {
                    all_here = false;
                    break;
                }
                if (!(pci_resource_start(p, NV_GPU_BAR1) &&
                      pci_resource_start(p, 0)))
                    all_placed = false;
                else if (nv_rebar_aliased_bar1(p))
                    all_placed = false;
                pci_dev_put(p);
            }
            if (!all_here) {
                /*
                 * M7.3 verdict point: the subtree did not come back from
                 * this re-init cycle.  If the branch links are ALSO
                 * proven down right now (raw LnkSta on the saved DSP
                 * devfns: down while removed OR config-gone both count
                 * as not-up), the re-init itself failed to retrain -
                 * the ONE condition the heroick path never recovers
                 * (dozens of boots: a retrained branch always returns
                 * its endpoints).  Fail closed NOW instead of burning
                 * 160-attempt x 3-stage doomed rescans: fall into the
                 * standard not-placed tail (ctrls restored, plans
                 * demoted, bounded old-size re-enumeration).  If any
                 * link is up, the old patience applies verbatim.
                 */
                if (attempt == 1 && !any_placed) {
                    int up = 0, j;

                    for (j = 0; j < ndsp; j++) {
                        u16 sta = nv_rebar_raw_lnksta(head->subordinate,
                                                      dsp_devfn[j]);

                        if (sta && (sta & PCI_EXP_LNKSTA_DLLLA))
                            up++;
                    }
                    if (up == 0) {
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: resize: branch re-init left 0/%d links up and subtree absent - dead fabric: refusing fast (fail closed; old-size restore follows).\n",
                            ndsp);
                        break;
                    }
                }
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: branch rescan %d: GPUs not back yet%s\n",
                    attempt, attempt < 160 ? " - retrying" : " - giving up");
                msleep(3000);
                continue;
            }
            if (all_placed) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: branch GPU %s (+%d planned) placed at attempt %d\n",
                    pci_name(plan->dev), nplan - 1, attempt);
                placed_ok = true;
                any_placed = true;
                break;
            }
            nv_printf(NV_DBG_ERRORS,
                "NVRM: resize: branch rescan %d: returned with unassigned BARs - retrying\n",
                attempt);
            returned_unplaced = true;
            if (!took_over && attempt >= 2) {
                /* the kernel's re-add repack is replaying its broken
                 * layout (arm48): plain rescans will not converge -
                 * take the branch's own layout over instead. */
                took_over = true;
                nv_rebar_branch_place(plan, nplan, head, target);
            }
            if (took_over && attempt >= 14) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: branch rescan %d: still unplaced after takeover - restaging.\n",
                    attempt);
                break;
            }
            msleep(3000);
        }

        if (placed_ok) {
            placed = true;
            break;
        }
        if (!returned_unplaced || stage == 2)
            break;

        nv_printf(NV_DBG_ERRORS,
            "NVRM: resize: branch warm re-stage %d: removing the DSPs again with links up.\n",
            stage + 1);
        nv_rebar_remove_planned_dsps(plan, nplan, head, "re-stage");
        msleep(2000);
    }

    if (!placed) {
        /* Nothing could place every GPU at the planned size.  Same
         * fail-closed tail as a repair_side refusal: hand each device
         * its old ctrl back and demote its plan, or verify_and_repair
         * would chase the unreachable size with full-subtree repacks
         * (the #36 chain-head storm). */
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: branch-grow: GPUs never all placed - ctrl restored, plans demoted to old size.\n");
        nv_rebar_plans_restore_demote(plan, nplan);

        /* The devices are present with unassigned BARs at the
         * too-large ctrl size.  Restore must be FOLLOWED by a
         * re-enumeration at the old size (the ctrl write alone leaves
         * the stale sizing in the kernel's view): same remove-DSP +
         * rescan pattern the refusal path relies on, bounded. */
        nv_rebar_remove_planned_dsps(plan, nplan, head,
                                     "old-size restore");
        msleep(3000);
        for (attempt = 1; attempt <= 10; attempt++) {
            bool every = true;

            pci_rescan_bus(head->subordinate);
            msleep(1500);
            for (i = 0; i < nplan && every; i++) {
                struct pci_dev *q = pci_get_domain_bus_and_slot(
                                        plan[i].domain,
                                        plan[i].bus,
                                        plan[i].devfn);

                if (!(q != NULL &&
                      pci_resource_start(q, NV_GPU_BAR1) &&
                      pci_resource_start(q, 0)))
                    every = false;
                else if (nv_rebar_aliased_bar1(q))
                    every = false;
                if (q != NULL)
                    pci_dev_put(q);
            }
            if (every) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: resize: branch GPUs restored at old size at attempt %d\n",
                    attempt);
                break;
            }
            msleep(3000);
        }
    }

    pci_unlock_rescan_remove();
    msleep(2000);
    return true;
}

/*
 * Link-quality heal gate (boot-7): after the pass, every planned GPU's
 * link was physically fine and its geometry audited CLEAN - yet all
 * four failed RM init with a ONE-BIT-flip signature (MMUTest wrote
 * 0xabcdabcd, read 0xabcdabdd): the re-add storm left GPU links up
 * but DEGRADED (stuck 2.5GT/s = Gen1, marginal).  The kernel happily
 * binds on such a link; RM's first heavy MMIO tastes garbage.  So the
 * pass must PROVE each planned GPU link at full width and its max
 * supported speed before returning, healing by the only mechanism
 * that re-trains deterministically: remove endpoint + SBR the bridge
 * above it + rescan (which also re-places the endpoint), re-check,
 * bounded rounds.  A GPU whose link stays degraded is logged loudly:
 * binding it will fail init, and the operator wants to know why.
 */
/*
 * Link width verdict with settling (boot-8 law): returns 1 = full
 * width, 0 = CONFIRMED degraded (a stable, credible LnkSta reading
 * below capability), -1 = unreadable/still-training.  -1 must NEVER
 * be acted on: boot-8's heal gate read the freshly re-added GPUs'
 * LnkSta as zero mid-retrain, called it degraded, and SBR-healed a
 * perfect four-at-target end state into unplaced rubble (insmod
 * ENODEV, GPU-less box).  Only a width reading that stays non-zero
 * and below capability across the settle window is actionable.
 * Speed is not judged: these GPUs idle at Gen1 by design.
 */
static int nv_rebar_link_state(struct pci_dev *gpu, bool settle)
{
    struct pci_dev *up = gpu->bus ? gpu->bus->self : NULL;
    int gp = pci_find_capability(gpu, PCI_CAP_ID_EXP);
    int up_pos = up ? pci_find_capability(up, PCI_CAP_ID_EXP) : 0;
    u32 gcap = 0, gsta = 0, ucap = 0;
    u32 want_wid;
    int t, tries = settle ? 8 : 1;

    if (!gp)
        return 1;                     /* nothing to demand */
    pci_read_config_dword(gpu, gp + PCI_EXP_LNKCAP, &gcap);
    want_wid = (gcap & PCI_EXP_LNKCAP_MLW) >> 4;
    if (up_pos) {
        pci_read_config_dword(up, up_pos + PCI_EXP_LNKCAP, &ucap);
        want_wid = min_t(u32, want_wid, (ucap & PCI_EXP_LNKCAP_MLW) >> 4);
    }
    if (want_wid == 0)
        return 1;

    for (t = 0; t < tries; t++) {
        pci_read_config_dword(gpu, gp + PCI_EXP_LNKSTA, &gsta);
        if ((gsta & PCI_EXP_LNKSTA_NLW) != 0)
            break;
        msleep(2000);
    }
    if ((gsta & PCI_EXP_LNKSTA_NLW) == 0)
        return -1;                    /* unresponsive: hands off */

    return (((gsta & PCI_EXP_LNKSTA_NLW) >> 4) >= want_wid) ? 1 : 0;
}

static void nv_rebar_links_heal(struct nv_rebar_plan *plan, int nplan)
{
    int i;

    for (i = 0; i < nplan; i++) {
        int round;

        for (round = 0; round < 4; round++) {
            struct pci_dev *gpu = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);
            struct pci_dev *up;
            int bpos;

            if (gpu == NULL)
                break;
            {
                int st = nv_rebar_link_state(gpu, true);

                if (st != 0) {        /* full OR unreadable: hands off */
                    if (st < 0)
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %s link state unverified (config unresponsive) - not touching it.\n",
                            pci_name(gpu));
                    pci_dev_put(gpu);
                    break;
                }
                if (!nv_rebar_bar_placed(gpu, NV_GPU_BAR1)) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s degraded link AND unplaced BAR1 - placement is not this gate's job, leaving for the operator.\n",
                        pci_name(gpu));
                    pci_dev_put(gpu);
                    break;
                }
            }
            up = gpu->bus && gpu->bus->self ?
                     pci_dev_get(gpu->bus->self) : NULL;
            bpos = up ? pci_find_capability(up, PCI_CAP_ID_EXP) : 0;
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s link degraded (round %d)%s - SBR + re-enumeration.\n",
                pci_name(gpu), round + 1,
                bpos ? "" : " (no bridge to reset)");
            if (!bpos) {
                pci_dev_put(gpu);
                if (up)
                    pci_dev_put(up);
                break;
            }
            {
                struct pci_bus *leaf = gpu->bus;
                u16 bc = 0;

                pci_stop_and_remove_bus_device(gpu);

                pci_read_config_word(up, PCI_BRIDGE_CONTROL, &bc);
                pci_write_config_word(up, PCI_BRIDGE_CONTROL,
                                      bc | 0x0040); /* Secondary Bus Reset */
                msleep(250);
                pci_write_config_word(up, PCI_BRIDGE_CONTROL, bc);
                msleep(1500);

                {
                    int t;

                    for (t = 0; t < 10; t++) {
                        struct pci_dev *q;

                        pci_rescan_bus(leaf);
                        msleep(1500);
                        q = pci_get_domain_bus_and_slot(plan[i].domain,
                                                        plan[i].bus,
                                                        plan[i].devfn);
                        if (q != NULL) {
                            bool ok = (nv_rebar_link_state(q, false) == 1);
                            bool placed =
                                pci_resource_start(q, NV_GPU_BAR1) != 0;

                            pci_dev_put(q);
                            if (ok && placed)
                                break;
                        }
                        msleep(1500);
                    }
                }
            }
            pci_dev_put(up);
        }

        {
            struct pci_dev *gpu = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);

            if (gpu != NULL) {
                int st = nv_rebar_link_state(gpu, true);

                if (st == 0)
                    nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: WARNING - %s link STILL DEGRADED at pass end; binding this GPU will likely fail RM init. A power cycle resets the switch ports.\n",
                    pci_name(gpu));
                else if (st < 0)
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s link state UNVERIFIED at pass end (config unresponsive).\n",
                        pci_name(gpu));
                else
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s link healthy at pass end.\n",
                        pci_name(gpu));
                pci_dev_put(gpu);
            }
        }
    }
}

static void nv_resize_bars_before_bind(void)
{
    static struct nv_rebar_plan plan[NV_MAX_REBAR_PLAN];
    static struct nv_rebar_pm_ref pm_refs[NV_MAX_REBAR_PLAN *
                                          NV_REBAR_MAX_CHAIN];
    int nrefs = 0;
    struct pci_dev *dev = NULL;
    unsigned int domain;
    int nplan = 0;
    int i, j;
    int pverdict;
    bool abort = false;
    bool any_program = false;

    if (NVreg_EnableResizableBar == 0)
        return;

    for_each_pci_dev(dev) {
        unsigned long sizes;
        u32 target_mb = 0;
        NvBool found = NV_FALSE;
        int want_exp, cur_ctrl_exp, k;
        bool need_program;

        if (!nv_is_display_endpoint(dev))
            continue;

        if (nv_get_resizable_bar_target_mb(dev, &target_mb, &found) !=
            NV_OK) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: %s: invalid ResizableBarTargetMB entry; leaving "
                "BAR1 unchanged.\n", pci_name(dev));
            continue;
        }
        if (!found) {
            /* M15 #7: no manifest target for this row - plan it on the
             * declared desirable default (ceiling- and table-capped). */
            u64 der = nv_rebar_derived_target(dev);

            if (der == 0)
                continue;
            target_mb = (u32)(der >> 20);
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s row default target %uM (no manifest target)\n",
                pci_name(dev), target_mb);
        }

        /*
         * M15 #6 (planner view): the ceiling caps the ROW TARGET, the
         * same graceful step-down as the probe-time consumer (the
         * want_exp scan below then selects the largest supported size
         * under it).  A smaller planned BAR is the conservative
         * direction of placement, so capping rows cannot create the
         * aliasing class it is meant to prevent.
         */
        {
            u64 ceil = nv_rebar_fabric_ceiling(dev);

            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: fabric-ceiling: %s row ceiling %lluM target %uM would-cap=%s\n",
                pci_name(dev), ceil >> 20, target_mb,
                ((ceil != 0) && ((u64)target_mb << 20) > ceil)
                    ? "yes" : "no");

            if ((ceil != 0) && (((u64)target_mb << 20) > ceil)) {
                target_mb = (u32)(ceil >> 20);
                if (target_mb == 0)
                    continue;   /* below every plannable size */
            }
        }

        sizes = pci_rebar_get_possible_sizes(dev, NV_GPU_BAR1);
        if (sizes == 0)
            continue;

        want_exp = -1;
        for (k = fls(sizes) - 1; k >= 0; k--) {
            if (test_bit(k, &sizes) &&
                pci_rebar_size_to_bytes(k) <= ((u64)target_mb << 20)) {
                want_exp = k;
                break;
            }
        }
        if (want_exp < 0)
            continue;

        if (dev->driver != NULL) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: %s already bound to %s; leaving BAR1 unchanged.\n",
                pci_name(dev), dev->driver->name);
            continue;
        }

        /*
         * Two distinct needs: the ctrl register must move to the target
         * (needs re-enumeration to take effect), or the device is at
         * target but its BARs are not fully/correctly placed (needs
         * only the window-repair + endpoint re-placement pass).
         *
         * The ctrl comparison drives the decision, NOT the placed
         * resource: this box's BIOS caches the last ctrl values in
         * NVRAM and restores them at POST, so boots can come up with
         * BARs ABOVE the manifest target (observed: 256M/128M/128M
         * cached after a resize session, which starved the fourth
         * GPU's BAR1 to unassigned during boot enumeration).  Moving
         * ctrl DOWN is the same resize flow as moving it up, and it
         * shrinks total demand, so placement can only get easier.
         */
        cur_ctrl_exp = nv_rebar_current_ctrl_exp(dev);
        if (cur_ctrl_exp < 0)
            continue;
        need_program = (cur_ctrl_exp != want_exp);
        if (!need_program && nv_rebar_geometry_ok(dev, want_exp))
            continue;

        if (nplan == NV_MAX_REBAR_PLAN) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: too many BAR1 resize targets; the remainder keep "
                "their current geometry.\n");
            pci_dev_put(dev);
            break;
        }

        nv_printf(NV_DBG_ERRORS,
            "NVRM: %s: BAR1 %lldM, ctrl %s target, planned -> %lldM (manifest target %uM)%s.\n",
            pci_name(dev),
            (u64)pci_resource_len(dev, NV_GPU_BAR1) >> 20,
            (cur_ctrl_exp == want_exp) ? "at" :
                (cur_ctrl_exp < want_exp) ? "below" : "above",
            pci_rebar_size_to_bytes(want_exp) >> 20, target_mb,
            need_program ? "" : "; placement repair only");

        plan[nplan].dev          = pci_dev_get(dev);
        plan[nplan].domain       = pci_domain_nr(dev->bus);
        plan[nplan].bus          = dev->bus->number;
        plan[nplan].devfn        = dev->devfn;
        {
            struct pci_dev *rp_i, *head_i, *dsp_i;

            plan[nplan].dsp_valid = nv_rebar_chain_of(dev, &rp_i, &head_i,
                                                      &dsp_i);
            if (plan[nplan].dsp_valid) {
                plan[nplan].dsp_bus   = dsp_i->bus->number;
                plan[nplan].dsp_devfn = dsp_i->devfn;
            }
        }
        plan[nplan].size_exp     = want_exp;
        plan[nplan].need_program = need_program;
        any_program = any_program || need_program;
        nplan++;
    }

    if (nplan == 0)
        return;

    domain = plan[0].domain;

    /*
     * Capture each endpoint's trusted BAR footprint while the tree is
     * still the one BIOS built: records complete, everything placed.
     * Everything downstream (repair sizing, placement verification,
     * surgical revert) derives from these numbers, because a
     * post-rescan scan of a flaky device records its BARs as absent
     * and both the kernel allocator and our own sizing then starve
     * them (0c: "verified 128M" with an unplaced BAR0).
     */
    for (i = 0; i < nplan; i++) {
        struct pci_dev *gpu = plan[i].dev;
        unsigned int slot = PCI_SLOT(gpu->devfn);
        int fn;

        memset(&plan[i].boot_ep, 0, sizeof(plan[i].boot_ep));
        memset(plan[i].bar_sz, 0, sizeof(plan[i].bar_sz));
        plan[i].boot_ep.leaf = gpu->bus->self;
        plan[i].boot_bar1_sz = pci_resource_len(gpu, NV_GPU_BAR1);

        for (fn = 0; fn <= 7; fn++) {
            struct pci_dev *dev = pci_get_slot(gpu->bus,
                                               PCI_DEVFN(slot, fn));
            bool skip_next = false;
            int k;

            if (dev == NULL)
                continue;

            for (k = 0; k < PCI_STD_NUM_BARS; k++) {
                u32 lo;
                u64 sz;

                if (skip_next) {
                    skip_next = false;
                    continue;
                }
                pci_read_config_dword(dev, PCI_BASE_ADDRESS_0 + 4 * k,
                                      &lo);
                if (lo == 0 || lo == 0xffffffff)
                    continue;      /* absent or stuck: boot record wins */
                skip_next = !(lo & 0x1) && ((lo & 0x6) == 0x4);
                if (lo & 0x1)      /* I/O BAR: always fits */
                    continue;
                sz = nv_rebar_bar_size(dev, k,
                                       PCI_BASE_ADDRESS_0 + 4 * k,
                                       dev->dev.driver == NULL);
                if (sz == 0)
                    continue;
                sz = max(sz, (u64)NV_REBAR_MB);
                if (fn == PCI_FUNC(gpu->devfn))
                    plan[i].bar_sz[k] = sz;
                if ((lo & 0x6) == 0x4 && (lo & 0x8)) {
                    plan[i].boot_ep.need64 += sz;
                    plan[i].boot_ep.align64 =
                        max(plan[i].boot_ep.align64, sz);
                } else {
                    plan[i].boot_ep.need32 += sz;
                    plan[i].boot_ep.align32 =
                        max(plan[i].boot_ep.align32, sz);
                }
            }
            {
                u64 sz = nv_rebar_bar_size(dev, PCI_ROM_RESOURCE,
                                           PCI_ROM_ADDRESS,
                                           dev->dev.driver == NULL);

                if (sz != 0) {
                    plan[i].boot_ep.need32 += max(sz, (u64)NV_REBAR_MB);
                    plan[i].boot_ep.align32 =
                        max(plan[i].boot_ep.align32,
                            (u64)NV_REBAR_MB);
                }
            }
            pci_dev_put(dev);
        }

        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: %s boot footprint pref=%llx/%llx mem=%llx/%llx "
            "BAR1=%llx\n", pci_name(gpu),
            plan[i].boot_ep.need64, plan[i].boot_ep.align64,
            plan[i].boot_ep.need32, plan[i].boot_ep.align32,
            plan[i].boot_bar1_sz);
    }

    /*
     * M7: compute the one-shot global layout from the tree exactly as
     * found.  Always printed (cheap, and every armed boot gains an
     * audit line diffable against the geometry it produced); with
     * nv_rebar_planner_dryrun=1 the pass STOPS here - before the
     * audio notifier, before any ctrl write - so a manifest/topology
     * question can be answered on a live tree without risk.
     *
     * M7.2: with nv_rebar_planner_gate=1 (default) the verdict binds.
     * A REFUSE here means the packer cannot fit this manifest on this
     * tree even with every plan-owned resource freed for movement -
     * no sequential path can do better - so the pass ends exactly as
     * the dry-run does, before the notifier and before its first
     * write.  The module still loads; devices keep entry geometry;
     * downstream attestation is what raises the alarm.
     */
    pverdict = nv_rebar_planner_show(plan, nplan);
    if (nv_rebar_planner_dryrun) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner dry-run: pass ended inertly, nothing touched.\n");
        nv_rebar_plan_cleanup(plan, nplan);
        return;
    }
    if (nv_rebar_planner_gate && (pverdict != 0)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: rebar: planner gate: REFUSED (verdict %d) - pass aborted before any mutation, GPUs stay at entry geometry.\n",
            pverdict);
        nv_rebar_plan_cleanup(plan, nplan);
        return;
    }

    /*
     * M7.3: hold the whole plan chain awake (endpoints + ancestors)
     * before anything is touched.  With runtime-PM in charge and the
     * GPUs still unbound, the pcieport driver suspends the switch
     * DSPs while we plan: the branch links go lane-off and every
     * later link-state judgment is made against a fabric the kernel
     * itself put to sleep (M7.3-v1: settled (0/2 up) on every recent
     * boot).  Released at each pass exit below.
     */
    nv_rebar_pm_hold(plan, nplan, pm_refs, ARRAY_SIZE(pm_refs), &nrefs);

    /*
     * Nothing may hold a driver on the GPUs' MMIO for the rest of this
     * pass: rescans re-create the audio functions, snd_hda would bind
     * them (async), and window moves would blind its codec polls - a
     * dead azx poll held a lock and hard-lockup'ed this box once.  The
     * notifier stamped below bans every multimedia function under our
     * leaf bridges at device_add (driver_override matches no driver),
     * so nothing can bind for the rest of the pass; functions already
     * bound at pass entry (only possible if coldplug beat the driver's
     * own load) leave with their DSP via the kernel's child teardown.
     */
    g_nv_rebar_nleaf = 0;
    for (i = 0; (i < nplan) && (g_nv_rebar_nleaf < NV_MAX_REBAR_PLAN); i++) {
        struct pci_dev *leaf = plan[i].dev->bus->self;

        if (leaf == NULL)
            continue;
        g_nv_rebar_leaf[g_nv_rebar_nleaf].domain =
            pci_domain_nr(leaf->bus);
        g_nv_rebar_leaf[g_nv_rebar_nleaf].bus = leaf->bus->number;
        g_nv_rebar_leaf[g_nv_rebar_nleaf].devfn = leaf->devfn;
        g_nv_rebar_nleaf++;
    }
    bus_register_notifier(&pci_bus_type, &nv_rebar_audio_nb);

    /*
     * Root-bus surgery is only justified when a ReBAR ctrl must move:
     * the device has to re-report its new size somewhere to be placed.
     * When every target device already reports the target size and
     * only placement is incomplete, the targeted window-repair and
     * endpoint re-placement pass is sufficient and no bridge beyond the
     * affected endpoint is disturbed.
     */
    if (!any_program) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: BAR1 geometry repair only (no ReBAR "
            "reprogramming needed).\n");
        nv_rebar_verify_and_repair(plan, nplan, domain);
        bus_unregister_notifier(&pci_bus_type, &nv_rebar_audio_nb);
        nv_rebar_pm_release(pm_refs, nrefs);
        nv_rebar_plan_cleanup(plan, nplan);
        return;
    }

    /* Collect ancestor bridges up to the bus-0 root ports. */
    for (i = 0; any_program && (i < nplan) && !abort; i++) {
        struct pci_dev *up = pci_upstream_bridge(plan[i].dev);

        while (up != NULL) {
            for (j = 0; j < g_nv_rebar_nbridges; j++) {
                if (g_nv_rebar_bridges[j] == up)
                    break;
            }
            if (j == g_nv_rebar_nbridges) {
                if (g_nv_rebar_nbridges == NV_MAX_REBAR_BRIDGES) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: BAR1 resize aborted: too many bridges in "
                        "the removal path.\n");
                    abort = true;
                    break;
                }
                g_nv_rebar_bridges[g_nv_rebar_nbridges] =
                                                        pci_dev_get(up);
                g_nv_rebar_brid_id[g_nv_rebar_nbridges].domain =
                    pci_domain_nr(up->bus);
                g_nv_rebar_brid_id[g_nv_rebar_nbridges].bus =
                    up->bus->number;
                g_nv_rebar_brid_id[g_nv_rebar_nbridges].parent_bus =
                    (up->bus->parent != NULL)
                        ? (s16)up->bus->parent->number : (s16)-1;
                g_nv_rebar_brid_id[g_nv_rebar_nbridges].devfn = up->devfn;
                g_nv_rebar_nbridges++;
            }
            up = pci_upstream_bridge(up);
        }
    }

    /*
     * Every device inside the removal set must satisfy the state-safety
     * rule (see nv_rebar_device_allowed); the bridges being removed
     * themselves are exempt because a PCIe switch upstream of the GPUs
     * need not be an NVIDIA part, and removing a bridge is what takes its
     * subtree.
     */
    if (any_program && !abort) {
        for_each_pci_dev(dev) {
            bool inRemovalSet = false;

            for (j = 0; j < g_nv_rebar_nbridges; j++) {
                if (g_nv_rebar_bridges[j] == dev)
                    inRemovalSet = true;
            }
            if (inRemovalSet || nv_rebar_device_allowed(dev))
                continue;

            if (nv_under_rebar_bridges(dev)) {
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: BAR1 resize aborted: non-NVIDIA device %s (%04x) "
                    "under a bridge in the removal path; all BARs left "
                    "unchanged.\n",
                    pci_name(dev), dev->vendor);
                abort = true;
                pci_dev_put(dev);
                break;
            }
        }
    }

    /*
     * Wake, hold memory decode off, and program the target sizes.  A
     * failed program aborts with every programmed ctrl restored, so the
     * devices keep reporting the old placement.
     */
    if (any_program && !abort) {
        for (i = 0; i < nplan; i++) {
            nv_rebar_wake(plan[i].dev);

            /*
             * Liveness gate, BEFORE any mutation of this pass: a
             * target that answers no config read at all (D3cold, slot
             * powered off) must not proceed into program, removal or
             * rescan.  Attempt #17 entered on a warm reboot from a
             * capture kernel with every GPU parked unreachable; the
             * pass tore down all four chains anyway, the rescan found
             * nothing to bring back, RM init failed, and the 01:00.0
             * subtree never re-enumerated - the box had to be cold
             * power-cycled.  An unreachable device is a whole-pass
             * inert abort: nothing has been written to config yet at
             * this point, so the tree is left exactly as found.
             * Transient read flakes (this hardware does produce them
             * during rescan) get retries before being called dead.
             */
            {
                u32 ven = ~0u;
                int t;

                for (t = 0; t < 3; t++) {
                    if (pci_read_config_dword(plan[i].dev, PCI_VENDOR_ID,
                                              &ven) == 0 &&
                        ven != (u32) ~0 && ven != 0)
                        break;
                    msleep(100);
                }
                if (t == 3) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: %s: unreachable at resize entry "
                        "(config reads fail); aborting pass inertly, "
                        "no device will be removed.\n",
                        pci_name(plan[i].dev));
                    abort = true;
                    break;
                }
            }
        }
        msleep(150);

        /* Skipped entirely when the liveness gate above aborted the
         * pass: nothing beyond wake has touched config in that case. */
        for (i = 0; i < nplan && !abort; i++) {
            struct pci_dev *pdev = plan[i].dev;
            u16 cmd;

            pci_read_config_word(pdev, PCI_COMMAND, &cmd);
            plan[i].saved_cmd = cmd;
            plan[i].cmd_saved = true;
            pci_write_config_word(pdev, PCI_COMMAND,
                                  cmd & ~PCI_COMMAND_MEMORY);

            /* Capture the pre-resize ctrl (and its offset) for every
             * planned device so a later rollback has its value. */
            plan[i].rebar_off = nv_rebar_find_bar1_ctrl(pdev);
            plan[i].old_ctrl = 0;
            if (plan[i].rebar_off >= 0)
                pci_read_config_dword(pdev, plan[i].rebar_off,
                                      &plan[i].old_ctrl);

            if (plan[i].need_program &&
                nv_rebar_program_size(pdev, plan[i].size_exp,
                                      NULL, NULL) != 0) {
                int cur_exp = pci_rebar_bytes_to_size(plan[i].boot_bar1_sz);

                /*
                 * This device will not take a new size - demote its
                 * target to the boot-captured one and carry on.  A
                 * whole-pass abort used to strand the UNRESIZED
                 * devices: RM's own ReBAR (EnableResizableBar) then
                 * resized whatever its allocator liked into
                 * boot-sized windows, failed mid-flight, and left
                 * GPUs with no BAR1 at all (attempt #10: 08/0c dead).
                 * A mixed pass is a valid outcome; a half-RM'd tree
                 * is not.
                 */
                if (cur_exp < 0)
                    cur_exp = (int)((plan[i].old_ctrl >> 8) & 0x3f);

                nv_printf(NV_DBG_ERRORS,
                    "NVRM: %s: ReBAR programming failed; pass continues "
                    "with this device at its current size.\n",
                    pci_name(pdev));
                plan[i].need_program = false;
                plan[i].size_exp = cur_exp;
                continue;
            }
            plan[i].ctrl_saved = plan[i].need_program;
        }

        if (abort) {
            /* Inert abort: undo ctrl writes and restore memory decode. */
            for (i = 0; i < nplan; i++) {
                if (plan[i].ctrl_saved && plan[i].rebar_off >= 0) {
                    pci_cfg_access_lock(plan[i].dev);
                    pci_write_config_dword(plan[i].dev, plan[i].rebar_off,
                                           plan[i].old_ctrl);
                    pci_cfg_access_unlock(plan[i].dev);
                    plan[i].ctrl_saved = false;
                }
                if (plan[i].cmd_saved) {
                    pci_write_config_word(plan[i].dev, PCI_COMMAND,
                                          plan[i].saved_cmd);
                    plan[i].cmd_saved = false;
                }
            }
        }
    }

    if (!abort && any_program) {
        g_nv_rebar_snatch_plan = plan;
        if (!nv_rebar_branch_grow(plan, nplan))
            nv_rebar_staged_rescan(domain, nplan);
    }

    /*
     * Verify placement/liveness and repair bridge chains where the
     * kernel's rescan under-sized nested windows (the rebar_v25
     * stage; this also realigns any ReBAR ctrl left disagreeing
     * with its placement).  Runs for repair-only plans as well.
     */
    if (!abort) {
        bool geom_ok = nv_rebar_verify_and_repair(plan, nplan, domain);

        /*
         * Fail closed, surgically.  The old response to an incomplete
         * pass was a second full staged re-enumeration back to the
         * previous geometry; on this box that second pass was less
         * predictable than the first and left every GPU unable to
         * decode anything.  Undo only the devices that failed: restore
         * their ctrl and re-place them inside the (still larger)
         * windows.  A tree where some GPUs kept the new size and one
         * reverted is a fully consistent topology - every BAR placed,
         * every ctrl matching its placement, one window layout.
         * Devices that never came back are left out of the tree; RM
         * simply will not see them until the next re-enumeration.
         */
        if (!geom_ok) {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: BAR1 resize incomplete; reverting failed devices "
                "to their previous BAR1 size (verified devices keep the "
                "new geometry).\n");

            pci_lock_rescan_remove();
            for (i = 0; i < nplan; i++) {
                struct pci_dev *fresh;

                fresh = pci_get_domain_bus_and_slot(plan[i].domain,
                                                    plan[i].bus,
                                                    plan[i].devfn);
                if (fresh == NULL) {
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %04x:%02x:%02x.%x never came back "
                        "from the pass; leaving it out of the tree.\n",
                        plan[i].domain, plan[i].bus,
                        PCI_SLOT(plan[i].devfn),
                        PCI_FUNC(plan[i].devfn));
                    continue;
                }
                if (nv_rebar_geometry_ok(fresh, plan[i].size_exp) &&
                    nv_rebar_all_decoded_bars_placed(fresh, &plan[i])) {
                    pci_dev_put(fresh);
                    continue;
                }
                /*
                 * Revert = ctrl write + re-place, and a ctrl write
                 * invalidates the BAR contents: the device MUST end up
                 * re-placed into windows that provably fit the new
                 * footprint.  Attempt #25 proved why the old order
                 * ("write ctrl, try windows, `re-placing anyway'") is
                 * fatal: a BAR re-sized with no covering window
                 * aliases the fabric and took every GPU off the bus
                 * plus the onboard NIC with it.  So: repair the chain
                 * for the reverted footprint FIRST and only pull the
                 * ctrl trigger on success; if even that fails, give
                 * the device its minimum supported BAR1 (a tiny
                 * placement any tree can host) and repair for THAT;
                 * if even that fails, the device stays exactly as the
                 * failed attempt left it - dead, but harmless.
                 */
                bool revert_ok = false;
                int rev_exp = (int)((plan[i].old_ctrl >> 8) & 0x3f);

                if (nv_rebar_config_alive(fresh)) {
                    struct nv_rebar_ep ep;
                    u64 rev_sz = pci_rebar_size_to_bytes(rev_exp);
                    int try;

                    /* a flaky ctrl read must not shrink the ask */
                    if (rev_sz < SZ_1M)
                        rev_sz = plan[i].boot_bar1_sz;

                    for (try = 0; try < 2; try++) {
                        u64 ask = try ? SZ_16M : rev_sz;

                        if (try && ask >= rev_sz)
                            break;      /* min is not smaller: done */
                        ep = plan[i].boot_ep;
                        if (ep.need64 >= plan[i].boot_bar1_sz)
                            ep.need64 -= plan[i].boot_bar1_sz;
                        ep.need64 += ask;
                        ep.align64 = max((u64)SZ_1M,
                                     try ? (u64)SZ_16M : rev_sz);

                        nv_rebar_collect_occupied(domain);
                        if (nv_rebar_repair_one(fresh, &ep) == 0) {
                            rev_exp = try ? 4 : rev_exp;  /* 4 = 16M */
                            revert_ok = true;
                            break;
                        }
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %s revert-time windows cannot fit %lldM yet.\n",
                            pci_name(fresh), ask >> 20);
                    }
                    if (!revert_ok)
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %s cannot host ANY reverted size - leaving it untouched (no blind re-place).\n",
                            pci_name(fresh));
                } else {
                    revert_ok = true;   /* dead config: ctrl write is a no-op anyway */
                }

                if (revert_ok && plan[i].ctrl_saved) {
                    pci_cfg_access_lock(fresh);
                    pci_write_config_dword(fresh, plan[i].rebar_off,
                                           (plan[i].old_ctrl & ~0x3f00) |
                                           (rev_exp << 8));
                    pci_cfg_access_unlock(fresh);
                    plan[i].ctrl_saved = false;
                    msleep(20);
                    if (plan[i].cmd_saved) {
                        pci_write_config_word(fresh, PCI_COMMAND,
                                              plan[i].saved_cmd);
                        plan[i].cmd_saved = false;
                    }
                    /*
                     * NO re-stage (boot-16 law): both deferred GPUs
                     * were lost to THIS re-stage - an SBR laid on
                     * links already revived from the repack's reset,
                     * ~130 s apart: the second SBR of the load never
                     * retrains (absent after 8 rounds both times),
                     * and the out-of-band presence rescan that
                     * resurrected them produced the dirty-bind
                     * garbage.  Revert is a config-space act: ctrl
                     * restored above, geometry left as found.  A
                     * device that cannot reach its reverted
                     * placement fails its row closed.
                     */
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: %s reverted to %lldM without re-stage (link law).\n",
                        pci_name(fresh),
                        (u64)pci_rebar_size_to_bytes(rev_exp) >> 20);
                }
                pci_dev_put(fresh);
            }

            /*
             * Fail-closed invariant: every planned device must be
             * PRESENT in the tree at the end of the pass, whatever
             * geometry it landed at.  Boot-6: the verify-stage repack
             * tore the endpoints down and failed to re-add them, and
             * the "leave it out of the tree" policy above - written
             * when a later re-enumeration was the recovery - left the
             * machine GPU-less for good (nvidia init -ENODEV, no
             * driver, no console).  The proven re-enumeration lever
             * is remove-DSP + rescan-its-bus; DSP identities were
             * captured into the plans at pass entry precisely for
             * this moment, when the plan devices are gone.
             */
            {
                int round, any_absent = 1;

                for (round = 0; round < 3 && any_absent; round++) {
                    any_absent = 0;
                    for (i = 0; i < nplan; i++) {
                        struct pci_dev *q, *d;
                        struct pci_bus *b;

                        q = pci_get_domain_bus_and_slot(plan[i].domain,
                                                        plan[i].bus,
                                                        plan[i].devfn);
                        if (q) {
                            pci_dev_put(q);
                            continue;
                        }
                        any_absent = 1;
                        nv_printf(NV_DBG_ERRORS,
                            "NVRM: rebar: %04x:%02x:%02x.%x absent at pass end - forcing re-enumeration (round %d).\n",
                            plan[i].domain, plan[i].bus,
                            PCI_SLOT(plan[i].devfn),
                            PCI_FUNC(plan[i].devfn), round + 1);
                        /*
                         * Graduated levers (boot-12 law): the lever
                         * must be the SMALLEST bridge that can bring
                         * the device back.  Removing the branch DSP
                         * (02:08) triggered a kernel re-allocation of
                         * the WHOLE chain that un-placed the verified
                         * 05 BAR1 - collateral nobody else had
                         * touched.  Round 0: rescan the leaf bus in
                         * place.  Round 1+: remove the device's own
                         * slot-parent bridge (bus->self - one GPU per
                         * slot on this fabric) and rescan its bus;
                         * window churn stays inside that slot.
                         * Last resort: the legacy chain-DSP lever.
                         */
                        b = pci_find_bus(plan[i].domain, plan[i].bus);
                        if (round == 0) {
                            if (b != NULL) {
                                nv_printf(NV_DBG_ERRORS,
                                    "NVRM: rebar: presence restore: rescanning bus %02x in place.\n",
                                    b->number);
                                pci_rescan_bus(b);
                                msleep(1500);
                            }
                            continue;
                        }
                        d = (b != NULL && b->self != NULL) ?
                                pci_dev_get(b->self) : NULL;
                        if (d != NULL) {
                            struct pci_bus *pb = d->bus;

                            if (nv_rebar_churned_under(plan, nplan,
                                                       d)) {
                                /* Removing the slot parent drops the
                                 * link AGAIN - the second generation
                                 * is precisely the 0xabcdabdd /
                                 * device-lost mechanism of boots
                                 * 13-17.  Absent means absent. */
                                nv_printf(NV_DBG_ERRORS,
                                    "NVRM: rebar: presence restore: slot-parent lever REFUSED for %04x:%02x:%02x.%x - its single link generation is spent (link-death law): device stays out.\n",
                                    plan[i].domain, plan[i].bus,
                                    PCI_SLOT(plan[i].devfn),
                                    PCI_FUNC(plan[i].devfn));
                                pci_dev_put(d);
                                continue;
                            }
                            nv_rebar_churn_under(plan, nplan, d);
                            nv_printf(NV_DBG_ERRORS,
                                "NVRM: rebar: presence restore: removing slot parent %s (round %d).\n",
                                pci_name(d), round + 1);
                            nv_rebar_unpin_under_bridge(d);
                            pci_stop_and_remove_bus_device(d);
                            pci_dev_put(d);
                            msleep(3000);
                            pci_rescan_bus(pb);
                            msleep(1500);
                            continue;
                        }
                        /*
                         * NO chain-level lever (boot-12/13/14 law):
                         * removing the branch DSP (02:08) made the
                         * kernel re-add the whole subtree with a
                         * fresh window repack every single time -
                         * stomping the verified siblings' slots (the
                         * 4200000000 aliases) and un-placing verified
                         * BAR1s - and it never once brought back a
                         * device the slot-parent lever had failed.
                         * A device that stays absent stays absent:
                         * the pass fails closed around it.
                         */
                        if (round >= 1 && b == NULL)
                            nv_printf(NV_DBG_ERRORS,
                                "NVRM: rebar: presence restore: bus %02x released - no chain-level lever (law): device stays out, pass fails closed.\n",
                                plan[i].bus);
                    }
                    if (any_absent)
                        msleep(2000);
                }
                if (any_absent)
                    nv_printf(NV_DBG_ERRORS,
                        "NVRM: rebar: WARNING - planned devices still absent after presence recovery; box needs a reboot before further passes.\n");
            }
            pci_unlock_rescan_remove();

            /* Report the end state; no further window surgery. */
            for (i = 0; i < nplan; i++) {
                struct pci_dev *fresh;

                fresh = pci_get_domain_bus_and_slot(plan[i].domain,
                                                    plan[i].bus,
                                                    plan[i].devfn);
                if (fresh == NULL)
                    continue;
                nv_printf(NV_DBG_ERRORS,
                    "NVRM: rebar: %s final BAR1 %lldM (%s target %lldM).\n",
                    pci_name(fresh),
                    (u64)pci_resource_len(fresh, NV_GPU_BAR1) >> 20,
                    nv_rebar_geometry_ok(fresh, plan[i].size_exp) ?
                    "at" : "below",
                    pci_rebar_size_to_bytes(plan[i].size_exp) >> 20);
                pci_dev_put(fresh);
            }
        }
    }

    /* Link-quality heal gate before hand-off: bind follows this return
     * immediately, and a CONFIRMED width-degraded link passes every
     * resource audit yet can fail RM init (boot-7b).  Boot-8 law: the
     * gate may only act when the pass ENDED fully good.  A pass that
     * went through revert is still shaking its fabric; its end state
     * is the best this boot will get; and heal firing there - on
     * mid-retrain LnkSta reads of zero - SBR'd a perfect four-GPUs-
     * at-target end state into unplaced rubble (insmod ENODEV).  The
     * state reader itself now treats unreadable as hands-off too. */
    if (!abort) {
        bool end_all_good = true;

        for (i = 0; i < nplan; i++) {
            struct pci_dev *fresh = pci_get_domain_bus_and_slot(
                                        plan[i].domain, plan[i].bus,
                                        plan[i].devfn);

            if (fresh == NULL ||
                !nv_rebar_geometry_ok(fresh, plan[i].size_exp) ||
                !nv_rebar_all_decoded_bars_placed(fresh, &plan[i]))
                end_all_good = false;
            if (fresh != NULL)
                pci_dev_put(fresh);
        }
        if (end_all_good) {
            pci_lock_rescan_remove();
            nv_rebar_links_heal(plan, nplan);
            pci_unlock_rescan_remove();
        } else {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: end state incomplete - link heal gate SKIPPED (reverted tree stays untouched).\n");
        }
    }

    /*
     * Hand-off guarantee: the kernel's device-stop path leaves GPUs we
     * never re-probed sitting in D3hot, and RM's probe reads BAR0 MMIO
     * immediately - one ffffffff word fails its init, and module init
     * unwinds the driver entirely (attempt #16).  Make sure every
     * planned function is in D0 and settled before we return.
     */
    for (i = 0; i < nplan; i++)
        nv_rebar_wake(plan[i].dev);
    msleep(150);

    /*
     * FINAL AUTHORITY (arm47b/#47c post-mortem).  The kernel finishes
     * re-attaching the bridge chain ASYNCHRONOUSLY: the last bridge
     * window write has been observed landing ~200ms AFTER our final
     * verify line, and that late subtree repack re-sized the 02:04
     * chain window OVER the healthy GPU's placed 8G BAR1 - the 08 BAR1
     * then failed to re-assign (resource zero, BAR register left
     * pointing inside 05's range = live decode collision), RM probed
     * GPU1 through the collision, read garbage, and the box ended on
     * aliased geometry with one GPU dead.  Nothing may outrank the
     * module's layout: let the churn settle, audit the true end state,
     * and re-place endpoints the kernel orphaned - chain-window repair
     * under the occupancy view first, then endpoint re-placement.  No
     * ctrl change, no bridge removal, bounded retries.
     */
    msleep(3000);
    pci_lock_rescan_remove();
    for (i = 0; i < nplan; i++) {
        int try;

        for (try = 0; try < 3; try++) {
            struct pci_dev *fresh = pci_get_domain_bus_and_slot(
                                        plan[i].domain,
                                        plan[i].bus,
                                        plan[i].devfn);
            bool bad;

            if (fresh == NULL)
                break;
            if (!nv_rebar_config_alive(fresh)) {
                pci_dev_put(fresh);
                break;      /* dead config: leave it, RM will skip it */
            }
            bad = !nv_rebar_bar_placed(fresh, NV_GPU_BAR1) ||
                  nv_rebar_aliased_bar1(fresh) ||
                  !nv_rebar_all_decoded_bars_placed(fresh, &plan[i]);
            if (!bad) {
                pci_dev_put(fresh);
                break;
            }
            /*
             * FAIL CLOSED (boot-13/14 law): this re-place ran twice
             * and produced the same corpse both times - a
             * replace_endpoint against the device's own slot bridge
             * late in the pass, whose link then never retrained
             * (05:00.0 lost for the boot, both times, the 08 bind
             * poison correlated).  Aliases are already resolved
             * without churn by nv_rebar_aliased_bar1; anything still
             * bad here simply keeps its current geometry and fails
             * its row.  The pass is judged elsewhere.
             */
            nv_printf(NV_DBG_ERRORS,
                "NVRM: rebar: %s final state bad - NOT re-placing (link-death law): row fails closed.\n",
                pci_name(fresh));
            pci_dev_put(fresh);
            break;
        }
    }
    pci_unlock_rescan_remove();

    /*
     * Manifest disarm sweep: any device this pass failed to deliver at
     * its manifest target must NOT be re-inflated toward that target by
     * nv_resize_pcie_bars() at bind time - the kernel's bind-time
     * re-assign repacks branch windows over healthy siblings on this
     * fabric (boot-4 arm47c: restored-64M 08 re-inflated to 8G at
     * udev-bind probe and aliased 05's placed BAR1).  Devices that
     * reached the target are self-exempt (probe path no-ops at equal
     * size); devices whose ctrl is unreadable (never came back) are
     * disarmed unconditionally.
     */
    for (i = 0; i < nplan; i++)
    {
        NvU32 t_mb = 0;
        NvBool t_found = NV_FALSE;
        int c_exp;

        if (nv_get_resizable_bar_target_mb(plan[i].dev, &t_mb,
                                           &t_found) != NV_OK)
            continue;
        if (!t_found) {
            /* M15 #7: default-target rows are held to the same
             * no-bind-time-re-inflation discipline as typed ones. */
            u64 der = nv_rebar_derived_target(plan[i].dev);

            if (der == 0)
                continue;
            t_mb = (NvU32)(der >> 20);
        }
        c_exp = nv_rebar_current_ctrl_exp(plan[i].dev);
        if (c_exp < 0 ||
            (u64)pci_rebar_size_to_bytes(c_exp) != (u64)t_mb * 1024 * 1024)
            nv_rebar_manifest_arm_disable(plan[i].dev);
    }

    bus_unregister_notifier(&pci_bus_type, &nv_rebar_audio_nb);
    nv_rebar_pm_release(pm_refs, nrefs);
    nv_rebar_plan_cleanup(plan, nplan);
}

#else /* !NV_PCI_REBAR_GET_POSSIBLE_SIZES_PRESENT || rescan symbols absent */

static void nv_resize_bars_before_bind(void)
{
}

#endif

#if defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node
/*
 * Parse the SRAT table to look for numa node associated with the GPU.
 */
static NvU32 find_gpu_numa_nodes_in_srat(nv_linux_state_t *nvl)
{
    NvU32 gi_dbdf, dev_dbdf, pxm_count = 0;
    struct acpi_table_header *table_header;
    struct acpi_subtable_header *subtable_header;
    unsigned long table_end, subtable_header_length;
    struct acpi_srat_generic_affinity *gi;
    NvU32 numa_node = NUMA_NO_NODE;

    if (NV_PCI_DEVFN(nvl->pci_dev) != 0)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: Failing to parse SRAT GI for %04x:%02x:%02x.%x "
                  "since non-zero device function is not supported.\n",
                  NV_PCI_DOMAIN_NUMBER(nvl->pci_dev), NV_PCI_BUS_NUMBER(nvl->pci_dev),
                  NV_PCI_SLOT_NUMBER(nvl->pci_dev), PCI_FUNC(nvl->pci_dev->devfn));
        return 0;
    }

    if (acpi_get_table(ACPI_SIG_SRAT, 0, &table_header)) {
        nv_printf(NV_DBG_INFO, "NVRM: Failed to parse the SRAT table.\n");
        return 0;
    }

    table_end = (unsigned long)table_header + table_header->length;
    subtable_header = (struct acpi_subtable_header *)
            ((unsigned long)table_header + sizeof(struct acpi_table_srat));
    subtable_header_length = subtable_header->length;

    dev_dbdf = NV_PCI_DOMAIN_NUMBER(nvl->pci_dev) << 16 |
               NV_PCI_BUS_NUMBER(nvl->pci_dev) << 8 |
               NV_PCI_DEVFN(nvl->pci_dev);

    /*
     * On baremetal and passthrough, there could be upto 8 generic initiators.
     * This is not a hack as a device can have any number of initiators hardware
     * supports.
     */
    while (subtable_header_length &&
           (((unsigned long)subtable_header) + subtable_header_length <= table_end)) {

        if (subtable_header->type == ACPI_SRAT_TYPE_GENERIC_AFFINITY) {
            NvU8 busAtByte2, busAtByte3;
            gi = (struct acpi_srat_generic_affinity *) subtable_header;
            busAtByte2 = gi->device_handle[2];
            busAtByte3 = gi->device_handle[3];

            // Device and function should be zero enforced by above check
            gi_dbdf = *((NvU16 *)(&gi->device_handle[0])) << 16 |
                (busAtByte2 != 0 ? busAtByte2 : busAtByte3) << 8;
            
            if (gi_dbdf == dev_dbdf) {
                numa_node = pxm_to_node(gi->proximity_domain);
                if (numa_node < MAX_NUMNODES) {
                    pxm_count++;
                    set_bit(numa_node, nvl->coherent_link_info.free_node_bitmap);
                }
                else {
                    /* We shouldn't be here. This is a mis-configuration. */
                    nv_printf(NV_DBG_INFO, "NVRM: Invalid node-id found.\n");
                    pxm_count = 0;
                    goto exit;
                }
                nv_printf(NV_DBG_INFO,
                          "NVRM: matching SRAT GI entry: 0x%x 0x%x 0x%x 0x%x  PXM: %d\n",
                          gi->device_handle[3],
                          gi->device_handle[2],
                          gi->device_handle[1],
                          gi->device_handle[0],
                          gi->proximity_domain);
                if ((busAtByte2) == 0 &&
                    (busAtByte3) != 0)
                {
                    /*
                     * TODO: Remove this WAR once Hypervisor stack is updated
                     * to fix this bug and after all CSPs have moved to using
                     * the updated Hypervisor stack with fix.
                     */
                    nv_printf(NV_DBG_WARNINGS,
                              "NVRM: PCIe bus value picked from byte 3 offset in SRAT GI entry: 0x%x 0x%x 0x%x 0x%x  PXM: %d\n"
                              "NVRM: Hypervisor stack is old and not following ACPI spec defined offset.\n"
                              "NVRM: Please consider upgrading the Hypervisor stack as this workaround will be removed in future release.\n",
                              gi->device_handle[3],
                              gi->device_handle[2],
                              gi->device_handle[1],
                              gi->device_handle[0],
                              gi->proximity_domain);
                }
            }
        }

        subtable_header = (struct acpi_subtable_header *)
                          ((unsigned long) subtable_header + subtable_header_length);
        subtable_header_length = subtable_header->length;
    }

exit:
    acpi_put_table(table_header);
    return pxm_count;
}
#endif // defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node

void
nv_init_gpu_numa_info
(
    nv_state_t *nv
)
{
#if defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node
    nv_linux_state_t *nvl = NV_GET_NVL_FROM_NV_STATE(nv);
    NvU64 pxm_start = 0;
    NvU64 pxm_count = 0;
    NvU32 gi_found = 0;
    NvU32 pxm, node;

    if (!NVCPU_IS_AARCH64)
        return;

    if (!dev_is_pci(nvl->dev))
        return;

    if (bitmap_empty(nvl->coherent_link_info.free_node_bitmap, MAX_NUMNODES))
    {
        gi_found = find_gpu_numa_nodes_in_srat(nvl);

        if (!gi_found &&
            (device_property_read_u64(nvl->dev, "nvidia,gpu-mem-pxm-start", &pxm_start) != 0 ||
             device_property_read_u64(nvl->dev, "nvidia,gpu-mem-pxm-count", &pxm_count) != 0))
        {
            NV_DEV_PRINTF(NV_DBG_SETUP, nv, "Cannot get GPU NUMA info.\n");
            return;
        }

        if (!gi_found)
        {
            for (pxm = pxm_start; pxm < (pxm_start + pxm_count); pxm++)
            {
                node = pxm_to_node(pxm);
                if (node != NUMA_NO_NODE)
                {
                    set_bit(node, nvl->coherent_link_info.free_node_bitmap);
                }
            }
        }
    }

    if (bitmap_empty(nvl->coherent_link_info.free_node_bitmap, MAX_NUMNODES))
    {
        NV_DEV_PRINTF(NV_DBG_SETUP, nv, "Cannot get GPU NUMA info.\n");
        return;
    }

    for (node = 0; (node = find_next_bit(nvl->coherent_link_info.free_node_bitmap,
                             MAX_NUMNODES, node)) != MAX_NUMNODES; node++)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "\tNVRM: GPU memory NUMA node: %u\n", node);
    }

    NV_ATOMIC_SET(nvl->numa_info.status, NV_IOCTL_NUMA_STATUS_OFFLINE);
    nvl->numa_info.use_auto_online = NV_TRUE;
    nvl->numa_info.node_id =
        find_first_bit(nvl->coherent_link_info.free_node_bitmap, MAX_NUMNODES);

    NV_DEV_PRINTF(NV_DBG_SETUP, nv, "GPU NUMA information: node id: %u\n",
                  nvl->numa_info.node_id);

    return;
#endif // defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node
    return;
}

void
nv_init_coherent_gpu_info
(
    nv_state_t *nv
)
{
#if defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node
    nv_linux_state_t *nvl = NV_GET_NVL_FROM_NV_STATE(nv);
    NvU64 pa = 0;

    if (!NVCPU_IS_AARCH64)
        return;

    if (!dev_is_pci(nvl->dev))
        return;

    if (nv->is_cxl_dev)
        goto coherent_link_info_initialized;

    if (device_property_read_u64(nvl->dev, "nvidia,gpu-mem-base-pa", &pa) == 0)
    {
        NvU64 gpu_mem_size;

        nvl->coherent_link_info.gpu_mem_pa = pa;

        if (device_property_read_u64(nvl->dev, "nvidia,gpu-mem-size", &gpu_mem_size) == 0)
        {
            nvl->coherent_link_info.gpu_mem_size = gpu_mem_size;
        }
    }
    else
    {
        unsigned int gpu_bar1_offset, gpu_bar2_offset;

        if (nv_get_hypervisor_type() == OS_HYPERVISOR_UNKNOWN)
        {
            /* Fail for the baremetal case */
            goto failed;
        }
        
        /*
         * For the virtualization usecase on SHH, the coherent GPU memory
         * PA is exposed as BAR2 to the VM and the "nvidia,gpu-mem-base-pa"
         * is not present. Set the GPU memory PA to the BAR2 start address.
         *
         * In the case of passthrough, reserved memory portion of the coherent
         * GPU memory is exposed as BAR1
         */

        /*
         * Hopper+ uses 64-bit BARs, so GPU BAR2 should be at BAR4/5 and
         * GPU BAR1 is at BAR2/3
         */
        gpu_bar1_offset = 2;
        gpu_bar2_offset = 4;

        /*
        * cannot use nv->bars[] here as it is not populated correctly if BAR1 is
        * not present but BAR2 is, even though PCIe spec allows it. Not fixing
        * nv->bars[] since this is not a valid scenario with the actual HW and
        * possible only with this host emulated BAR scenario.
        */
        if (!((NV_PCI_RESOURCE_VALID(nvl->pci_dev, gpu_bar2_offset)) &&
            (NV_PCI_RESOURCE_FLAGS(nvl->pci_dev, gpu_bar2_offset) & PCI_BASE_ADDRESS_SPACE)
            == PCI_BASE_ADDRESS_SPACE_MEMORY))
        {
            // BAR2 contains the cacheable part of the coherent FB region and must have.
            goto failed;
        }
        nvl->coherent_link_info.gpu_mem_pa =
            NV_PCI_RESOURCE_START(nvl->pci_dev, gpu_bar2_offset);

        if ((pci_devid_is_self_hosted_hopper(nv->pci_info.device_id)) &&
            (NV_PCI_RESOURCE_VALID(nvl->pci_dev, gpu_bar1_offset)) &&
            (NV_PCI_RESOURCE_FLAGS(nvl->pci_dev, gpu_bar1_offset) & PCI_BASE_ADDRESS_SPACE)
            == PCI_BASE_ADDRESS_SPACE_MEMORY)
        {
            // Present only in passthrough case for self-hosted hopper.
            nvl->coherent_link_info.rsvd_mem_pa = NV_PCI_RESOURCE_START(nvl->pci_dev, gpu_bar1_offset);

            //
            // Unset nv->bars[1] only for self-hosted Hopper as BAR1 in virtualization case
            // for hopper is used to convey RM reserved memory information and doesn't contain
            // the traditional GPU BAR2. Starting from Blackwell BAR1 will be the real BAR1.
            //
            memset(&nv->bars[1], 0, sizeof(nv->bars[1]));
        }

        //
        // Unset nv->bars[2] for all self-hosted systems as BAR2 in the virtualization case
        // is used only to convey the coherent GPU memory information and doesn't contain
        // the traditional GPU BAR2. This is to ensure the coherent FB addresses don't 
        // inadvertently pass the IS_FB_OFFSET or IS_IMEM_OFFSET checks.
        //
        memset(&nv->bars[2], 0, sizeof(nv->bars[2]));
    }

coherent_link_info_initialized:
    NV_DEV_PRINTF(NV_DBG_INFO, nv, "DSD properties: \n");
    NV_DEV_PRINTF(NV_DBG_INFO, nv, "\tGPU memory PA: 0x%lx \n",
                  nvl->coherent_link_info.gpu_mem_pa);
    if (pci_devid_is_self_hosted_hopper(nv->pci_info.device_id))
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "\tGPU reserved memory PA: 0x%lx \n",
                      nvl->coherent_link_info.rsvd_mem_pa);
    }

    nvl->coherent_link_info.gpu_mem_info_discovery_attempted = NV_TRUE;
    return;

failed:
    NV_DEV_PRINTF(NV_DBG_SETUP, nv, "Cannot get coherent link info.\n");
#endif // defined(CONFIG_ACPI_NUMA) && NV_IS_EXPORT_SYMBOL_PRESENT_pxm_to_node
    return;
}


static void nv_init_dynamic_power_management
(
    nvidia_stack_t *sp,
    struct pci_dev *pci_dev
)
{
    nv_linux_state_t *nvl = pci_get_drvdata(pci_dev);
    nv_state_t *nv = NV_STATE_PTR(nvl);
    NvBool pr3_acpi_method_present = NV_FALSE;

    nvl->sysfs_config_file = NULL;

    nv_get_pci_sysfs_config(pci_dev, nvl);

    if (nv_get_hypervisor_type() != OS_HYPERVISOR_UNKNOWN)
    {
        pr3_acpi_method_present = nv_acpi_power_resource_method_present(pci_dev);
    }
    else if (pci_dev->bus && pci_dev->bus->self)
    {
        pr3_acpi_method_present = nv_acpi_power_resource_method_present(pci_dev->bus->self);
    }

    rm_init_dynamic_power_management(sp, nv, pr3_acpi_method_present);
}

static void nv_init_tegra_gpu_pg_mask(nvidia_stack_t *sp, struct pci_dev *pci_dev)
{
    nv_linux_state_t *nvl = pci_get_drvdata(pci_dev);
    nv_state_t *nv = NV_STATE_PTR(nvl);
    struct device_node *np = pci_dev->dev.of_node;
    u32 gpu_pg_mask = 0;

    /* Only continue with certain Tegra PCI iGPUs */
    if (!nv->supports_tegra_igpu_rg)
    {
        return;
    }

    nv->tegra_pci_igpu_pg_mask = NV_TEGRA_PCI_IGPU_PG_MASK_DEFAULT;

    of_property_read_u32(np, "nvidia,fuse-overrides", &gpu_pg_mask);
    if (gpu_pg_mask != 0) {
        nv_printf(NV_DBG_INFO,
            "NVRM: nvidia,fuse-overrides parsed from device tree: 0x%x\n", gpu_pg_mask);
        nv->tegra_pci_igpu_pg_mask = gpu_pg_mask;
    }

    nv_set_gpu_pg_mask(nv);

    /*
     * Trigger GPU reset to make new value of static TPC/GPC/FBP
     * power-gating mask effective in BPMP-FW. Otherwise, the BPMP-FW
     * may just save the mask in SW variable until next GPU reset.
     */
    nv_trigger_gpu_flr(nv);
}

static NvBool
nv_pci_validate_bars(const struct pci_dev *pci_dev, NvBool only_bar0)
{
    unsigned int i, j;
    NvBool last_bar_64bit = NV_FALSE;

    for (i = 0, j = 0; i < NVRM_PCICFG_NUM_BARS && j < NV_GPU_NUM_BARS; i++)
    {
        if (NV_PCI_RESOURCE_VALID(pci_dev, i))
        {
            if ((NV_PCI_RESOURCE_FLAGS(pci_dev, i) & PCI_BASE_ADDRESS_MEM_TYPE_64) &&
                (NV_PCI_RESOURCE_FLAGS(pci_dev, i) & PCI_BASE_ADDRESS_MEM_PREFETCH))
            {
                last_bar_64bit = NV_TRUE;
            }

            //
            // If we are here, then we have found a valid BAR -- 32 or 64-bit.
            //
            j++;

            if (only_bar0)
                return NV_TRUE;

            continue;
        }

        //
        // If last_bar_64bit is "true" then, we are looking at the 2nd (upper)
        // half of the 64-bit BAR. This is typically all 0s which looks invalid
        // but it's normal and not a problem and we can ignore it and continue.
        //
        if (last_bar_64bit)
        {
            last_bar_64bit = NV_FALSE;
            continue;
        }

        // Invalid 32 or 64-bit BAR.
        nv_printf(NV_DBG_ERRORS,
            "NVRM: This PCI I/O region assigned to your NVIDIA device is invalid:\n"
            "NVRM: BAR%d is %" NvU64_fmtu "M @ 0x%" NvU64_fmtx " (PCI:%04x:%02x:%02x.%x)\n", i,
            (NvU64)(NV_PCI_RESOURCE_SIZE(pci_dev, i) >> 20),
            (NvU64)NV_PCI_RESOURCE_START(pci_dev, i),
            NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
            NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

        return NV_FALSE;
    }

    return NV_TRUE;
}

typedef struct
{
    struct pci_dev *pci_dev;
    const struct pci_device_id *id_table;
    struct completion done;
    int rc;
} nv_pci_probe_deferred_context_t;

/* Used to differentiate probe behavior during driver registration vs later rebinds */
static NvBool nv_pci_driver_registration_in_progress = NV_FALSE;

static NvBool
nv_tdisp_probe_dma_mapping_readiness
(
    nv_linux_state_t *nvl
)
{
    nv_state_t *nv = NV_STATE_PTR(nvl);

#if defined(NV_DMA_ATTR_REQUIRE_COHERENT_PRESENT)
    {
        struct page *page;
        dma_addr_t dma_addr;

        page = alloc_page(GFP_KERNEL | GFP_DMA32 | __GFP_ZERO);
        if (page == NULL)
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                          "TDISP-DMA-READINESS: page allocation failed, dma_ready=0\n");
            return NV_FALSE;
        }

        dma_addr = dma_map_page_attrs(nvl->dev, page, 0, PAGE_SIZE,
                                      DMA_BIDIRECTIONAL,
                                      DMA_ATTR_REQUIRE_COHERENT);
        if (dma_mapping_error(nvl->dev, dma_addr))
        {
            __free_page(page);
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                          "TDISP-DMA-READINESS: protected mapping failed, dma_ready=0\n");
            return NV_FALSE;
        }

        dma_unmap_page_attrs(nvl->dev, dma_addr, PAGE_SIZE,
                             DMA_BIDIRECTIONAL,
                             DMA_ATTR_REQUIRE_COHERENT);
        __free_page(page);

        NV_DEV_PRINTF(NV_DBG_INFO, nv,
                      "TDISP-DMA-READINESS: protected mapping ready, dma_ready=1\n");
        return NV_TRUE;
    }
#else
    NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                  "TDISP-DMA-READINESS: DMA_ATTR_REQUIRE_COHERENT unavailable, dma_ready=0\n");
    return NV_FALSE;
#endif
}

/* find nvidia devices and set initial state */
static int
nv_pci_probe_body
(
    struct pci_dev *pci_dev,
    const struct pci_device_id *id_table
)
{
    nv_state_t *nv = NULL;
    nv_linux_state_t *nvl = NULL;
    unsigned int i, j;
    int flags = 0;
    nvidia_stack_t *sp = NULL;
    NV_STATUS status;
    NvU8 regs_bar_index = nv_bar_index_to_os_bar_index(pci_dev,
                                                       NV_GPU_BAR_INDEX_REGS);
    NvBool bar0_requested = NV_FALSE;

    nv_printf(NV_DBG_SETUP, "NVRM: probing 0x%x 0x%x, class 0x%x\n",
        pci_dev->vendor, pci_dev->device, pci_dev->class);

#ifdef NV_PCI_SRIOV_SUPPORT
    if (pci_dev->is_virtfn)
    {
#if defined(NV_VGPU_KVM_BUILD)
#if defined(NV_BUS_TYPE_HAS_IOMMU_OPS)
        if (pci_dev->dev.bus->iommu_ops == NULL) 
#else
        if ((pci_dev->dev.iommu != NULL) && (pci_dev->dev.iommu->iommu_dev != NULL) &&
            (pci_dev->dev.iommu->iommu_dev->ops == NULL))
#endif
        {
            nv_printf(NV_DBG_ERRORS, "NVRM: Aborting probe for VF %04x:%02x:%02x.%x "
                      "since IOMMU is not present on the system.\n",
                       NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                       NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
            return -1;
        }

        return 0;
#else
        nv_printf(NV_DBG_ERRORS, "NVRM: Ignoring probe for VF %04x:%02x:%02x.%x ",
                  NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                  NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

        return -1;
#endif /* NV_VGPU_KVM_BUILD */
    }
#endif /* NV_PCI_SRIOV_SUPPORT */

    if (nv_kmem_cache_alloc_stack(&sp) != 0)
    {
        return -1;
    }

    if (!rm_wait_for_bar_firewall(
                sp,
                NV_PCI_DOMAIN_NUMBER(pci_dev),
                NV_PCI_BUS_NUMBER(pci_dev),
                NV_PCI_SLOT_NUMBER(pci_dev),
                PCI_FUNC(pci_dev->devfn),
                pci_dev->device,
                pci_dev->subsystem_device))
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: failed to wait for bar firewall to lower\n");
        goto failed;
    }

    if (!rm_is_supported_pci_device(
                (pci_dev->class >> 16) & 0xFF,
                (pci_dev->class >> 8) & 0xFF,
                pci_dev->vendor,
                pci_dev->device,
                pci_dev->subsystem_vendor,
                pci_dev->subsystem_device,
                NV_FALSE /* print_legacy_warning */))
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: ignoring the legacy GPU %04x:%02x:%02x.%x\n",
                  NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                  NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
        goto failed;
    }

    atomic_inc(&num_probed_nv_devices);

    if (pci_enable_device(pci_dev) != 0)
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: pci_enable_device failed, aborting\n");
        goto failed;
    }

    if ((pci_dev->irq == 0 && !pci_find_capability(pci_dev, PCI_CAP_ID_MSIX))
        && nv_treat_missing_irq_as_error())
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: Can't find an IRQ for your NVIDIA card!\n");
        nv_printf(NV_DBG_ERRORS, "NVRM: Please check your BIOS settings.\n");
        nv_printf(NV_DBG_ERRORS, "NVRM: [Plug & Play OS] should be set to NO\n");
        nv_printf(NV_DBG_ERRORS, "NVRM: [Assign IRQ to VGA] should be set to YES \n");
        goto failed;
    }

    // Validate if BAR0 is usable
    if (!nv_pci_validate_bars(pci_dev, /* only_bar0 = */ NV_TRUE))
        goto failed;

    /*
     * CXL GPUs: do NOT claim BAR0 here.  The CXL component registers live
     * within BAR0, and cxl_port needs to devm_request_mem_region a sub-range
     * of it.  Linux's resource tree treats a request_mem_region claim as BUSY
     * (IORESOURCE_BUSY), which prevents any child allocation inside it.
     * When the nvidia driver registers (pci_register_driver), the kernel
     * retries deferred CXL endpoint probes; if BAR0 is already BUSY at that
     * moment, cxl_port fails and cxlmd->endpoint is never set, so
     * cxl_get_committed_decoder() returns NULL.
     *
     * For CXL GPUs we skip the claim entirely.  nv_pci_remove() is guarded
     * symmetrically so that release_mem_region(BAR0) is also skipped.
     * Non-CXL GPUs retain the existing claim/release behaviour.
     */

    if (!nv_pcie_is_cxl(pci_dev))
    {
        if (!request_mem_region(NV_PCI_RESOURCE_START(pci_dev, regs_bar_index),
                                NV_PCI_RESOURCE_SIZE(pci_dev, regs_bar_index),
                                nv_device_name))
        {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: request_mem_region failed for %" NvU64_fmtu "M @ 0x%" NvU64_fmtx ". This can\n"
                "NVRM: occur when a driver such as rivatv is loaded and claims\n"
                "NVRM: ownership of the device's registers.\n",
                (NvU64)(NV_PCI_RESOURCE_SIZE(pci_dev, regs_bar_index) >> 20),
                (NvU64)NV_PCI_RESOURCE_START(pci_dev, regs_bar_index));
            goto failed;
        }
        bar0_requested = NV_TRUE;
    }

    NV_KZALLOC(nvl, sizeof(nv_linux_state_t));
    if (nvl == NULL)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to allocate memory\n");
        goto err_not_supported;
    }

    nv  = NV_STATE_PTR(nvl);
    atomic_set(&nvl->tdisp_aer_reported, 0);
    os_mem_copy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", 15);

    for (i = 0; i < NVRM_PCICFG_NUM_BARS; i++)
    {
        if ((NV_PCI_RESOURCE_VALID(pci_dev, i)) &&
            (NV_PCI_RESOURCE_FLAGS(pci_dev, i) & PCI_BASE_ADDRESS_SPACE)
                == PCI_BASE_ADDRESS_SPACE_MEMORY)
        {
            nv->bars[NV_GPU_BAR_INDEX_REGS].offset = NVRM_PCICFG_BAR_OFFSET(i);
            nv->bars[NV_GPU_BAR_INDEX_REGS].cpu_address = NV_PCI_RESOURCE_START(pci_dev, i);
            nv->bars[NV_GPU_BAR_INDEX_REGS].size = NV_PCI_RESOURCE_SIZE(pci_dev, i);

            break;
        }
    }
    nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];

    pci_set_drvdata(pci_dev, (void *)nvl);

    /* default to 32-bit PCI bus address space */
    pci_dev->dma_mask = 0xffffffffULL;

    dma_set_max_seg_size(&pci_dev->dev, U32_MAX);

    nvl->dev               = &pci_dev->dev;
    nvl->pci_dev           = pci_dev;
    nvl->dma_dev.dev       = nvl->dev;

    nv->pci_info.vendor_id = pci_dev->vendor;
    nv->pci_info.device_id = pci_dev->device;
    nv->subsystem_id       = pci_dev->subsystem_device;
    nv->subsystem_vendor   = pci_dev->subsystem_vendor;
    nv->os_state           = (void *) nvl;
    nv->dma_dev            = &nvl->dma_dev;
    nv->pci_info.domain    = NV_PCI_DOMAIN_NUMBER(pci_dev);
    nv->pci_info.bus       = NV_PCI_BUS_NUMBER(pci_dev);
    nv->pci_info.slot      = NV_PCI_SLOT_NUMBER(pci_dev);
    nv->pci_info.function  = PCI_FUNC(pci_dev->devfn);
    nv->handle             = pci_dev;
    nv->flags             |= flags;

    if (nv_cxl_init(nvl) != 0)
        goto failed;

    if (!nv_lock_init_locks(sp, nv))
    {
        goto err_not_supported;
    }

    if ((rm_is_supported_device(sp, nv)) != NV_OK)
        goto err_not_supported;

    // Wire RM HAL
    if (!rm_init_private_state(sp, nv))
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "rm_init_private_state() failed!\n");
        goto err_zero_dev;
    }

    if (!nv->is_tegra_pci_igpu &&
        !pci_devid_is_self_hosted(pci_dev->device) &&
        !nv_pci_validate_bars(pci_dev, /* only_bar0 = */ NV_FALSE))
        goto err_zero_dev;

    if (nv_resize_pcie_bars(pci_dev)) {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: Fatal Error while attempting to resize PCIe BARs.\n");
        goto err_zero_dev;
    }

    nvl->all_mappings_revoked = NV_TRUE;
    nvl->safe_to_mmap = NV_TRUE;
    nvl->gpu_wakeup_callback_needed = NV_TRUE;
    INIT_LIST_HEAD(&nvl->open_files);

    if (!nv->is_tegra_pci_igpu)
    {
        for (i = 0, j = 0; i < NVRM_PCICFG_NUM_BARS && j < NV_GPU_NUM_BARS; i++)
        {
            if (j == NV_GPU_BAR_INDEX_REGS)
            {
                j++;
                continue;
            }

            if ((NV_PCI_RESOURCE_VALID(pci_dev, i)) &&
                (NV_PCI_RESOURCE_FLAGS(pci_dev, i) & PCI_BASE_ADDRESS_SPACE)
                    == PCI_BASE_ADDRESS_SPACE_MEMORY)
            {
                nv->bars[j].offset = NVRM_PCICFG_BAR_OFFSET(i);
                nv->bars[j].cpu_address = NV_PCI_RESOURCE_START(pci_dev, i);
                nv->bars[j].size = NV_PCI_RESOURCE_SIZE(pci_dev, i);
                j++;
            }
        }
    }

    nv->fb   = &nv->bars[NV_GPU_BAR_INDEX_FB];
    nv->interrupt_line = pci_dev->irq;

    NV_ATOMIC_SET(nvl->numa_info.status, NV_IOCTL_NUMA_STATUS_DISABLED);
    nvl->numa_info.node_id = NUMA_NO_NODE;

#if NV_IS_EXPORT_SYMBOL_GPL_pci_ats_supported
    nv->ats_support = pci_ats_supported(nvl->pci_dev);
#else
    nv->ats_support = nvl->pci_dev->ats_enabled;
#endif

    if (nv->ats_support)
    {
        int ret __attribute__ ((unused));

        NV_DEV_PRINTF(NV_DBG_INFO, nv, "ATS supported by this GPU!\n");

#if NV_IS_EXPORT_SYMBOL_GPL_iommu_dev_enable_feature
#if defined(CONFIG_IOMMU_SVA) && \
    (defined(NV_IOASID_GET_PRESENT) || defined(NV_MM_PASID_DROP_PRESENT))
        ret = iommu_dev_enable_feature(nvl->dev, IOMMU_DEV_FEAT_SVA);
        if (ret == 0)
        {
            NV_DEV_PRINTF(NV_DBG_INFO, nv, "Enabled SMMU SVA feature! \n");
        }
        else if (ret == -EBUSY)
        {
            NV_DEV_PRINTF(NV_DBG_INFO, nv, "SMMU SVA feature already enabled!\n");
        }
        else
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                          "Enabling SMMU SVA feature failed! ret: %d\n", ret);
            nv->ats_support = NV_FALSE;
        }
#else
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "Enabling SMMU SVA feature failed due to lack of necessary kernel configs.\n");
        nv->ats_support = NV_FALSE;
#endif
#endif // NV_IS_EXPORT_SYMBOL_GPL_iommu_dev_enable_feature
    }

    nv_clk_get_handles(nv);

    pci_set_master(pci_dev);

    if (os_tdisp_enabled)
    {
        nv->tdisp_dma_mapping_ready =
            nv_tdisp_probe_dma_mapping_readiness(nvl);
    }

    /*
     * Snapshot config for AER/DPC recovery. A fatal link-down reset leaves the
     * function at post-reset defaults; unlike a reboot, firmware/PCI bring-up
     * does not reprogram BAR registers and related config, so nv_pci_slot_reset
     * must restore a known-good image. Save here (after pci_set_master) so the
     * image matches post-probe config, not an earlier enum-time save. Skip when
     * the feature is disabled so a save failure does not produce a recovery-
     * related error log for opted-out systems.
     */
    if (NVreg_EnablePCIeErrorRecovery != 0)
    {
        if (pci_save_state(pci_dev) != 0)
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                          "Failed to save PCI config state. PCIe error recovery will not be able to restore it\n");
        }
    }

    nv->primary_vga = ((NV_PCI_RESOURCE_FLAGS(pci_dev, PCI_ROM_RESOURCE) &
                        IORESOURCE_ROM_SHADOW) == IORESOURCE_ROM_SHADOW);

#if defined(CONFIG_VGA_ARB)
#if defined(VGA_DEFAULT_DEVICE)
#if defined(NV_VGA_TRYGET_PRESENT)
    vga_tryget(VGA_DEFAULT_DEVICE, VGA_RSRC_LEGACY_MASK);
#endif
#endif
    vga_set_legacy_decoding(pci_dev, VGA_RSRC_NONE);
#endif

    status = nv_check_gpu_state(nv);
    if (status == NV_ERR_GPU_IS_LOST)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "GPU is lost, skipping nv_pci_probe\n");
        goto err_gpu_lost;
    }

    nv->cpu_numa_node_id = dev_to_node(nvl->dev);

    if (nv_platform_use_auto_online(nvl))
    {
        nv_init_gpu_numa_info(nv);
    }

    /* Resolve per-device init_on_probe from NVreg_GpuInitOnProbe policy. */
    nv_set_init_on_probe(nv);

    if (nv_linux_init_open_q(nvl) != 0)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "nv_linux_init_open_q() failed!\n");
        goto err_gpu_lost;
    }

    nv_printf(NV_DBG_INFO,
              "NVRM: PCI:%04x:%02x:%02x.%x (%04x:%04x): BAR0 @ 0x%llx (%lluMB)\n",
              nv->pci_info.domain, nv->pci_info.bus, nv->pci_info.slot,
              PCI_FUNC(pci_dev->devfn), nv->pci_info.vendor_id, nv->pci_info.device_id,
              nv->regs->cpu_address, (nv->regs->size >> 20));
    nv_printf(NV_DBG_INFO,
              "NVRM: PCI:%04x:%02x:%02x.%x (%04x:%04x): BAR1 @ 0x%llx (%lluMB)\n",
              nv->pci_info.domain, nv->pci_info.bus, nv->pci_info.slot,
              PCI_FUNC(pci_dev->devfn), nv->pci_info.vendor_id, nv->pci_info.device_id,
              nv->fb->cpu_address, (nv->fb->size >> 20));

    atomic_inc(&num_nv_devices);

    pm_vt_switch_required(nvl->dev, NV_TRUE);

#if defined(CONFIG_PM_DEVFREQ)
    // Support dynamic power management if device is a tegra PCI iGPU
    rm_init_tegra_dynamic_power_management(sp, nv);
#endif
    nv_init_dynamic_power_management(sp, pci_dev);

    nv_init_tegra_gpu_pg_mask(sp, pci_dev);

    rm_get_gpu_uuid_raw(sp, nv);

    /* Parse and set any per-GPU dword registry keys specified. */
    nv_parse_per_device_option_string(sp, nv);

    /* Parse and set per-device binary registry key files. */
    {
        NV_STATUS parse_status = nv_parse_per_device_binary_option_string(sp, nv);
        if (parse_status != NV_OK)
        {
            NV_DEV_PRINTF(NV_DBG_WARNINGS, nv,
                          "Per-device binary registry key parsing failed during probe (status=0x%x)\n",
                          parse_status);
        }
    }

    rm_set_rm_firmware_requested(sp, nv);

    nv_check_and_exclude_gpu(sp, nv);

#if defined(DPM_FLAG_NO_DIRECT_COMPLETE)
    dev_pm_set_driver_flags(nvl->dev, DPM_FLAG_NO_DIRECT_COMPLETE);
#elif defined(DPM_FLAG_NEVER_SKIP)
    dev_pm_set_driver_flags(nvl->dev, DPM_FLAG_NEVER_SKIP);
#endif

#if defined(CONFIG_PM_DEVFREQ)
    /*
     * Expose clock control interface via devfreq framework for Tegra iGPU and
     * let the linux kernel itself to support all the clock scaling logic for
     * Tegra iGPU.
     *
     * On Tegra platforms, most of the clocks are managed by the BPMP. PMU inside
     * the iGPU does not have direct communication path to the BPMP, so using
     * existing clock management features (e.g. Pstates, PerfCf, and etc) with
     * PMU will not work.
     */
    if (nv_pci_tegra_register_devfreq(pci_dev) != 0)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "Failed to register linux devfreq");
        goto err_add_device;
    };
#endif

    /*
     * Assign a minor number for the newly created nvl object
     */
    LOCK_NV_LINUX_DEVICES();
    if (nv_linux_assign_minor_locked(nvl) != 0)
    {
        UNLOCK_NV_LINUX_DEVICES();
        goto err_add_device;
    }
    UNLOCK_NV_LINUX_DEVICES();

    if (nvl->init_on_probe && !(nv->flags & NV_FLAG_EXCLUDE))
    {
        int ret;
        nv_printf(NV_DBG_SETUP, "NVRM: Starting device %04x:%02x:%02x.%x\n",
            NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
            NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

        ret = nv_start_device(nv, sp);
        if (ret)
        {
            /*
             * Log the failure but do not abort probe. The device will
             * remain registered so that it can still be managed even
             * though RM init did not succeed.
             */
            nv_printf(NV_DBG_ERRORS,
                "NVRM: GPU %04x:%02x:%02x.%x init failed during probe (ret=%d).\n",
                NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn), ret);
        }
    }

    /*
     * The newly created nvl object is added to the nv_linux_devices global list
     * only after all the initialization operations for that nvl object are
     * completed, so as to protect against simultaneous lookup operations which
     * may discover a partially initialized nvl object in the list
     */
    LOCK_NV_LINUX_DEVICES();
    nv_linux_add_device_locked(nvl);
    UNLOCK_NV_LINUX_DEVICES();

    /*
     * Create the procfs entry only after all the initialization operations for
     * the nvl object are completed and the device is added to the
     * nv_linux_devices global list
     */
    nv_procfs_add_gpu(nvl);

#if defined(NV_VGPU_KVM_BUILD)
    /*
     * vGPU VFIO probe requires the device to be added to the nv_linux_devices
     * global list since the vgpu mgr daemon invokes a open() call on the device
     * as part of the probe sequence
     */
    if (nvidia_vgpu_vfio_probe(nvl->pci_dev) != NV_OK)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "Failed to register device to vGPU VFIO module");
        goto err_free_all;
    }
#endif

    /*
     * Notification must be sent only after all the initialization operations
     * as part of the probe sequence are complete.
     * Do not add code after this line which can fail nv_pci_probe().
     */
    rm_notify_gpu_addition(sp, nv);

    nvidia_modeset_probe(nvl);

    /*
     * Dynamic power management should be enabled as the last step.
     * Kernel runtime power management framework can put the device
     * into the suspended state. Hardware register access should not be done
     * after enabling dynamic power management.
     */
    rm_enable_dynamic_power_management(sp, nv);

    if (nv->ats_support)
        WRITE_ONCE(nv_ats_supported, NV_TRUE);
    else
        WRITE_ONCE(nv_non_ats_device_present, NV_TRUE);

    nv_kmem_cache_free_stack(sp);

    return 0;

#if defined(NV_VGPU_KVM_BUILD)
err_free_all:
#endif
    nv_procfs_remove_gpu(nvl);
    LOCK_NV_LINUX_DEVICES();
    nv_linux_remove_device_locked(nvl);
    UNLOCK_NV_LINUX_DEVICES();
    nv_stop_device(nv, sp);
#if defined(NV_VGPU_KVM_BUILD)
err_remove_minor:
#endif
    LOCK_NV_LINUX_DEVICES();
    nv_linux_remove_minor_locked(nvl);
    UNLOCK_NV_LINUX_DEVICES();
err_add_device:
    rm_cleanup_dynamic_power_management(sp, nv);
    pm_vt_switch_unregister(nvl->dev);
    nv_linux_stop_open_q(nvl);
err_gpu_lost:
    nv_clk_clear_handles(nv);
err_zero_dev:
    rm_free_private_state(sp, nv);
err_not_supported:
    nv_lock_destroy_locks(sp, nv);
failed:
    if (bar0_requested)
    {
        release_mem_region(NV_PCI_RESOURCE_START(pci_dev, regs_bar_index),
                           NV_PCI_RESOURCE_SIZE(pci_dev, regs_bar_index));
    }
    NV_PCI_DISABLE_DEVICE(pci_dev);
    pci_set_drvdata(pci_dev, NULL);
    if (nvl != NULL)
    {
        /* Probe failed: leave the platform-owned committed region intact. */
        nv_cxl_cleanup(nvl, NV_FALSE);
        NV_KFREE(nvl, sizeof(nv_linux_state_t));
    }
    nv_kmem_cache_free_stack(sp);
    return -1;
}

static int
nv_pci_probe_deferred_worker(void *data)
{
    nv_pci_probe_deferred_context_t *probe_ctx = data;

    probe_ctx->rc = nv_pci_probe_body(probe_ctx->pci_dev,
                                      probe_ctx->id_table);
    complete(&probe_ctx->done);

    return 0;
}

static int
nv_pci_probe
(
    struct pci_dev *pci_dev,
    const struct pci_device_id *id_table
)
{
    int rc;
    nv_pci_probe_deferred_context_t *probe_ctx = NULL;
    struct task_struct *thread = NULL;

    /*
     * Kthread deferral only helps during module-init when multiple probes
     * run concurrently via the async worker pool. Later bind/unbind from
     * sysfs or hotplug is synchronous, so the kthread overhead is not
     * worthwhile.
     */
    if (!smp_load_acquire(&nv_pci_driver_registration_in_progress))
    {
        return nv_pci_probe_body(pci_dev, id_table);
    }

    NV_KZALLOC(probe_ctx, sizeof(*probe_ctx));
    if (probe_ctx == NULL)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to allocate probe deferral context for %s, falling back to inline probe\n", dev_name(&pci_dev->dev));
        return nv_pci_probe_body(pci_dev, id_table);
    }

    probe_ctx->pci_dev = pci_dev;
    probe_ctx->id_table = id_table;
    init_completion(&probe_ctx->done);

    /*
     * PROBE_PREFER_ASYNCHRONOUS only moves probe() onto the PCI core's async
     * worker pool, which is shared with other unbound kernel workqueues.
     * Under contention, running full nv_pci_probe_body() in that shared pool
     * hurts parallel initialization throughput.
     *
     * During module-init deferral window only, offload probe body to a
     * dedicated per-GPU kthread. We still join below so this probe callback
     * does not return before its own probe body finishes.
     */
    thread = kthread_run(nv_pci_probe_deferred_worker,
                         probe_ctx,
                         "nv-probe-%s",
                         dev_name(&pci_dev->dev));
    if (IS_ERR(thread))
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to create probe deferral kthread for %s, falling back to inline probe\n", dev_name(&pci_dev->dev));
        NV_KFREE(probe_ctx, sizeof(*probe_ctx));
        return nv_pci_probe_body(pci_dev, id_table);
    }

    wait_for_completion(&probe_ctx->done);
    rc = probe_ctx->rc;

    NV_KFREE(probe_ctx, sizeof(*probe_ctx));
    return rc;
}

static void nv_pci_remove_helper(struct pci_dev *pci_dev, bool block_if_gpu_in_use)
{
    nv_linux_state_t *nvl = NULL;
    nv_state_t *nv;
    nvidia_stack_t *sp = NULL;
    NvU8 regs_bar_index = nv_bar_index_to_os_bar_index(pci_dev,
                                                       NV_GPU_BAR_INDEX_REGS);


#ifdef NV_PCI_SRIOV_SUPPORT
    if (pci_dev->is_virtfn)
    {
#if defined(NV_VGPU_KVM_BUILD)
        /* Arg 2 == NV_TRUE means that the PCI device should be removed */
        nvidia_vgpu_vfio_remove(pci_dev, NV_TRUE);
#endif /* NV_VGPU_KVM_BUILD */
        return;
    }
#endif /* NV_PCI_SRIOV_SUPPORT */

    nvl = pci_get_drvdata(pci_dev);
    if (!nvl || (nvl->pci_dev != pci_dev))
    {
        return;
    }

    nv = NV_STATE_PTR(nvl);

#if NV_IS_EXPORT_SYMBOL_GPL_iommu_dev_disable_feature
#if defined(CONFIG_IOMMU_SVA) && \
    (defined(NV_IOASID_GET_PRESENT) || defined(NV_MM_PASID_DROP_PRESENT))
    if (nv->ats_support)
    {
        int ret;

        ret = iommu_dev_disable_feature(nvl->dev, IOMMU_DEV_FEAT_SVA);
        if (ret == 0)
        {
            NV_DEV_PRINTF(NV_DBG_INFO, nv, "Disabled SMMU SVA feature! \n");
        }
        else
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                          "Disabling SMMU SVA feature failed! ret: %d\n", ret);
        }
    }
#endif
#endif // NV_IS_EXPORT_SYMBOL_GPL_iommu_dev_disable_feature

    /*
     * Flush and stop open_q before proceeding with removal to ensure nvl
     * outlives all enqueued work items.
     */
    nv_linux_stop_open_q(nvl);

    nvidia_modeset_remove(nv->gpu_id);

    LOCK_NV_LINUX_DEVICES();
    down(&nvl->ldata_lock);

    if (!block_if_gpu_in_use && (atomic64_read(&nvl->usage_count) != 0))
    {
        up(&nvl->ldata_lock);
        UNLOCK_NV_LINUX_DEVICES();
        return;
    }

    if (nv_kmem_cache_alloc_stack(&sp) != 0)
    {
        up(&nvl->ldata_lock);
        UNLOCK_NV_LINUX_DEVICES();
        return;
    }

    nv_linux_remove_device_locked(nvl);

    rm_notify_gpu_removal(sp, nv);

    /*
     * Sanity check: A removed device shouldn't have a non-zero usage_count.
     * For eGPU, fall off the bus along with clients active is a valid scenario.
     * Hence skipping the sanity check for eGPU.
     */
    if ((atomic64_read(&nvl->usage_count) != 0) && !(nv->is_external_gpu))
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Attempting to remove device %04x:%02x:%02x.%x with non-zero usage count!\n",
                  NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                  NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

        /*
         * We can't return from this function without corrupting state, so we wait for
         * the usage count to go to zero.
         */
        while (atomic64_read(&nvl->usage_count) != 0)
        {
            /*
             * While waiting, release the locks so that other threads can make
             * forward progress.
             */
            up(&nvl->ldata_lock);
            UNLOCK_NV_LINUX_DEVICES();

            os_delay(500);

            /* Re-acquire the locks before checking again */
            LOCK_NV_LINUX_DEVICES();
            nvl = pci_get_drvdata(pci_dev);
            if (!nvl)
            {
                /* The device was not found, which should not happen */
                nv_printf(NV_DBG_ERRORS,
                          "NVRM: Failed removal of device %04x:%02x:%02x.%x!\n",
                          NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                          NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
                WARN_ON(1);
                goto done;
            }
            nv = NV_STATE_PTR(nvl);
            down(&nvl->ldata_lock);
        }

        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Continuing with GPU removal for device %04x:%02x:%02x.%x\n",
                  NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
                  NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));
    }

    nvl->coherent_link_info.gpu_mem_info_discovery_attempted = NV_FALSE;

    rm_check_for_gpu_surprise_removal(sp, nv);

    /* Remove proc entry for this GPU */
    nv_procfs_remove_gpu(nvl);

#if defined(CONFIG_PM_DEVFREQ)
    nv_pci_tegra_unregister_devfreq(pci_dev);
#endif

    nv_clk_clear_handles(nv);

    nv_stop_device(nv, sp);

    rm_cleanup_dynamic_power_management(sp, nv);

    nv_linux_remove_minor_locked(nvl);
    nv->removed = NV_TRUE;

    UNLOCK_NV_LINUX_DEVICES();

    pm_vt_switch_unregister(&pci_dev->dev);

#if defined(NV_VGPU_KVM_BUILD)
    /* Arg 2 == NV_TRUE means that the PCI device should be removed */
    nvidia_vgpu_vfio_remove(pci_dev, NV_TRUE);
#endif

    if ((nv->flags & NV_FLAG_PERSISTENT_SW_STATE) || (nv->flags & NV_FLAG_INITIALIZED))
    {
        nv_acpi_unregister_notifier(nvl);
        if (nv->flags & NV_FLAG_PERSISTENT_SW_STATE)
        {
            rm_disable_gpu_state_persistence(sp, nv);
        }
        nv_shutdown_adapter(sp, nv, nvl);
        nv_dev_free_stacks(nvl);
    }

    if (nvl->sysfs_config_file != NULL)
    {
        filp_close(nvl->sysfs_config_file, NULL);
        nvl->sysfs_config_file = NULL;
    }

    if (atomic64_read(&nvl->usage_count) == 0)
    {
        nv_lock_destroy_locks(sp, nv);
    }

    atomic_dec(&num_probed_nv_devices);

    pci_set_drvdata(pci_dev, NULL);

    rm_i2c_remove_adapters(sp, nv);
    rm_free_private_state(sp, nv);

    nv_cxl_cleanup(nvl, NV_TRUE);

    /* BAR0 was never claimed for CXL devices; skip the matching release. */
    if (!nv_pcie_is_cxl(pci_dev))
    {
        release_mem_region(NV_PCI_RESOURCE_START(pci_dev, regs_bar_index),
                           NV_PCI_RESOURCE_SIZE(pci_dev, regs_bar_index));
    }

    atomic_dec(&num_nv_devices);

    if (atomic64_read(&nvl->usage_count) == 0)
    {
        NV_PCI_DISABLE_DEVICE(pci_dev);
        NV_KFREE(nvl, sizeof(nv_linux_state_t));
    }
    else
    {
        up(&nvl->ldata_lock);
    }

    nv_kmem_cache_free_stack(sp);
    return;

done:
    UNLOCK_NV_LINUX_DEVICES();
    nv_kmem_cache_free_stack(sp);
}

static void
nv_pci_remove(struct pci_dev *pci_dev)
{

    nv_printf(NV_DBG_SETUP, "NVRM: removing GPU %04x:%02x:%02x.%x\n",
              NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
              NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn));

    nv_pci_remove_helper(pci_dev, true);
}

static void
nv_pci_shutdown(struct pci_dev *pci_dev)
{
    nv_linux_state_t *nvl = pci_get_drvdata(pci_dev);
    
    if (!nvl || (nvl->pci_dev != pci_dev))
    {
        return;
    }

    if (nvl->is_forced_shutdown)
    {
        nvl->is_forced_shutdown = NV_FALSE;
        return;
    }

#if defined(CONFIG_PM_DEVFREQ)
    nv_pci_tegra_unregister_devfreq(pci_dev);
#endif

    nv_pci_remove_helper(pci_dev, false);

    if (pci_get_drvdata(pci_dev) != NULL)
    {
        nvl->nv_state.is_shutdown = NV_TRUE;
    }

    /* pci_clear_master is not defined for !CONFIG_PCI */
#ifdef CONFIG_PCI
    pci_clear_master(pci_dev);
#endif

    /* SHH HW mandates 1us delay to realise the effects of
     * Bus Mater Enable(BME) disable. Adding 1us delay for
     * all the chips as the delay is not in the data path
     * and not big. Creating HAL for this would be a overkill.
     */
    udelay(1);
}

int nvidia_dev_get_pci_info(const NvU8 *uuid, struct pci_dev **pci_dev_out,
    NvU64 *dma_start, NvU64 *dma_limit)
{
    nv_linux_state_t *nvl;

    /* Takes nvl->ldata_lock */
    nvl = find_uuid(uuid);
    if (!nvl)
        return -ENODEV;

    *pci_dev_out = nvl->pci_dev;
    *dma_start = nvl->dma_dev.addressable_range.start;
    *dma_limit = nvl->dma_dev.addressable_range.limit;

    up(&nvl->ldata_lock);

    return 0;
}

NvU8 nv_find_pci_capability(struct pci_dev *pci_dev, NvU8 capability)
{
    u16 status = 0;
    u8  cap_ptr = 0, cap_id = 0xff;

    pci_read_config_word(pci_dev, PCI_STATUS, &status);
    status &= PCI_STATUS_CAP_LIST;
    if (!status)
        return 0;

    switch (pci_dev->hdr_type) {
        case PCI_HEADER_TYPE_NORMAL:
        case PCI_HEADER_TYPE_BRIDGE:
            pci_read_config_byte(pci_dev, PCI_CAPABILITY_LIST, &cap_ptr);
            break;
        default:
            return 0;
    }

    do {
        cap_ptr &= 0xfc;
        pci_read_config_byte(pci_dev, cap_ptr + PCI_CAP_LIST_ID, &cap_id);
        if (cap_id == capability)
            return cap_ptr;
        pci_read_config_byte(pci_dev, cap_ptr + PCI_CAP_LIST_NEXT, &cap_ptr);
    } while (cap_ptr && cap_id != 0xff);

    return 0;
}

NV_STATUS
nv_pci_find_nvidia_dvsec_capability
(
    struct pci_dev *dev,
    NvU16 target_dvsec_id,
    NvU32 *dvsec_offset,
    NvU32 *dvsec_length
)
{
    u32 cap_offset = NV_PCI_EXT_CAP_START_OFFSET;
    u32 hdr0;
    u32 hdr1;
    u32 hdr2;
    u32 i;
    int rc;

    if ((dev == NULL) || (dvsec_offset == NULL) || (dvsec_length == NULL))
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    /*
     * Iterate over the capabilities linked list until the target DVSEC is found
     * or we reach the end of the list (offset of 0).
     */

    for (i = 0; i < NV_PCI_EXT_CAP_MAX_ITERATIONS; i++)
    {
        /*
         * The capability offset should always be within the extended capability
         * space.
         */
        if ((cap_offset < NV_PCI_EXT_CAP_START_OFFSET) ||
            (cap_offset >= NV_PCI_EXT_CAP_END_OFFSET))
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Malformed PCI extended capability chain while searching for NVIDIA DVSEC%u: offset 0x%x out of range\n",
                      target_dvsec_id, cap_offset);
            return NV_ERR_INVALID_OFFSET;
        }

        /*
         * The capability offset should always be aligned to DWORD boundary.
         */
        if (!NV_IS_ALIGNED(cap_offset, sizeof(NvU32)))
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Malformed PCI extended capability chain while searching for NVIDIA DVSEC%u: offset 0x%x is not DWORD aligned\n",
                      target_dvsec_id, cap_offset);
            return NV_ERR_INVALID_OFFSET;
        }

        rc = pci_read_config_dword(dev, cap_offset, &hdr0);
        if (rc != 0)
        {
            nv_printf(NV_DBG_ERRORS,
                      "NVRM: Failed to read PCI extended capability header at offset 0x%x while searching for NVIDIA DVSEC%u, rc 0x%x\n",
                      cap_offset, target_dvsec_id, rc);
            return NV_ERR_INVALID_READ;
        }

        if (NV_PCI_EXT_CAP_ID(hdr0) == NV_PCI_EXT_CAP_ID_DVSEC)
        {
            rc = pci_read_config_dword(dev,
                                       (cap_offset + NV_PCI_DVSEC_HEADER_1_OFFSET),
                                       &hdr1);
            if (rc != 0)
            {
                nv_printf(NV_DBG_ERRORS,
                          "NVRM: Failed to read DVSEC header 1 at offset 0x%x while searching for NVIDIA DVSEC%u, rc 0x%x\n",
                          cap_offset, target_dvsec_id, rc);
                return NV_ERR_INVALID_READ;
            }

            rc = pci_read_config_dword(dev,
                                       (cap_offset + NV_PCI_DVSEC_HEADER_2_OFFSET),
                                       &hdr2);
            if (rc != 0)
            {
                nv_printf(NV_DBG_ERRORS,
                          "NVRM: Failed to read DVSEC header 2 at offset 0x%x while searching for NVIDIA DVSEC%u, rc 0x%x\n",
                          cap_offset, target_dvsec_id, rc);
                return NV_ERR_INVALID_READ;
            }

            if ((NV_PCI_DVSEC_VENDOR_ID(hdr1) == NV_PCI_DVSEC_NVIDIA_VENDOR_ID) &&
                (NV_PCI_DVSEC_DESIGNATED_ID(hdr2) == target_dvsec_id))
            {
                *dvsec_offset = cap_offset;
                *dvsec_length = NV_PCI_DVSEC_LEN(hdr1);
                return NV_OK;
            }
        }

        cap_offset = NV_PCI_EXT_CAP_NEXT_OFFSET(hdr0);
        if (cap_offset == 0)
        {
            nv_printf(NV_DBG_INFO, "NVRM: Failed to find NVIDIA DVSEC%u\n",
                      target_dvsec_id);
            return NV_ERR_NOT_SUPPORTED;
        }
    }

    /*
     * If we reach here, the loop maximum number of iterations was reached,
     * which likely indicates a malformed/cyclic PCI extended capability chain.
     */
    nv_printf(NV_DBG_ERRORS,
              "NVRM: Malformed PCI extended capability chain while searching for NVIDIA DVSEC%u: traversal limit reached\n",
              target_dvsec_id);
    return NV_ERR_CYCLE_DETECTED;
}

NV_STATUS NV_API_CALL
nv_pci_read_gpu_pdi_from_dvsec
(
    nv_state_t *nv,
    NvU64 *pdi
)
{
    NV_STATUS status;
    struct pci_dev *pdev;
    NvU32 dvsec_offset;
    NvU32 dvsec_length;
    u32 pdi_low;
    u32 pdi_high;
    u64 pdi_value;
    int rc;

    if ((nv == NULL) || (pdi == NULL))
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    pdev = (struct pci_dev *)nv->handle;
    if (pdev == NULL)
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    status = nv_pci_find_nvidia_dvsec_capability(pdev,
                                                 NV_PCI_DVSEC_GPU_PDI_DESIGNATED_ID,
                                                 &dvsec_offset,
                                                 &dvsec_length);
    if (status != NV_OK)
    {
        return status;
    }

    /* Verify the DVSEC length. */
    if (dvsec_length < NV_PCI_DVSEC_GPU_PDI_CAP_LEN)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: NVIDIA DVSEC3 PDI capability length 0x%x is smaller than expected 0x%x\n",
                  dvsec_length, NV_PCI_DVSEC_GPU_PDI_CAP_LEN);
        return NV_ERR_INVALID_DATA;
    }

    /* Verify that the DVSEC offset is within the extended capability space. */
    if (dvsec_offset > (NV_PCI_EXT_CAP_END_OFFSET - NV_PCI_DVSEC_GPU_PDI_CAP_LEN))
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: NVIDIA DVSEC3 PDI capability offset 0x%x cannot contain expected length 0x%x\n",
                  dvsec_offset, NV_PCI_DVSEC_GPU_PDI_CAP_LEN);
        return NV_ERR_INVALID_OFFSET;
    }

    rc = pci_read_config_dword(pdev,
                               (dvsec_offset + NV_PCI_DVSEC_GPU_PDI_LOW_OFFSET),
                               &pdi_low);
    if (rc != 0)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Failed to read PDI low DWORD from NVIDIA DVSEC3 at offset 0x%x, rc 0x%x\n",
                  dvsec_offset, rc);
        return NV_ERR_INVALID_READ;
    }

    rc = pci_read_config_dword(pdev,
                               (dvsec_offset + NV_PCI_DVSEC_GPU_PDI_HIGH_OFFSET),
                               &pdi_high);
    if (rc != 0)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Failed to read PDI high DWORD from NVIDIA DVSEC3 at offset 0x%x, rc 0x%x\n",
                  dvsec_offset, rc);
        return NV_ERR_INVALID_READ;
    }

    pdi_value = (((u64)pdi_high) << 32) | (u64)pdi_low;

    /* Validate the PDI. */
    if ((pdi_value == 0) || (pdi_value == NV_U64_MAX))
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Invalid PDI value 0x%llx found in NVIDIA DVSEC3\n",
                  pdi_value);
        return NV_ERR_NOT_SUPPORTED;
    }

    *pdi = pdi_value;
    return NV_OK;
}

static void check_for_bound_driver(struct pci_dev *pci_dev)
{
    if (pci_dev->dev.driver)
    {
        const char *driver_name = pci_dev->dev.driver->name;

        nv_printf(NV_DBG_WARNINGS, "NVRM: GPU %04x:%02x:%02x.%x is already "
            "bound to %s.\n",
            NV_PCI_DOMAIN_NUMBER(pci_dev), NV_PCI_BUS_NUMBER(pci_dev),
            NV_PCI_SLOT_NUMBER(pci_dev), PCI_FUNC(pci_dev->devfn),
            driver_name ? driver_name : "another driver"
        );
    }
}

void NV_API_CALL nv_pci_cxl_set_caching(nv_state_t *nv, NvBool cache_enable)
{
#if defined(PCI_DVSEC_CXL_DEVCAP_CACHE_CAPABLE)
    //
    // TODO: Bug 4921794, add proper conftest once these macros are added to upstream kernel
    // currently CXL headers are not present in upstream
    //
    u16 dvsec = 0;
    u16 cap;
    u16 reg;
    u16 rc;
    nv_linux_state_t *nvl = NV_GET_NVL_FROM_NV_STATE(nv);
    struct pci_dev *pci_dev = nvl->pci_dev;

#if NV_IS_EXPORT_SYMBOL_GPL_pci_find_dvsec_capability
    dvsec = pci_find_dvsec_capability(pci_dev, PCI_VENDOR_ID_CXL,
                                      PCI_DVSEC_CXL_DEVICE);
#endif

    if (!dvsec)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: Invalid CXL DVSEC\n");
        return;
    }

    rc = pci_read_config_word(pci_dev, dvsec + PCI_DVSEC_CXL_DEVCAP, &cap);

    if (rc)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to read PCI_DVSEC_CXL_DEVCAP rc 0x%x\n", rc);
        return;
    }

    if (!(cap & PCI_DVSEC_CXL_DEVCAP_CACHE_CAPABLE))
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: CXL device not CACHE capable\n");
        return;
    }

    rc = pci_read_config_word(pci_dev, dvsec + PCI_DVSEC_CXL_DEVCTL2, &reg);

    if (rc)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to read PCI_DVSEC_CXL_DEVCTL2 rc 0x%x\n", rc);
        return;
    }

    // Disable caching and do WB &I
    if (!cache_enable)
    {
        nv_printf(NV_DBG_INFO, "NVRM: WB+I and Disabling CXL caching\n");

        reg |= PCI_DVSEC_CXL_DEVCTL2_DISABLE_CACHING;
        pci_write_config_word(pci_dev, dvsec + PCI_DVSEC_CXL_DEVCTL2, reg);

        if (cap & PCI_DVSEC_CXL_DEVCAP_CACHE_WB_INVALIDATE)
        {
            reg |= PCI_DVSEC_CXL_DEVCTL2_INIT_CACHE_WB_INVALIDATE;
            pci_write_config_word(pci_dev, dvsec + PCI_DVSEC_CXL_DEVCTL2, reg);
        }
    }
    // Enable caching
    else
    {
        nv_printf(NV_DBG_INFO, "NVRM: Enabling CXL caching\n");

        reg &= ~PCI_DVSEC_CXL_DEVCTL2_DISABLE_CACHING;
        pci_write_config_word(pci_dev, dvsec + PCI_DVSEC_CXL_DEVCTL2, reg);
    }

#endif
    return;
}

/* make sure the pci_driver called probe for all of our devices.
 * we've seen cases where rivafb claims the device first and our driver
 * doesn't get called.
 */
int
nv_pci_count_devices(void)
{
    struct pci_dev *pci_dev;
    int count = 0;

    if (NVreg_RegisterPCIDriver == 0)
    {
        return 0;
    }

    pci_dev = pci_get_class(PCI_CLASS_DISPLAY_VGA << 8, NULL);
    while (pci_dev)
    {
        if (rm_is_supported_pci_device(
                PCI_BASE_CLASS_DISPLAY,
                PCI_CLASS_DISPLAY_VGA & 0xFF,
                pci_dev->vendor,
                pci_dev->device,
                pci_dev->subsystem_vendor,
                pci_dev->subsystem_device,
                NV_TRUE /* print_legacy_warning */))
        {
            check_for_bound_driver(pci_dev);
            count++;
        }
        pci_dev = pci_get_class(PCI_CLASS_DISPLAY_VGA << 8, pci_dev);
    }

    pci_dev = pci_get_class(PCI_CLASS_DISPLAY_3D << 8, NULL);
    while (pci_dev)
    {
        if (rm_is_supported_pci_device(
                (pci_dev->class >> 16) & 0xFF,
                (pci_dev->class >> 8) & 0xFF,
                pci_dev->vendor,
                pci_dev->device,
                pci_dev->subsystem_vendor,
                pci_dev->subsystem_device,
                NV_TRUE /* print_legacy_warning */))
        {
            check_for_bound_driver(pci_dev);
            count++;
        }
        pci_dev = pci_get_class(PCI_CLASS_DISPLAY_3D << 8, pci_dev);
    }

    return count;
}

/*
 * On coherent platforms that support BAR1 mappings for GPUDirect RDMA,
 * dma-buf and nv-p2p subsystems need to ensure the 2 devices belong to
 * the same IOMMU group. If the importer device doesn't have an IOMMU
 * group assigned, at least check if the GPU and importer are under the same
 * root port.
 */
NvBool nv_pci_is_valid_topology_for_direct_pci(
    nv_state_t     *nv,
    struct pci_dev *peer
)
{
    struct pci_dev *pdev0 = to_pci_dev(nv->dma_dev->dev);
    struct pci_dev *pdev1 = peer;

    if (!nv->coherent)
    {
        return NV_FALSE;
    }

    if (pdev0->dev.iommu_group == pdev1->dev.iommu_group)
        return NV_TRUE;

    if (pdev1->dev.iommu_group == NULL)
        return nv_pci_has_common_pci_switch(nv, peer);

    return NV_FALSE;
}

NvBool nv_pci_has_common_pci_switch(
    nv_state_t     *nv,
    struct pci_dev *peer
)
{
    struct pci_dev *pci_dev0, *pci_dev1;

    pci_dev0 = pci_upstream_bridge(to_pci_dev(nv->dma_dev->dev));

    while (pci_dev0 != NULL)
    {
        pci_dev1 = pci_upstream_bridge(peer);

        while (pci_dev1 != NULL)
        {
            if (pci_dev0 == pci_dev1)
                return NV_TRUE;

            pci_dev1 = pci_upstream_bridge(pci_dev1);
        }

        pci_dev0 = pci_upstream_bridge(pci_dev0);
    }

    return NV_FALSE;
}

NvBool NV_API_CALL nv_grdma_pci_topology_supported(
    nv_state_t      *nv,
    nv_dma_device_t *dma_peer
)
{
    //
    // Skip topo check on coherent platforms since
    // NIC can map over C2C anyway and PCIe topology shouldn't matter.
    //
    if (nv->coherent)
    {
        return NV_TRUE;
    }

    //
    // Allow RDMA by default on passthrough VMs and vGPU guests.
    // Guest RM sees the virtual chipset, not the host, so the P2P table
    // is not a valid topology signal.
    //
    if ((nv->flags & (NV_FLAG_PASSTHRU | NV_FLAG_VGPU_GUEST)) != 0)
        return NV_TRUE;

    //
    // Only allow RDMA on unsupported chipsets if there exists
    // a common PCI switch between the GPU and the other device
    //
    if ((nv->flags & NV_FLAG_PCI_P2P_UNSUPPORTED_CHIPSET) != 0)
        return nv_pci_has_common_pci_switch(nv, to_pci_dev(dma_peer->dev));

    return NV_TRUE;
}

static NvBool
nv_pci_read_tdisp_tdi_state
(
    struct pci_dev *pci_dev,
    NvU32          *dvsec0,
    NvU32          *tdi_state
)
{
    int ret;

    *dvsec0 = 0xffffffffU;
    *tdi_state = 0U;

    ret = pci_read_config_dword(
        pci_dev,
        NV_TDISP_AER_DVSEC0_OFFSET,
        dvsec0);

    if ((ret != PCIBIOS_SUCCESSFUL) || (*dvsec0 == 0xffffffffU))
        return NV_FALSE;

    *tdi_state = NV_TDISP_AER_TDI_STATE(*dvsec0);
    return NV_TRUE;
}

static void
nv_pci_report_error
(
    struct pci_dev *pci_dev,
    NvU32           xid,
    const char     *format,
    ...
)
{
    va_list ap;

    va_start(ap, format);
    nv_report_error(pci_dev, xid, format, ap);
    va_end(ap);
}

static void
nv_pci_report_tdisp_error
(
    struct pci_dev  *pci_dev,
    nv_linux_state_t *nvl
)
{
    nv_state_t *nv = NV_STATE_PTR(nvl);
    NvU32 dvsec0;
    NvU32 tdi_state;

    if (!nv_pci_read_tdisp_tdi_state(pci_dev, &dvsec0, &tdi_state))
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "TDISP state unavailable during PCIe DPC containment\n");
        return;
    }

    if (tdi_state != NV_TDISP_AER_TDI_STATE_ERROR)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "PCIe DPC containment with TDI state=%u, DVSEC0=0x%08x\n",
                      tdi_state, dvsec0);
        return;
    }

    NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                  "TDISP ERROR during PCIe DPC containment: DVSEC0=0x%08x\n",
                  dvsec0);
    nv_pci_report_error(pci_dev,
                        NV_TDISP_AER_XID,
                        "TDISP ERROR detected during PCIe DPC containment, "
                        "DVSEC0=0x%08x, TDI_STATE=ERROR",
                        dvsec0);
}

static pci_ers_result_t
nv_pci_error_detected
(
    struct pci_dev         *pci_dev,
    nv_pci_channel_state_t  state
)
{
    //
    // Called under device_lock from the PCI error-recovery path. .remove and
    // .shutdown take the same lock, so once pci_get_drvdata returns a matching
    // nvl, that nvl and its embedded nv_state_t remain valid for this callback.
    //
    nv_linux_state_t *nvl = pci_get_drvdata(pci_dev);
    nv_state_t *nv;

    if ((nvl == NULL) || (nvl->pci_dev != pci_dev))
        return PCI_ERS_RESULT_DISCONNECT;

    nv = NV_STATE_PTR(nvl);

    if (state == pci_channel_io_normal)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv,
                      "Nonfatal PCIe error detected; continuing recovery\n");
        return PCI_ERS_RESULT_CAN_RECOVER;
    }

    //
    // The GPU is off the bus. Fence RM API entry before anything else can
    // touch the device; see NV_IS_DEVICE_INACCESSIBLE().
    //
    // The flag is set so when GPU is unfrozen we still want to prevent accesses
    //
    nv->flags |= NV_FLAG_IN_PCIE_ERROR_RECOVERY;

    /*
     * Review-only PoC: DPC may already have made endpoint configuration
     * space inaccessible. Attempt exactly one DVSEC0 read and fail closed
     * when it fails or returns all ones. Never access BAR0, submit DMA, or
     * call osHandleGpuLost() from this callback.
     */
    if ((state == pci_channel_io_frozen) && os_tdisp_enabled &&
        (atomic_cmpxchg(&nvl->tdisp_aer_reported, 0, 1) == 0))
    {
        nv_pci_report_tdisp_error(pci_dev, nvl);
    }

    if (state == pci_channel_io_frozen)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "Fatal PCIe error detected; GPU marked inaccessible\n");
        //
        // NEED_RESET rather than DISCONNECT: pcie_do_recovery() broadcasts
        // slot_reset only when the merged status is exactly NEED_RESET.
        //
        return PCI_ERS_RESULT_NEED_RESET;
    }

    if (state == pci_channel_io_perm_failure)
    {
        //
        // Also reached as a consequence of our own DISCONNECT vote from
        // slot_reset: the kernel's recovery failure path re-enters
        // error_detected with a permanent failure state.
        //
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "PCIe link reported as permanently failed; GPU remains inaccessible\n");
    }
    else
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "Unrecognized PCIe channel state %u; treating as fatal and marking GPU inaccessible\n",
                      (unsigned)state);
    }

    return PCI_ERS_RESULT_DISCONNECT;
}

static pci_ers_result_t
nv_pci_slot_reset
(
    struct pci_dev *pci_dev
)
{
    nv_linux_state_t *nvl;
    nv_state_t *nv;
    u32 id;
    u32 expected_id;

    /*
     * Kernels without commit 45bc82563d55 ("PCI/ERR: Update device error_state
     * already after reset", v6.18) restore error_state only from report_resume,
     * which our DISCONNECT vote skips. Perform the frozen -> normal transition
     * here so the device does not read as pci_channel_offline() forever.
     * cmpxchg both matches how the PCI core owns this field and can never
     * clobber pci_channel_io_perm_failure, and it is a harmless no-op where the
     * core has already done the transition.
     */
    cmpxchg(&pci_dev->error_state, pci_channel_io_frozen,
            pci_channel_io_normal);

    //
    // Called under device_lock from the PCI error-recovery path. .remove and
    // .shutdown take the same lock, so once pci_get_drvdata returns a matching
    // nvl, that nvl and its embedded nv_state_t remain valid for this callback.
    //
    nvl = pci_get_drvdata(pci_dev);
    if ((nvl == NULL) || (nvl->pci_dev != pci_dev))
        return PCI_ERS_RESULT_DISCONNECT;

    nv = NV_STATE_PTR(nvl);

    expected_id = (u32)pci_dev->vendor | ((u32)pci_dev->device << 16);
    if (pci_bus_read_config_dword(pci_dev->bus, pci_dev->devfn,
                                  PCI_VENDOR_ID, &id) != 0)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "PCI identity validation failed after slot reset (config read failed, expected=0x%08x)\n",
                      expected_id);
        return PCI_ERS_RESULT_DISCONNECT;
    }

    if (id != expected_id)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "PCI identity validation failed after slot reset (id=0x%08x, expected=0x%08x)\n",
                      id, expected_id);
        return PCI_ERS_RESULT_DISCONNECT;
    }

    /*
     * The link reset left the function at post-reset defaults, and neither the
     * kernel's recovery path nor a later rebind reprograms the BARs, so restore
     * the snapshot taken during probe. Bus mastering stays off so the lost GPU
     * cannot DMA, and the state is resaved that way so a subsequent
     * pci_reset_function() does not bring it back.
     */
    pci_restore_state(pci_dev);
    pci_clear_master(pci_dev);

    if (pci_save_state(pci_dev) != 0)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                      "Failed to resave PCI config state after slot reset\n");
    }

    NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                  "PCIe link reset after DPC/AER containment. The GPU is no longer usable and requires a reset before it will accept new work.\n");

    //
    // DISCONNECT so Linux never resumes this RM instance. Recovery is an
    // operator-driven unbind, sysfs reset and rebind.
    //
    return PCI_ERS_RESULT_DISCONNECT;
}

static const struct pci_error_handlers nv_pci_error_handlers = {
    .error_detected = nv_pci_error_detected,
    .slot_reset     = nv_pci_slot_reset,
};

#if defined(CONFIG_PM)
extern struct dev_pm_ops nv_pm_ops;
#endif

struct pci_driver nv_pci_driver = {
    .name      = MODULE_NAME,
    .id_table  = nv_pci_table,
    .probe     = nv_pci_probe,
    .remove    = nv_pci_remove,
    .shutdown  = nv_pci_shutdown,
#if defined(NV_USE_VFIO_PCI_CORE) && \
  defined(NV_PCI_DRIVER_HAS_DRIVER_MANAGED_DMA)
    .driver_managed_dma = NV_TRUE,
#endif
#if defined(CONFIG_PM)
    .driver.pm = &nv_pm_ops,
#endif
#if NV_PCI_ASYNC_PROBE_SUPPORTED
    .driver.probe_type = PROBE_PREFER_ASYNCHRONOUS,
#else
    .driver.probe_type = PROBE_FORCE_SYNCHRONOUS,
#endif
};

void nv_pci_wait_for_probe_complete(void)
{
    if (NVreg_RegisterPCIDriver == 0)
    {
        return;
    }

#if NV_PCI_ASYNC_PROBE_SUPPORTED
    /*
     * With PROBE_PREFER_ASYNCHRONOUS, pci_register_driver() may return
     * before all probes complete. Wait for all pending probes to finish
     * so that num_probed_nv_devices and num_nv_devices are final before
     * post-registration validation in nvidia_init_module().
     *
     * wait_for_device_probe() is system-wide (not NVIDIA-specific) but
     * is the standard kernel API for this purpose.
     */
    wait_for_device_probe();
#endif
}

void nv_pci_unregister_driver(void)
{
    if (NVreg_RegisterPCIDriver == 0)
    {
        return;
    }
    return pci_unregister_driver(&nv_pci_driver);
}

int nv_pci_register_driver(void)
{
    int rc;

    if (NVreg_RegisterPCIDriver == 0)
    {
        return 0;
    }

    // Grow BAR1 geometry before any GPU binds, so probe-time assignment
    // sees the final layout.  No-op unless an armed manifest requests a
    // larger BAR1 than the BIOS placed (see nv_resize_bars_before_bind).
    nv_resize_bars_before_bind();

    //
    // Attach the error handlers here rather than statically, so that with the
    // feature disabled the kernel sees a handler-less driver and behaves exactly
    // as it did before these callbacks existed.
    //
    if (NVreg_EnablePCIeErrorRecovery != 0)
    {
        nv_pci_driver.err_handler = &nv_pci_error_handlers;
    }

    smp_store_release(&nv_pci_driver_registration_in_progress, NV_TRUE);

    rc = pci_register_driver(&nv_pci_driver);

    if (rc == 0)
    {
        nv_pci_wait_for_probe_complete();
    }

    smp_store_release(&nv_pci_driver_registration_in_progress, NV_FALSE);

    return rc;
}
