/*
 * SPDX-FileCopyrightText: Copyright (c) 1999-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

/*
 * Module linkage and device attach/detach.
 *
 * The driver binds to NVIDIA PCI display controllers and to one pseudo node
 * (declared in nvidia.conf) that carries the control device, the capability
 * nodes and the NVLink/NVSwitch control nodes.  RM itself is brought up on
 * the first attach of any node, because driver.conf properties (the NVreg_*
 * registry keys) are only readable through a dev_info node.
 */

#include "nv-illumos.h"
/* Real RM companion, retained by the SunOS-only export root. The frontend
 * uses kernel-open/common/inc/nv.h, not RM's private nv.h include route. */
extern NvBool NV_API_CALL rm_sysmem_owners_pending(void);
extern NvBool nv_vmm_close_pending(void);
extern int nv_vmm_retry_closed(void);
#include "nv-console-range.h"
#include "nv-reg.h"

#include <sys/pci_cap.h>
#include <sys/framebuffer.h>

const NvBool nv_is_rm_firmware_supported_os = NV_TRUE;

nv_illumos_state_t   nv_ctl_device;
nv_illumos_state_t  *nv_illumos_devices;
krwlock_t            nv_illumos_devices_lock;
krwlock_t            nv_adapter_state_lock;
dev_info_t          *nv_ctl_dip;
struct os_work_queue nv_global_queue;

/*
 * Every interrupt consumer (RM spinlocks, event queues) is initialized at
 * this priority, and the driver sets its interrupts to it, so the locks are
 * safe to take from the top half.
 */
uint_t nv_intr_pri = 5;

static kmutex_t        nv_global_lock;
static NvBool          nv_rm_initialized;
static nvidia_stack_t *nv_init_sp;
static uint32_t        nv_minor_bitmap;

extern void nv_pci_handles_init(void);
extern void nv_pci_handles_fini(void);
extern void *nv_pci_handle_for_dip(dev_info_t *);
extern NvBool nv_pci_is_primary_vga(nv_illumos_state_t *);
extern NV_STATUS nv_parse_per_device_binary_option_string(nvidia_stack_t *,
    nv_state_t *);
extern void nvidia_modeset_probe(nv_illumos_state_t *);
extern void nvidia_modeset_remove(NvU32 gpu_id);
extern void nv_report_error_init(void);
extern void nv_report_error_fini(void);
extern void nv_modeset_interface_init(void);
extern void nv_modeset_interface_fini(void);

/*
 * Physical attach is deliberately observable on the serial console.  These
 * fixed milestones contain no pointers or private firmware data.  They make
 * a stopped attach distinguishable from a machine that was paused by a
 * serial BREAK before the next experiment changes any recovery policy.
 */
#define NV_ATTACH_DIAG(dip, stage) \
    dev_err((dip), CE_NOTE, "RTX615_ATTACH_DIAG %s", (stage))

/*
 * The RM object uses this only in private diagnostic builds.  Keep the
 * transport in the illumos wrapper so early RM initialization does not
 * depend on NVLOG or the RM debug subsystem being ready.
 */
void
nv_attach_diag_rm(const char *stage, NvU32 value)
{
    cmn_err(CE_NOTE, "RTX615_RM_DIAG %s %u", stage, value);
}

/* Whether any attached GPU does, or does not, support ATS; read by UVM. */
NvBool nv_ats_supported;
NvBool nv_non_ats_device_present;

static NvBool
nv_lock_init_locks(nvidia_stack_t *sp, nv_state_t *nv)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);

    sema_init(&nvis->ldata_lock, 1, NULL, SEMA_DRIVER, NULL);
    sema_init(&nvis->mmap_lock, 1, NULL, SEMA_DRIVER, NULL);
    mutex_init(&nvis->timer_lock, NULL, MUTEX_DRIVER, NULL);
    nvis->usage_count = 0;

    return rm_init_event_locks(sp, nv);
}

static void
nv_lock_destroy_locks(nvidia_stack_t *sp, nv_state_t *nv)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);

    rm_destroy_event_locks(sp, nv);
    mutex_destroy(&nvis->timer_lock);
    sema_destroy(&nvis->mmap_lock);
    sema_destroy(&nvis->ldata_lock);
}

static NvBool
nv_init_on_probe(nv_state_t *nv)
{
    switch (NVreg_GpuInitOnProbe)
    {
        case NV_GPU_INIT_ON_PROBE_FORCE_OFF:
            return NV_FALSE;
        case NV_GPU_INIT_ON_PROBE_FORCE_ON:
            return NV_TRUE;
        case NV_GPU_INIT_ON_PROBE_AUTO:
            return !nv->is_tegra_pci_igpu && !os_cc_enabled;
        default:
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                "Init-on-probe: invalid NVreg_GpuInitOnProbe=%u; falling back to disabled\n",
                NVreg_GpuInitOnProbe);
            return NV_FALSE;
    }
}

