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
 * GPU lookup, bring-up and teardown, and the device reference interface used
 * by nvidia-modeset and nvidia-uvm.
 */

#include "nv-illumos.h"
#include "nv-reg.h"

void
nv_dev_free_stacks(nv_illumos_state_t *nvis)
{
    int i;

    for (i = 0; i < NV_DEV_STACK_COUNT; i++)
    {
        nv_stack_free(nvis->sp[i]);
        nvis->sp[i] = NULL;
    }
}

int
nv_dev_alloc_stacks(nv_illumos_state_t *nvis)
{
    int i;

    for (i = 0; i < NV_DEV_STACK_COUNT; i++)
    {
        if (nv_stack_alloc(&nvis->sp[i]) != 0)
        {
            nv_dev_free_stacks(nvis);
            return (ENOMEM);
        }
    }

    return (0);
}

/*
 * Lookups hold the device list as reader while taking the device's
 * ldata_lock, and return with ldata_lock held, so the device cannot be
 * detached between the lookup and its use.  Detach takes the list as writer
 * before ldata_lock, the same order as Linux.
 */
typedef NvBool (*nv_match_fn_t)(nv_illumos_state_t *, const void *);

static nv_illumos_state_t *
nv_find_locked(nv_match_fn_t match, const void *arg)
{
    nv_illumos_state_t *nvis;

    rw_enter(&nv_illumos_devices_lock, RW_READER);
    for (nvis = nv_illumos_devices; nvis != NULL; nvis = nvis->next)
    {
        /* Never wait on ldata while holding the global reader lock.
         * Detach holds ldata across callbacks, then takes writer to unlink. */
        if (!sema_tryp(&nvis->ldata_lock)) continue;
        if (match(nvis, arg))
            break;
        sema_v(&nvis->ldata_lock);
    }
    rw_exit(&nv_illumos_devices_lock);

    return (nvis);
}

/* SPDX-License-Identifier: MIT */
/* Existing kernel reference drops must wait, rather than lose a usage ref
 * when another caller owns ldata. A temporary pin protects the device after
 * dropping the global reader lock and before acquiring ldata. New opens use
 * the nonblocking lookup, so RM reentrant opens cannot self-deadlock. */
static nv_illumos_state_t *
nv_find_locked_wait(nv_match_fn_t match, const void *arg)
{
    nv_illumos_state_t *nvis;
    NvU32 seen = 0;
    for (;;)
    {
        rw_enter(&nv_illumos_devices_lock, RW_READER);
        for (nvis = nv_illumos_devices; nvis != NULL; nvis = nvis->next)
        {
            if ((seen & (1U << nvis->minor_num)) == 0) break;
        }
        if (nvis == NULL)
        {
            rw_exit(&nv_illumos_devices_lock);
            return NULL;
        }
        seen |= 1U << nvis->minor_num;
        atomic_inc_32(&nvis->lookup_refs);
        rw_exit(&nv_illumos_devices_lock);
        sema_p(&nvis->ldata_lock);
        atomic_dec_32(&nvis->lookup_refs);
        if (match(nvis, arg)) return nvis;
        sema_v(&nvis->ldata_lock);
    }
}

static NvBool
nv_match_minor(nv_illumos_state_t *nvis, const void *arg)
{
    return (nvis->minor_num == *(const NvU32 *)arg);
}

static NvBool
nv_match_gpu_id(nv_illumos_state_t *nvis, const void *arg)
{
    return (NV_STATE_PTR(nvis)->gpu_id == *(const NvU32 *)arg);
}

static NvBool
nv_match_uuid(nv_illumos_state_t *nvis, const void *arg)
{
    const NvU8 *uuid = nv_get_cached_uuid(NV_STATE_PTR(nvis));

    return (uuid != NULL && memcmp(uuid, arg, GPU_UUID_LEN) == 0);
}

static NvBool
nv_match_uuid_or_missing(nv_illumos_state_t *nvis, const void *arg)
{
    const NvU8 *uuid = nv_get_cached_uuid(NV_STATE_PTR(nvis));

    return (uuid == NULL || memcmp(uuid, arg, GPU_UUID_LEN) == 0);
}

nv_illumos_state_t *
nv_find_minor_locked(NvU32 minor)
{
    return nv_find_locked(nv_match_minor, &minor);
}