static int
nv_global_init(dev_info_t *dip)
{
    nvidia_stack_t *sp = NULL;
    NvU32 data;
    int rc;

    ASSERT(MUTEX_HELD(&nv_global_lock));
    NV_ATTACH_DIAG(dip, "G00 global-init-enter");

    if (nv_rm_initialized)
    {
        NV_ATTACH_DIAG(dip, "G01 global-init-already-complete");
        return (0);
    }

    nv_registry_load(dip);
    NV_ATTACH_DIAG(dip, "G02 registry-loaded");

    if (nv_stack_alloc(&sp) != 0)
    {
        nv_registry_unload();
        return (ENOMEM);
    }
    NV_ATTACH_DIAG(dip, "G03 stack-ready");

    nv_pci_handles_init();
    nv_dma_init();
    NV_ATTACH_DIAG(dip, "G04 pci-dma-global-ready");

    rc = nv_queue_init(&nv_global_queue, "nvidia_queue");
    if (rc != 0)
        goto fail_queue;
    NV_ATTACH_DIAG(dip, "G05 global-queue-ready");

    rc = nv_caps_init();
    if (rc != 0)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to initialize capabilities.\n");
        goto fail_caps;
    }
    NV_ATTACH_DIAG(dip, "G06 capabilities-ready");

    rc = nv_caps_imex_init();
    if (rc != 0)
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to initialize IMEX channels.\n");
        goto fail_imex;
    }
    NV_ATTACH_DIAG(dip, "G07 imex-ready");

    rc = nvlink_drivers_init();
    if (rc != 0)
        goto fail_nvlink;
    NV_ATTACH_DIAG(dip, "G08 nvlink-ready");


    NV_ATTACH_DIAG(dip, "G09 rm-init-begin");
    if (!rm_init_rm(sp))
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: rm_init_rm() failed!\n");
        rc = EIO;
        goto fail_rm;
    }
    NV_ATTACH_DIAG(dip, "G10 rm-init-complete");

    nv_ctl_device.nv_state.os_state = &nv_ctl_device;
    nv_ctl_device.nv_state.flags = NV_FLAG_CONTROL;
    if (!nv_lock_init_locks(sp, NV_STATE_PTR(&nv_ctl_device)))
    {
        rc = ENOMEM;
        goto fail_locks;
    }
    NV_ATTACH_DIAG(dip, "G11 control-locks-ready");

    if (rm_read_registry_dword(sp, NV_STATE_PTR(&nv_ctl_device),
            NV_DMA_REMAP_PEER_MMIO, &data) == NV_OK)
        nv_dma_remap_peer_mmio = data;

    nv_printf(NV_DBG_ERRORS, "NVRM: loading %s\n", pNVRM_ID);

    nv_init_sp = sp;
    nv_rm_initialized = NV_TRUE;
    NV_ATTACH_DIAG(dip, "G12 global-init-success");
    return (0);

fail_locks:
    rm_shutdown_rm(sp);
fail_rm:
    nvlink_drivers_exit();
fail_nvlink:
    nv_caps_imex_fini();
fail_imex:
    nv_caps_fini();
fail_caps:
    nv_queue_fini(&nv_global_queue);
fail_queue:
    NV_ATTACH_DIAG(dip, "GF global-init-failure");
    nv_dma_fini();
    nv_pci_handles_fini();
    nv_stack_free(sp);
    nv_registry_unload();
    return (rc);
}

static void
nv_global_fini(void)
{
    nvidia_stack_t *sp = nv_init_sp;

    if (!nv_rm_initialized)
        return;

    (void) os_flush_work_queue(&nv_global_queue, NV_TRUE);
    nv_lock_destroy_locks(sp, NV_STATE_PTR(&nv_ctl_device));
    rm_shutdown_rm(sp);
    nvlink_drivers_exit();
    nv_caps_imex_fini();
    nv_caps_fini();
    nv_queue_fini(&nv_global_queue);
    nv_dma_fini();
    nv_pci_handles_fini();
    nv_stack_free(sp);
    nv_init_sp = NULL;
    nv_registry_unload();
    nv_rm_initialized = NV_FALSE;
}

/*
 * RM starts when the first nvidia instance attaches, not at _init, so
 * nvidia-uvm checks this before it calls into RM.
 */
NvBool
nv_rm_is_initialized(void)
{
    NvBool ret;

    mutex_enter(&nv_global_lock);
    ret = nv_rm_initialized;
    mutex_exit(&nv_global_lock);

    return (ret);
}

static NvBool
nv_dip_is_pseudo(dev_info_t *dip)
{
    return (strcmp(ddi_node_name(ddi_get_parent(dip)), "pseudo") == 0);
}

static int
nv_attach_ctl(dev_info_t *dip)
{
    if (nv_ctl_dip != NULL)
    {
        dev_err(dip, CE_WARN, "control node already attached");
        return (DDI_FAILURE);
    }

    if (ddi_create_minor_node(dip, "nvidiactl", S_IFCHR, NV_MINOR_CTL,
            NV_DDI_NT_NVIDIA, 0) != DDI_SUCCESS)
        return (DDI_FAILURE);

    nv_ctl_device.dip = dip;
    nv_ctl_device.instance = ddi_get_instance(dip);
    nv_ctl_dip = dip;

    nv_caps_attach(dip);
    nvlink_ctl_attach(dip);

    ddi_report_dev(dip);
    return (DDI_SUCCESS);
}

static int
nv_detach_ctl(dev_info_t *dip)
{
    if (nv_ctl_device.usage_count != 0 || nv_illumos_devices != NULL)
        return (DDI_FAILURE);

    if (nvlink_ctl_detach(dip) != DDI_SUCCESS)
        return (DDI_FAILURE);

    nv_caps_detach();
    ddi_remove_minor_node(dip, NULL);
    (void) ddi_prop_remove_all(dip);
    nv_ctl_dip = NULL;
    nv_ctl_device.dip = NULL;
    return (DDI_SUCCESS);
}

static int
nv_assign_minor(nv_illumos_state_t *nvis)
{
    int i;

    for (i = 0; i < NV_MAX_DEVICES; i++)
    {
        if ((nv_minor_bitmap & (1U << i)) == 0)
        {
            nv_minor_bitmap |= (1U << i);
            nvis->minor_num = i;
            return (0);
        }
    }

    return (ENOSPC);
}

/* Only the GPU containing the bootloader's scanout may own /dev/fb. */
static void
nv_console_attach(nv_illumos_state_t *nvis)
{
    gfxp_fb_softc_ptr_t fb;
    if (!nv_is_boot_console(NV_STATE_PTR(nvis)))
        return;

    /* The GPU is already openable, so publish the softc only once ready. */
    fb = gfxp_fb_softc_alloc();
    if (fb == NULL)
        return;
    if (gfxp_fb_attach(nvis->dip, DDI_ATTACH, fb) != DDI_SUCCESS)
    {
        gfxp_fb_softc_free(fb);
        dev_err(nvis->dip, CE_WARN, "boot framebuffer console attach failed");
        return;
    }

    membar_producer();
    nvis->console_fb = fb;
}

static void
nv_console_detach(nv_illumos_state_t *nvis)
{
    if (nvis->console_fb == NULL)
        return;

    (void) gfxp_fb_detach(nvis->dip, DDI_DETACH, nvis->console_fb);
    gfxp_fb_softc_free(nvis->console_fb);
    nvis->console_fb = NULL;
}