nv_illumos_state_t *
nv_find_gpu_id_locked(NvU32 gpu_id)
{
    return nv_find_locked(nv_match_gpu_id, &gpu_id);
}

static nv_illumos_state_t *
nv_find_uuid_locked(const NvU8 *uuid)
{
    return nv_find_locked(nv_match_uuid, uuid);
}

/*
 * The GPU with this UUID, or else one whose UUID is not yet known.  The
 * second pass also matches the UUID, which may have been cached since the
 * first.
 */
static nv_illumos_state_t *
nv_find_uuid_candidate_locked(const NvU8 *uuid)
{
    nv_illumos_state_t *nvis = nv_find_uuid_locked(uuid);

    if (nvis == NULL)
        nvis = nv_find_locked(nv_match_uuid_or_missing, uuid);

    return (nvis);
}

/* For getinfo(9E): the dip of /dev/nvidiaN without taking device locks. */
nv_illumos_state_t *
nv_find_minor(NvU32 minor)
{
    nv_illumos_state_t *nvis;

    rw_enter(&nv_illumos_devices_lock, RW_READER);
    for (nvis = nv_illumos_devices; nvis != NULL; nvis = nvis->next)
    {
        if (nvis->minor_num == minor)
            break;
    }
    rw_exit(&nv_illumos_devices_lock);

    return (nvis);
}

nv_state_t* NV_API_CALL nv_get_adapter_state(NvU32 domain, NvU8 bus, NvU8 slot)
{
    nv_illumos_state_t *nvis;
    nv_state_t *nv = NULL;

    rw_enter(&nv_illumos_devices_lock, RW_READER);
    for (nvis = nv_illumos_devices; nvis != NULL; nvis = nvis->next)
    {
        nv_state_t *cur = NV_STATE_PTR(nvis);

        if (cur->pci_info.domain == domain && cur->pci_info.bus == bus &&
            cur->pci_info.slot == slot)
        {
            nv = cur;
            break;
        }
    }
    rw_exit(&nv_illumos_devices_lock);

    return nv;
}

nv_state_t* NV_API_CALL nv_get_ctl_state(void)
{
    return NV_STATE_PTR(&nv_ctl_device);
}

NvU32 NV_API_CALL nv_get_dev_minor(nv_state_t *nv)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);

    if (nv->flags & NV_FLAG_CONTROL)
        return NV_MINOR_CTL;

    return nvis->minor_num;
}

static void nv_cleanup_block(nv_illumos_state_t *, NV_STATUS);

/*
 * Brings up the device on first use.  Called with ldata_lock held.
 */