static int
nv_attach_gpu(dev_info_t *dip)
{
    nv_illumos_state_t *nvis;
    nv_state_t *nv;
    nvidia_stack_t *sp = NULL;
    ddi_acc_handle_t cfg;
    uint16_t vendor, device, subvendor, subdevice, cmd;
    uint8_t class, subclass;
    NvU8 bus, slot, func;
    char name[32];
    int rc;

    NV_ATTACH_DIAG(dip, "A00 enter");
    if (pci_config_setup(dip, &cfg) != DDI_SUCCESS)
        return (DDI_FAILURE);
    NV_ATTACH_DIAG(dip, "A01 pci-config-ready");

    vendor = pci_config_get16(cfg, PCI_CONF_VENID);
    device = pci_config_get16(cfg, PCI_CONF_DEVID);
    subvendor = pci_config_get16(cfg, PCI_CONF_SUBVENID);
    subdevice = pci_config_get16(cfg, PCI_CONF_SUBSYSID);
    class = pci_config_get8(cfg, PCI_CONF_BASCLASS);
    subclass = pci_config_get8(cfg, PCI_CONF_SUBCLASS);
    NV_ATTACH_DIAG(dip, "A02 pci-identifiers-read");

    if (nv_pci_dip_bdf(dip, &bus, &slot, &func) != DDI_SUCCESS)
    {
        pci_config_teardown(&cfg);
        return (DDI_FAILURE);
    }
    NV_ATTACH_DIAG(dip, "A03 bdf-ready");

    if (nv_stack_alloc(&sp) != 0)
    {
        pci_config_teardown(&cfg);
        return (DDI_FAILURE);
    }
    NV_ATTACH_DIAG(dip, "A04 stack-ready");

    NV_ATTACH_DIAG(dip, "A05 bar-firewall-begin");
    if (!rm_wait_for_bar_firewall(sp, 0, bus, slot, func, device, subdevice))
    {
        nv_printf(NV_DBG_ERRORS, "NVRM: failed to wait for bar firewall to lower\n");
        goto fail_early;
    }
    NV_ATTACH_DIAG(dip, "A06 bar-firewall-complete");

    if (!rm_is_supported_pci_device(class, subclass, vendor, device,
            subvendor, subdevice, NV_FALSE))
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: ignoring the legacy GPU %04x:%02x:%02x.%x\n",
            0, bus, slot, func);
        goto fail_early;
    }
    NV_ATTACH_DIAG(dip, "A07 pci-device-supported");

    nvis = kmem_zalloc(sizeof (*nvis), KM_SLEEP);
    nv = NV_STATE_PTR(nvis);

    nvis->dip = dip;
    nvis->pci_dev.dip = dip;
    nvis->pci_dev.dev.dip = dip;
    nvis->instance = ddi_get_instance(dip);
    nvis->pci_cfg = cfg;
    (void) memcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", 15);

    nv->os_state = nvis;
    nv->pci_info.domain = 0;
    nv->pci_info.bus = bus;
    nv->pci_info.slot = slot;
    nv->pci_info.function = func;
    nv->pci_info.vendor_id = vendor;
    nv->pci_info.device_id = device;
    nv->subsystem_id = subdevice;
    nv->subsystem_vendor = subvendor;
    nv->interrupt_line = pci_config_get8(cfg, PCI_CONF_ILINE);
    nv->cpu_numa_node_id = -1;
    nv->ats_support = NV_FALSE;
    NV_ATTACH_DIAG(dip, "A08 state-ready");

    NV_ATTACH_DIAG(dip, "A09 bar-map-begin");
    if (nv_pci_map_bars(nvis) != 0)
    {
        dev_err(dip, CE_WARN, "no usable BARs assigned");
        goto fail_free;
    }
    NV_ATTACH_DIAG(dip, "A10 bars-mapped");

    nv->handle = nv_pci_handle_for_dip(dip);
    if (nv->handle == NULL)
        goto fail_free;
    NV_ATTACH_DIAG(dip, "A11 pci-handle-ready");

    nvis->dma_dev.dip = dip;
    nvis->dma_dev.nvis = nvis;
    nvis->dma_dev.addressable_range.start = 0;
    nvis->dma_dev.addressable_range.limit = 0xffffffffULL;
    nvis->niso_dma_dev = nvis->dma_dev;
    nv->dma_dev = &nvis->dma_dev;
    nv->niso_dma_dev = &nvis->niso_dma_dev;
    nv->dma_mask = 0xffffffffULL;

    if (nv_pending_retry(dip) != NV_OK ||
        nv_dma_detect_remap(dip, &nvis->dma_remap) != NV_OK)
        goto fail_free;
    NV_ATTACH_DIAG(dip, "A12 dma-policy-ready");
    if (nvis->dma_remap)
        dev_err(dip, CE_CONT, "?DMA is remapped by an IOMMU\n");

    /* Enable memory decode and bus mastering. */
    cmd = pci_config_get16(cfg, PCI_CONF_COMM);
    pci_config_put16(cfg, PCI_CONF_COMM, cmd | PCI_COMM_MAE | PCI_COMM_ME);
    NV_ATTACH_DIAG(dip, "A13 pci-decode-busmaster-enabled");

    if (!nv_lock_init_locks(sp, nv))
        goto fail_free;
    NV_ATTACH_DIAG(dip, "A14 locks-ready");

    NV_ATTACH_DIAG(dip, "A15 rm-device-check-begin");
    if (rm_is_supported_device(sp, nv) != NV_OK)
        goto fail_locks;
    NV_ATTACH_DIAG(dip, "A16 rm-device-supported");

    NV_ATTACH_DIAG(dip, "A17 private-state-begin");
    if (!rm_init_private_state(sp, nv))
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "rm_init_private_state() failed!\n");
        goto fail_locks;
    }
    NV_ATTACH_DIAG(dip, "A18 private-state-ready");

    if (nv->regs->cpu_address == 0 || nv->regs->size == 0 ||
        nv->fb->cpu_address == 0 || nv->fb->size == 0)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
            "BAR0 or BAR1 has no address assigned; check BIOS PCI resource settings\n");
        goto fail_private;
    }
    NV_ATTACH_DIAG(dip, "A19 bar-addresses-ready");

    list_create(&nvis->open_files, sizeof (nv_illumos_file_private_t),
        offsetof(nv_illumos_file_private_t, open_link));
    nvis->all_mappings_revoked = NV_TRUE;
    nvis->safe_to_mmap = NV_TRUE;
    nvis->gpu_wakeup_callback_needed = NV_TRUE;

    nv->primary_vga = nv_pci_is_primary_vga(nvis);

    rm_init_dynamic_power_management(sp, nv, NV_FALSE);
    NV_ATTACH_DIAG(dip, "A20 dynamic-power-state-ready");

    NV_ATTACH_DIAG(dip, "A21 uuid-query-begin");
    rm_get_gpu_uuid_raw(sp, nv);
    NV_ATTACH_DIAG(dip, "A22 uuid-query-complete");

    (void) nv_parse_per_device_option_string(sp, nv);
    if (nv_parse_per_device_binary_option_string(sp, nv) != NV_OK)
    {
        NV_DEV_PRINTF(NV_DBG_WARNINGS, nv,
            "Per-device binary registry key parsing failed during attach\n");
    }
    NV_ATTACH_DIAG(dip, "A23 registry-options-complete");

    rm_set_rm_firmware_requested(sp, nv);
    NV_ATTACH_DIAG(dip, "A24 firmware-policy-recorded");

    /* Exclude the GPU if its UUID is in NVreg_ExcludedGpus. */
    {
        char *uuid = rm_get_gpu_uuid(sp, nv);

        if (uuid != NULL)
        {
            if (nv_is_uuid_in_gpu_exclusion_list(uuid) &&
                rm_exclude_adapter(sp, nv) == NV_OK)
            {
                nv->flags |= NV_FLAG_EXCLUDE;
                NV_DEV_PRINTF(NV_DBG_INFO, nv, "Excluded %s\n", uuid);
            }
            os_free_mem(uuid);
        }
    }
    NV_ATTACH_DIAG(dip, "A25 exclusion-check-complete");

    rw_enter(&nv_illumos_devices_lock, RW_WRITER);
    rc = nv_assign_minor(nvis);
    rw_exit(&nv_illumos_devices_lock);
    if (rc != 0)
    {
        dev_err(dip, CE_WARN, "too many NVIDIA GPUs");
        goto fail_pm;
    }
    NV_ATTACH_DIAG(dip, "A26 minor-assigned");

    (void) snprintf(name, sizeof (name), "nvidia%u", nvis->minor_num);
    if (ddi_create_minor_node(dip, name, S_IFCHR, nvis->minor_num,
            NV_DDI_NT_NVIDIA, 0) != DDI_SUCCESS)
        goto fail_minor;
    NV_ATTACH_DIAG(dip, "A27 minor-node-created");

    ddi_set_driver_private(dip, nvis);
    NV_ATTACH_DIAG(dip, "A28 driver-private-published");

    if (nv_init_on_probe(nv) && !(nv->flags & NV_FLAG_EXCLUDE))
    {
        NV_ATTACH_DIAG(dip, "A29 init-on-probe-begin");
        sema_p(&nvis->ldata_lock);
        rc = nv_start_device(nv, sp);
        sema_v(&nvis->ldata_lock);
        if (rc != 0)
        {
            nv_printf(NV_DBG_ERRORS,
                "NVRM: GPU %04x:%02x:%02x.%x init failed during attach (%d).\n",
                0, bus, slot, func, rc);
        }
        NV_ATTACH_DIAG(dip, "A30 init-on-probe-complete");
    }
    else
        NV_ATTACH_DIAG(dip, "A30 init-on-probe-skipped");

    rw_enter(&nv_illumos_devices_lock, RW_WRITER);
    nvis->next = nv_illumos_devices;
    nv_illumos_devices = nvis;
    rw_exit(&nv_illumos_devices_lock);
    NV_ATTACH_DIAG(dip, "A31 device-list-published");

    rm_notify_gpu_addition(sp, nv);
    NV_ATTACH_DIAG(dip, "A32 rm-addition-notified");

    nvidia_modeset_probe(nvis);
    NV_ATTACH_DIAG(dip, "A33 modeset-probe-complete");
    nvidia_i2c_probe(nvis);
    NV_ATTACH_DIAG(dip, "A34 i2c-probe-complete");

    rm_enable_dynamic_power_management(sp, nv);
    NV_ATTACH_DIAG(dip, "A35 dynamic-power-enabled");

    nv_console_attach(nvis);
    NV_ATTACH_DIAG(dip, "A36 console-check-complete");

    if (nv->ats_support)
        WRITE_ONCE(nv_ats_supported, NV_TRUE);
    else
        WRITE_ONCE(nv_non_ats_device_present, NV_TRUE);

    nv_stack_free(sp);
    ddi_report_dev(dip);
    NV_ATTACH_DIAG(dip, "A37 attach-success");
    return (DDI_SUCCESS);

fail_minor:
    rw_enter(&nv_illumos_devices_lock, RW_WRITER);
    nv_minor_bitmap &= ~(1U << nvis->minor_num);
    rw_exit(&nv_illumos_devices_lock);
fail_pm:
    rm_cleanup_dynamic_power_management(sp, nv);
    list_destroy(&nvis->open_files);
fail_private:
    rm_free_private_state(sp, nv);
fail_locks:
    nv_lock_destroy_locks(sp, nv);
fail_free:
    kmem_free(nvis, sizeof (*nvis));
fail_early:
    NV_ATTACH_DIAG(dip, "AF attach-failure");
    pci_config_teardown(&cfg);
    nv_stack_free(sp);
    return (DDI_FAILURE);
}

/* SPDX-License-Identifier: MIT */
static int
nv_detach_gpu(dev_info_t *dip)
{
    nv_illumos_state_t *nvis = ddi_get_driver_private(dip);
    nv_illumos_state_t **pp;
    nv_state_t *nv;
    nvidia_stack_t *sp = NULL;
    int rc = DDI_FAILURE;
    NvBool remove_modeset;
    NV_STATUS status;
    if (nv_vmm_retry_closed() != 0) return DDI_FAILURE;
    if (nvis == NULL || nv_stack_alloc(&sp) != 0) return DDI_FAILURE;
    nv = NV_STATE_PTR(nvis);
    rw_enter(&nv_illumos_devices_lock, RW_WRITER);
    /* No list lock may block on ldata. Lookups obey the same try rule. */
    if (!sema_tryp(&nvis->ldata_lock))
    {
        rw_exit(&nv_illumos_devices_lock);
        nv_stack_free(sp);
        return DDI_FAILURE;
    }
    if (nvis->detaching)
    {
        sema_v(&nvis->ldata_lock);
        rw_exit(&nv_illumos_devices_lock);
        nv_stack_free(sp);
        return DDI_FAILURE;
    }
    WRITE_ONCE(nvis->detaching, NV_TRUE);
    remove_modeset = !nvis->modeset_detach_done;
    rw_exit(&nv_illumos_devices_lock);
    sema_v(&nvis->ldata_lock);
    /* Reservation denies new opens, while NVKMS may drop its existing ref.
     * No list/ldata lock is held through this reentrant callback. */
    if (remove_modeset) nvidia_modeset_remove(nv->gpu_id);
    sema_p(&nvis->ldata_lock);
    nvis->modeset_detach_done = NV_TRUE;
    if (nvis->usage_count != 0 || nvis->console_open_count != 0) goto retained;
    /* Device/list/minors stay published throughout the bounded stop attempt.
     * Card-info reentry can take the reader lock; opens cannot take ldata. */
    if (nv_stop_device(nv, sp) != 0) goto retained;
    status = nv_cleanup_retry(nv);
    if (status != NV_OK)
    {
        WRITE_ONCE(nvis->cleanup_pending, NV_TRUE);
        nvis->cleanup_error = status;
        goto retained;
    }
    /* No new usage owner can enter while detaching+ldata are held. */
    rw_enter(&nv_illumos_devices_lock, RW_WRITER);
    if (nvis->lookup_refs != 0)
    {
        rw_exit(&nv_illumos_devices_lock);
        goto retained;
    }
    for (pp = &nv_illumos_devices; *pp != NULL; pp = &(*pp)->next)
    {
        if (*pp == nvis) { *pp = nvis->next; break; }
    }
    nv_minor_bitmap &= ~(1U << nvis->minor_num);
    rw_exit(&nv_illumos_devices_lock);
    rm_notify_gpu_removal(sp, nv);
    nv_console_detach(nvis);
    rm_cleanup_dynamic_power_management(sp, nv);
    ddi_remove_minor_node(dip, NULL);
    nv->removed = NV_TRUE;
    sema_v(&nvis->ldata_lock);
    /* Wait out status readers which found the old nv before list removal. */
    rw_enter(&nv_adapter_state_lock, RW_WRITER);
    rw_exit(&nv_adapter_state_lock);
    rm_i2c_remove_adapters(sp, nv);
    rm_free_private_state(sp, nv);
    nv_lock_destroy_locks(sp, nv);
    list_destroy(&nvis->open_files);
    ddi_set_driver_private(dip, NULL);
    pci_config_teardown(&nvis->pci_cfg);
    kmem_free(nvis, sizeof (*nvis));
    rc = DDI_SUCCESS;
    goto done;
retained:
    WRITE_ONCE(nvis->detaching, NV_FALSE);
    sema_v(&nvis->ldata_lock);
done:
    nv_stack_free(sp);
    return rc;
}