int
nv_start_device(nv_state_t *nv, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    NvBool power_ref = NV_FALSE;
    NV_STATUS cleanup = NV_OK;
    char name[32];
    int rc;

    if (nvis->cleanup_pending || nvis->detaching ||
        (nv->flags & NV_FLAG_PERSISTENT_SW_STATE)) return EBUSY;
    if (nv->pci_info.device_id == 0)
    {
        nv_printf(NV_DBG_ERRORS,
            "NVRM: open of non-existent GPU with minor number %d\n",
            nvis->minor_num);
        return (ENXIO);
    }

    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
    {
        if (rm_ref_dynamic_power(sp, nv, NV_DYNAMIC_PM_COARSE) != NV_OK)
            return (EINVAL);
    }
    else
    {
        if (rm_ref_dynamic_power(sp, nv, NV_DYNAMIC_PM_FINE) != NV_OK)
            return (EINVAL);
    }
    power_ref = NV_TRUE;
    nvis->start_coarse_ref = NV_TRUE;
    nvis->execution_quiesced = NV_FALSE;
    nvis->rm_shutdown_done = NV_FALSE;

    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
    {
        rc = nv_dev_alloc_stacks(nvis);
        if (rc != 0)
            goto failed;

        rc = nv_intr_setup(nvis);
        if (rc != 0)
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                "No interrupts of any type are available. Cannot use this GPU.\n");
            goto failed;
        }

        (void) snprintf(name, sizeof (name), "nvidia_queue_%d", nvis->instance);
        rc = nv_queue_init(&nvis->queue, name);
        if (rc != 0)
            goto failed_intr;
        nv->queue = &nvis->queue;
    }

    /*
     * RM keeps its I2C adapter table across shutdown and a full init only
     * adds ports; a port that did not come back would stay in the table
     * with no route, and rm_i2c_transfer() reports NV_OK for it.
     */
    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
        rm_i2c_remove_adapters(sp, nv);

    if (!rm_init_adapter_checked(sp, nv, &cleanup))
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
            "rm_init_adapter failed, device minor number %d\n",
            nvis->minor_num);
        /* Core init already attempted checked RM cleanup. Keep the original
         * power token and every OS execution resource if that failed. */
        nvis->init_cleanup = NV_TRUE;
        nvis->stop_fine_ref = NV_TRUE;
        nvis->rm_shutdown_done = cleanup == NV_OK;
        nv_cleanup_block(nvis, cleanup);
        /* API/runtime locks are now released, so IRQ/queue drain is safe. */
        rc = nv_stop_device(nv, sp);
        return rc != 0 ? rc : EIO;
    }

    /* Generate and cache the UUID for future callers */
    (void) rm_get_gpu_uuid_raw(sp, nv);

    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
        nv_acpi_register_notifier(nvis);

    nv->flags |= NV_FLAG_INITIALIZED;
    sema_p(&nvis->mmap_lock);
    nvis->safe_to_mmap = NV_TRUE;
    sema_v(&nvis->mmap_lock);

    rm_request_dnotifier_state(sp, nv);

    /* Balanced by the FINE ref at the start of nv_stop_device(). */
    rm_unref_dynamic_power(sp, nv, NV_DYNAMIC_PM_FINE);

    return (0);

failed_queue:
    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
    {
        nv->queue = NULL;
        nv_queue_fini(&nvis->queue);
    }
failed_intr:
    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
        nv_intr_teardown(nvis);
failed:
    if (nv->flags & NV_FLAG_TRIGGER_FLR)
    {
        os_pci_trigger_flr(nv->handle);
        nv->flags &= ~NV_FLAG_TRIGGER_FLR;
    }

    if (!(nv->flags & NV_FLAG_PERSISTENT_SW_STATE))
        nv_dev_free_stacks(nvis);

    if (power_ref)
        rm_unref_dynamic_power(sp, nv, NV_DYNAMIC_PM_COARSE);

    nvis->start_coarse_ref = NV_FALSE;
    return (rc);
}


/*
 * Tears the device down on the last close.  Called with ldata_lock held.
 */
/* SPDX-License-Identifier: MIT */
/* ldata_lock serializes phases. The attached/listed dip is the retry root,
 * independent of the last file's lifetime. No phase asserts GPU quiescence. */
NV_STATUS NV_API_CALL nv_cleanup_retry(nv_state_t *nv)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    NV_STATUS status = nv_pending_retry(nvis->dip);
    if (status != NV_OK) return status;
    return nv_pending_exists(nvis->dip) ? NV_ERR_STATE_IN_USE : NV_OK;
}

static void nv_cleanup_block(nv_illumos_state_t *nvis, NV_STATUS status)
{
    WRITE_ONCE(nvis->cleanup_pending, NV_TRUE);
    nvis->cleanup_error = status;
    sema_p(&nvis->mmap_lock);
    nvis->safe_to_mmap = NV_FALSE;
    nvis->gpu_wakeup_callback_needed = NV_FALSE;
    nv_revoke_mappings_locked(nvis);
    sema_v(&nvis->mmap_lock);
}

NvBool NV_API_CALL nv_execution_quiesced(nv_state_t *nv)
{
    return NV_GET_NVIS(nv)->execution_quiesced;
}

NV_STATUS
nv_shutdown_adapter(nvidia_stack_t *sp, nv_state_t *nv)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    NV_STATUS status;
    /* IRQ, queue, stacks, power and RM are intact for the checked terminal
     * decision. rm_disable_adapter's void engine unload is not called. */
    if (!nvis->execution_quiesced)
    {
        status = rm_prepare_shutdown_adapter_checked(sp, nv);
        if (status != NV_OK) return status;
        /* Outside API/GPU locks: IRQ bottom halves and work items can drain.
         * These resources were held until the actual terminal decision. */
        nv_stop_rc_timer(nv);
        nv_acpi_unregister_notifier(nvis);
        nv_intr_teardown(nvis);
        if (nv->queue != NULL)
        {
            nv->queue = NULL;
            nv_queue_fini(&nvis->queue);
        }
        nvis->execution_quiesced = NV_TRUE;
    }
    if (nvis->rm_shutdown_done) return NV_OK;
    status = rm_shutdown_adapter_checked(sp, nv);
    if (status != NV_OK) return status;
    nvis->rm_shutdown_done = NV_TRUE;
    return NV_OK;
}