static int
nvidia_attach(dev_info_t *dip, ddi_attach_cmd_t cmd)
{
    int rc;

    NV_ATTACH_DIAG(dip, "D00 ddi-attach-enter");
    switch (cmd)
    {
        case DDI_ATTACH:
            break;
        case DDI_RESUME:
            if (nv_dip_is_pseudo(dip))
                return (DDI_SUCCESS);
            if (nvswitch_dip_is_nvswitch(dip))
                return nvswitch_resume(dip);
            return nv_resume_gpu(ddi_get_driver_private(dip));
        default:
            return (DDI_FAILURE);
    }

    mutex_enter(&nv_global_lock);
    NV_ATTACH_DIAG(dip, "D01 global-lock-held");
    rc = nv_global_init(dip);
    if (rc != 0)
    {
        NV_ATTACH_DIAG(dip, "DF global-init-failed");
        mutex_exit(&nv_global_lock);
        return (DDI_FAILURE);
    }
    NV_ATTACH_DIAG(dip, "D02 global-init-complete");

    if (nv_dip_is_pseudo(dip))
    {
        NV_ATTACH_DIAG(dip, "D03 control-attach-begin");
        rc = nv_attach_ctl(dip);
    }
    else if (nvswitch_dip_is_nvswitch(dip))
    {
        NV_ATTACH_DIAG(dip, "D03 nvswitch-attach-begin");
        rc = nvswitch_attach(dip);
    }
    else
    {
        NV_ATTACH_DIAG(dip, "D03 gpu-attach-begin");
        rc = nv_attach_gpu(dip);
    }
    NV_ATTACH_DIAG(dip, "D04 ddi-attach-return");
    mutex_exit(&nv_global_lock);

    return (rc);
}

static int
nvidia_detach(dev_info_t *dip, ddi_detach_cmd_t cmd)
{
    int rc;

    switch (cmd)
    {
        case DDI_DETACH:
            break;
        case DDI_SUSPEND:
            if (nv_dip_is_pseudo(dip))
                return (DDI_SUCCESS);
            if (nvswitch_dip_is_nvswitch(dip))
                return nvswitch_suspend(dip);
            return nv_suspend_gpu(ddi_get_driver_private(dip));
        default:
            return (DDI_FAILURE);
    }

    mutex_enter(&nv_global_lock);
    if (nv_dip_is_pseudo(dip))
        rc = nv_detach_ctl(dip);
    else if (nvswitch_dip_is_nvswitch(dip))
        rc = nvswitch_detach(dip);
    else
        rc = nv_detach_gpu(dip);
    mutex_exit(&nv_global_lock);

    return (rc);
}

/*
 * Fast reboot: stop the GPU from mastering the bus.  Must not block or
 * allocate.
 */
static int
nvidia_quiesce(dev_info_t *dip)
{
    nv_illumos_state_t *nvis;
    uint16_t cmd;

    if (nv_dip_is_pseudo(dip))
        return (DDI_SUCCESS);

    if (nvswitch_dip_is_nvswitch(dip))
        return nvswitch_quiesce(dip);

    nvis = ddi_get_driver_private(dip);
    if (nvis == NULL)
        return (DDI_SUCCESS);

    cmd = pci_config_get16(nvis->pci_cfg, PCI_CONF_COMM);
    pci_config_put16(nvis->pci_cfg, PCI_CONF_COMM,
        (cmd & ~PCI_COMM_ME) | PCI_COMM_INTX_DISABLE);

    return (DDI_SUCCESS);
}

static int
nvidia_getinfo(dev_info_t *unused, ddi_info_cmd_t cmd, void *arg, void **resultp)
{
    minor_t node = NV_MINOR_NODE(getminor((dev_t)arg));
    dev_info_t *dip = NULL;

    if (NV_MINOR_IS_GPU(node))
    {
        nv_illumos_state_t *nvis = nv_find_minor(node);

        if (nvis != NULL)
            dip = nvis->dip;
    }
    else if (NV_MINOR_IS_NVSWITCH(node))
    {
        dip = nvswitch_minor_to_dip(node);
    }
    else
    {
        dip = nv_ctl_dip;
    }

    switch (cmd)
    {
        case DDI_INFO_DEVT2DEVINFO:
            if (dip == NULL)
                return (DDI_FAILURE);
            *resultp = dip;
            return (DDI_SUCCESS);
        case DDI_INFO_DEVT2INSTANCE:
            if (dip == NULL)
                return (DDI_FAILURE);
            *resultp = (void *)(uintptr_t)ddi_get_instance(dip);
            return (DDI_SUCCESS);
        default:
            return (DDI_FAILURE);
    }
}