int
nv_stop_device(nv_state_t *nv, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    NV_STATUS status;
    if (!(nv->flags & NV_FLAG_INITIALIZED) && !nvis->init_cleanup &&
        !nvis->cleanup_pending)
        return 0;
    if (nvis->usage_count != 0) return EBUSY;
    if (nvis->rm_shutdown_done && nvis->execution_quiesced &&
        !nvis->start_coarse_ref && !nvis->stop_fine_ref)
    {
        /* Late OS-only abort after a completed stop owns no RM object or
         * execution/power resource. Do not resurrect or repeat destruction. */
        status = nv_cleanup_retry(nv);
        nvis->cleanup_error = status;
        if (status == NV_OK) WRITE_ONCE(nvis->cleanup_pending, NV_FALSE);
        return status == NV_OK ? 0 : EIO;
    }
    if ((nv->flags & NV_FLAG_PERSISTENT_SW_STATE) || nv->removed)
    {
        nv_cleanup_block(nvis, NV_ERR_NOT_SUPPORTED);
        return EBUSY;
    }
    nv_cleanup_block(nvis, NV_ERR_STATE_IN_USE);
    /* A successful init dropped its FINE ref. Failed init still owns the
     * original COARSE reference before the success-path FINE drop. Acquire exactly one FINE ref for stop. */
    if (!nvis->stop_fine_ref)
    {
        status = rm_ref_dynamic_power(sp, nv, NV_DYNAMIC_PM_FINE);
        if (status != NV_OK) { nvis->cleanup_error = status; return EIO; }
        nvis->stop_fine_ref = NV_TRUE;
    }
    if (!nvis->rm_shutdown_done || !nvis->execution_quiesced)
    {
        status = nv_shutdown_adapter(sp, nv);
        if (status != NV_OK) { nvis->cleanup_error = status; return EIO; }
    }
    /* Stop can create new pending records. Never repeat completed RM
     * destruction while retrying that later OS-only ownership phase. */
    status = nv_cleanup_retry(nv);
    if (status != NV_OK) { nvis->cleanup_error = status; return EIO; }
    nv_dev_free_stacks(nvis);
    nv->flags &= ~NV_FLAG_INITIALIZED;
    if (nvis->start_coarse_ref)
    {
        rm_unref_dynamic_power(sp, nv, NV_DYNAMIC_PM_COARSE);
        nvis->start_coarse_ref = NV_FALSE;
    }
    /* Existing convention balances the start COARSE token with the stop
     * FINE acquisition in FINE mode; COARSE mode ignores FINE calls. */
    nvis->stop_fine_ref = NV_FALSE;
    nvis->init_cleanup = NV_FALSE;
    nvis->cleanup_error = NV_OK;
    WRITE_ONCE(nvis->cleanup_pending, NV_FALSE);
    return 0;
}

static void
nv_assert_not_in_gpu_exclusion_list(nvidia_stack_t *sp, nv_state_t *nv)
{
    char *uuid = rm_get_gpu_uuid(sp, nv);

    if (uuid == NULL)
    {
        NV_DEV_PRINTF(NV_DBG_INFO, nv, "Unable to read UUID");
        return;
    }

    if (nv_is_uuid_in_gpu_exclusion_list(uuid))
    {
        NV_DEV_PRINTF(NV_DBG_WARNINGS, nv,
                      "Could not exclude GPU %s because PBI is not supported\n",
                      uuid);
    }

    os_free_mem(uuid);
}

/*
 * Takes a usage reference on the device, starting it if needed.  Called with
 * ldata_lock held.
 */
int
nv_open_device(nv_state_t *nv, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    int rc;

    if (nvis->detaching) return EBUSY;
    if (nvis->cleanup_pending || nvis->init_cleanup)
    {
        if (nvis->usage_count != 0) return EBUSY;
        rc = nv_stop_device(nv, sp); /* exactly one bounded retry */
        if (rc != 0) return rc;
    }
    /* Once NVKMS removal began, this device is draining toward detach. */
    if (nvis->modeset_detach_done) return EBUSY;
    if ((nv->flags & NV_FLAG_EXCLUDE) != 0)
    {
        char *uuid = rm_get_gpu_uuid(sp, nv);

        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "open() not permitted for excluded %s\n",
                      (uuid != NULL) ? uuid : "GPU");
        if (uuid != NULL)
            os_free_mem(uuid);
        return (EPERM);
    }

    if (NV_IS_DEVICE_IN_SURPRISE_REMOVAL(nv))
        return (ENODEV);

    if (!(nv->flags & NV_FLAG_INITIALIZED))
    {
        if (nvis->usage_count != 0)
        {
            NV_DEV_PRINTF(NV_DBG_ERRORS, nv,
                "Minor device %u is referenced without being open!\n",
                nvis->minor_num);
            return (EBUSY);
        }

        rc = nv_start_device(nv, sp);
        if (rc != 0)
            return (rc);
    }
    else if (rm_is_device_sequestered(sp, nv))
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, nv, "Device is currently unavailable\n");
        return (EBUSY);
    }

    nv_assert_not_in_gpu_exclusion_list(sp, nv);

    atomic_inc_64(&nvis->usage_count);

    return (0);
}

/* Drops a usage reference.  Called with ldata_lock held. */
int
nv_close_device(nv_state_t *nv, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);

    if (nvis->usage_count == 0)
    {
        nv_printf(NV_DBG_ERRORS,
                  "NVRM: Attempting to close unopened minor device %u!\n",
                  nvis->minor_num);
        return EINVAL;
    }

    if (atomic_dec_64_nv(&nvis->usage_count) == 0)
        return nv_stop_device(nv, sp);
    return 0;
}

/*
 * Kernel-level open/close of a GPU by id, used by ATTACH_GPUS_TO_FD and by
 * nvidia-modeset and nvidia-uvm.  Return values follow the Linux convention
 * (0 or a negative errno) because the callers were written against it.
 */
int
nvidia_dev_get(NvU32 gpu_id, nvidia_stack_t *sp, NvBool reset_aware)
{
    nv_illumos_state_t *nvis;
    nv_state_t *nv;
    int rc;

    nvis = nv_find_gpu_id_locked(gpu_id);
    if (nvis == NULL)
        return (-ENODEV);

    nv = NV_STATE_PTR(nvis);
    rc = nv_open_device(nv, sp);
    if (rc == 0 && !reset_aware)
        (void) rm_set_external_kernel_client_count(sp, nv, NV_TRUE);
    sema_v(&nvis->ldata_lock);

    return (-rc);
}

int
nvidia_dev_put_checked(NvU32 gpu_id, nvidia_stack_t *sp, NvBool reset_aware)
{
    nv_illumos_state_t *nvis;
    nv_state_t *nv;
    int rc;

    nvis = nv_find_locked_wait(nv_match_gpu_id, &gpu_id);
    if (nvis == NULL)
        return ENODEV;

    nv = NV_STATE_PTR(nvis);
    if (!reset_aware)
        (void) rm_set_external_kernel_client_count(sp, nv, NV_FALSE);
    rc = nv_close_device(nv, sp);
    sema_v(&nvis->ldata_lock);
    return rc;
}

void
nvidia_dev_put(NvU32 gpu_id, nvidia_stack_t *sp, NvBool reset_aware)
{
    if (nvidia_dev_put_checked(gpu_id, sp, reset_aware) != 0)
        nv_printf(NV_DBG_ERRORS, "NVRM: device cleanup retained for retry\n");
}

/*
 * UUID-based open/close for nvidia-uvm.  A GPU whose UUID is not cached yet
 * is opened to learn it, as on Linux.
 */