static struct dev_ops nvidia_dev_ops = {
    .devo_rev       = DEVO_REV,
    .devo_refcnt    = 0,
    .devo_getinfo   = nvidia_getinfo,
    .devo_identify  = nulldev,
    .devo_probe     = nulldev,
    .devo_attach    = nvidia_attach,
    .devo_detach    = nvidia_detach,
    .devo_reset     = nodev,
    .devo_cb_ops    = &nvidia_cb_ops,
    .devo_bus_ops   = NULL,
    .devo_power     = NULL,
    .devo_quiesce   = nvidia_quiesce,
};

static struct modldrv nvidia_modldrv = {
    &mod_driverops,
    "NVIDIA GPU driver " NV_VERSION_STRING,
    &nvidia_dev_ops
};

static struct modlinkage nvidia_modlinkage = {
    MODREV_1,
    { &nvidia_modldrv, NULL }
};

int
_init(void)
{
    int rc;

    cmn_err(CE_NOTE, "RTX615_ATTACH_DIAG M00 module-init-enter");
    nv_os_init();

    nv_stack_cache = kmem_cache_create("nvidia_stack_cache",
        sizeof (nvidia_stack_t), 16, NULL, NULL, NULL, NULL, NULL, 0);
    if (nv_stack_cache == NULL)
        return (ENOMEM);
    cmn_err(CE_NOTE, "RTX615_ATTACH_DIAG M01 stack-cache-ready");

    mutex_init(&nv_global_lock, NULL, MUTEX_DRIVER, NULL);
    rw_init(&nv_illumos_devices_lock, NULL, RW_DRIVER, NULL);
    rw_init(&nv_adapter_state_lock, NULL, RW_DRIVER, NULL);
    nv_pending_init();
    nv_report_error_init();
    nv_modeset_interface_init();
    nv_i2c_interface_init();
    nv_intr_init();
    nv_pm_init();
    rc = nv_umem_init();
    if (rc != 0)
        goto fail_umem;

    if (nv_uvm_init() != 0)
    {
        rc = ENOMEM;
        goto fail;
    }
    cmn_err(CE_NOTE, "RTX615_ATTACH_DIAG M02 shared-subsystems-ready");

    rc = nv_clone_init();
    if (rc != 0)
        goto fail_uvm;

    cmn_err(CE_NOTE, "RTX615_ATTACH_DIAG M03 mod-install-begin");
    rc = mod_install(&nvidia_modlinkage);
    if (rc != 0)
    {
        nv_clone_fini();
        goto fail_uvm;
    }

    cmn_err(CE_NOTE, "RTX615_ATTACH_DIAG M04 module-init-success");
    return (0);

fail_uvm:
    nv_uvm_exit();
fail:
    nv_umem_fini();
fail_umem:
    nv_pending_fini();
    nv_pm_fini();
    nv_intr_fini();
    nv_i2c_interface_fini();
    nv_modeset_interface_fini();
    nv_report_error_fini();
    rw_destroy(&nv_illumos_devices_lock);
    rw_destroy(&nv_adapter_state_lock);
    mutex_destroy(&nv_global_lock);
    kmem_cache_destroy(nv_stack_cache);
    return (rc);
}

static NvBool nv_driver_unregistered, nv_driver_teardown_done;
int
_fini(void)
{
    int rc;
    if (!nv_driver_unregistered)
    {
        if (nv_vmm_close_pending() || rm_sysmem_owners_pending() || nv_umem_busy() || nv_pending_retry(NULL) != NV_OK || nv_pending_exists(NULL))
            return EBUSY;
        rc = mod_remove(&nvidia_modlinkage);
        if (rc != 0) return rc;
        nv_driver_unregistered = NV_TRUE;
    }
    if (!nv_driver_teardown_done)
    {
        mutex_enter(&nv_global_lock);
        nv_global_fini();
        mutex_exit(&nv_global_lock);
        nv_clone_fini();
        nv_uvm_exit();
        nv_umem_fini();
        nv_pm_fini();
        nv_intr_fini();
        nv_i2c_interface_fini();
        nv_modeset_interface_fini();
        nv_report_error_fini();
        rw_destroy(&nv_illumos_devices_lock);
        rw_destroy(&nv_adapter_state_lock);
        mutex_destroy(&nv_global_lock);
        kmem_cache_destroy(nv_stack_cache);
        nv_driver_teardown_done = NV_TRUE;
    }
    /* Cleanup callbacks own no RM/nvis state. A late unpublished abort pins
     * this module's code until the next checked unload retry succeeds. */
    if (nv_pending_retry(NULL) != NV_OK || nv_pending_exists(NULL))
        return EBUSY;
    nv_pending_fini();
    return 0;
}


int
_info(struct modinfo *modinfop)
{
    return (mod_info(&nvidia_modlinkage, modinfop));
}