int
nvidia_dev_get_uuid(const NvU8 *uuid, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis;
    const NvU8 *dev_uuid;
    int rc;

    while ((nvis = nv_find_uuid_candidate_locked(uuid)) != NULL)
    {
        nv_state_t *nv = NV_STATE_PTR(nvis);

        rc = nv_open_device(nv, sp);
        if (rc != 0)
        {
            sema_v(&nvis->ldata_lock);
            return (-rc);
        }

        dev_uuid = nv_get_cached_uuid(nv);
        if (dev_uuid != NULL && memcmp(dev_uuid, uuid, GPU_UUID_LEN) == 0)
        {
            (void) rm_set_external_kernel_client_count(sp, nv, NV_TRUE);
            sema_v(&nvis->ldata_lock);
            return (0);
        }

        if (nv_close_device(nv, sp) != 0)
        nv_printf(NV_DBG_ERRORS, "NVRM: device cleanup retained for retry\n");
        sema_v(&nvis->ldata_lock);

        /* Opening always caches the UUID; a GPU without one cannot match. */
        if (dev_uuid == NULL)
            break;
    }

    return (-ENODEV);
}

void
nvidia_dev_put_uuid(const NvU8 *uuid, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = nv_find_locked_wait(nv_match_uuid, uuid);

    if (nvis == NULL)
        return;

    (void) rm_set_external_kernel_client_count(sp, NV_STATE_PTR(nvis), NV_FALSE);
    if (nv_close_device(NV_STATE_PTR(nvis), sp) != 0)
        nv_printf(NV_DBG_ERRORS, "NVRM: UUID cleanup retained for retry\n");
    sema_v(&nvis->ldata_lock);
}

int
nvidia_dev_block_gc6(const NvU8 *uuid, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = nv_find_uuid_locked(uuid);
    int rc = 0;

    if (nvis == NULL)
        return (-ENODEV);

    if (rm_ref_dynamic_power(sp, NV_STATE_PTR(nvis), NV_DYNAMIC_PM_FINE) != NV_OK)
        rc = -EINVAL;

    sema_v(&nvis->ldata_lock);
    return (rc);
}

int
nvidia_dev_unblock_gc6(const NvU8 *uuid, nvidia_stack_t *sp)
{
    nv_illumos_state_t *nvis = nv_find_uuid_locked(uuid);

    if (nvis == NULL)
        return (-ENODEV);

    rm_unref_dynamic_power(sp, NV_STATE_PTR(nvis), NV_DYNAMIC_PM_FINE);
    sema_v(&nvis->ldata_lock);
    return (0);
}

int
nvidia_dev_get_pci_info(const NvU8 *uuid, struct pci_dev **pci_dev_out,
    NvU64 *dma_start, NvU64 *dma_limit)
{
    nv_illumos_state_t *nvis = nv_find_uuid_locked(uuid);

    if (nvis == NULL)
        return (-ENODEV);

    *pci_dev_out = &nvis->pci_dev;
    *dma_start = nvis->dma_dev.addressable_range.start;
    *dma_limit = nvis->dma_dev.addressable_range.limit;

    /* nvidia-uvm binds its DMA mappings within this range. */
    nvis->pci_dev.dev.dma_start = *dma_start;
    nvis->pci_dev.dev.dma_limit = *dma_limit;

    sema_v(&nvis->ldata_lock);
    return (0);
}

/* SPDX-License-Identifier: MIT */
/* Do not return an unreferenced nvis pointer to the devmap callbacks. GPU FD
 * usage refs serialize setup with stop; foreign control-FD map ownership is
 * still a separate unaccepted lifetime contract. This check denies observed
 * cleanup/detach phases, and also covers sysmem faults through a control FD. */
NvBool nv_mapping_blocked(dev_info_t *dip, NvBool new_mapping)
{
    nv_illumos_state_t *nvis;
    NvBool blocked = NV_TRUE;
    if (dip == nv_ctl_dip) return NV_FALSE;
    rw_enter(&nv_illumos_devices_lock, RW_READER);
    for (nvis = nv_illumos_devices; nvis != NULL; nvis = nvis->next)
    {
        if (nvis->dip == dip)
        {
            blocked = READ_ONCE(nvis->cleanup_pending) ||
                READ_ONCE(nvis->detaching) ||
                (new_mapping && READ_ONCE(nvis->modeset_detach_done));
            break;
        }
    }
    rw_exit(&nv_illumos_devices_lock);
    return blocked;
}
