/*
 * SPDX-FileCopyrightText: Copyright (c) 2018-2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

#include "mem_mgr/mem.h"
#if defined(NV_SUNOS)
#include "mem_mgr/system_mem.h"
#include "mem_mgr/no_device_mem.h"
#include "rmapi/mapping_list.h"
#include "gpu/fifo/kernel_channel.h"
#include "gpu/gr/kernel_graphics.h"
#include "gpu/gpu_user_shared_data.h"
#include "gpu/mem_mgr/context_dma.h"
#include "mem_mgr/video_mem.h"
#include "nv.h"
#include "nv-priv.h"
#endif


#include "platform/chipset/chipset.h"

#include "gpu_mgr/gpu_mgr.h"
#include "gpu/gpu.h"
#include "gpu/mem_mgr/mem_mgr.h"
#include "gpu/disp/disp_objs.h"
#include "gpu/mem_mgr/mem_desc.h"
#if defined(NV_SUNOS)
#include "mem_mgr/os_desc_mem.h"
#include "mem_mgr/io_vaspace.h"
#include "rmapi/nv_gpu_ops_original_gate.h"
#include "os-interface.h"
/* RM's include chain may consume OS_INTERFACE_H before these illumos hooks. */
NvU32 os_umem_import_guard_count(void *);
NvBool os_umem_copy_allowed(void *);
NvBool os_umem_import_all_hardware_complete(void *);
NV_STATUS os_umem_import_guard_released(void *);
void os_umem_import_cancel_completed(void *);
#endif
#include "core/locks.h"
#include "gpu/device/device.h"
#include "gpu/subdevice/subdevice.h"
#include "vgpu/rpc.h"
#include "platform/sli/sli.h"
#include "deprecated/rmapi_deprecated.h"
#include "vgpu/vgpu_util.h"

#include "class/cl0041.h" // NV04_MEMORY
#include "class/cl0040.h" // NV01_MEMORY_LOCAL_USER
#include "class/cl003e.h" // NV01_MEMORY_SYSTEM
#include "class/cl0071.h" // NV01_MEMORY_SYSTEM_OS_DESCRIPTOR
#include "class/cl00b1.h" // NV01_MEMORY_HW_RESOURCES
#include "class/cl00de.h" // RM_USER_SHARED_DATA

NV_STATUS
memConstruct_IMPL
(
    Memory                       *pMemory,
    CALL_CONTEXT                 *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL *pParams
)
{
    RsResourceRef *pResourceRef = pCallContext->pResourceRef;
    RsResourceRef *pParentRef = pResourceRef->pParentRef;

    //
    // Common initialization used for both normal construction & copy
    // constructor
    //

    // NULL if parent isn't a device
    pMemory->pDevice = dynamicCast(pParentRef->pResource, Device);

    // NULL if parent isn't a subdevice
    pMemory->pSubDevice = dynamicCast(pParentRef->pResource, Subdevice);

    // If parent subdevice, grandparent must be a device
    if (pMemory->pSubDevice)
    {
        RsResourceRef *pGrandParentRef = pParentRef->pParentRef;

        pMemory->pDevice = dynamicCast(pGrandParentRef->pResource, Device);

        if (pMemory->pDevice == NULL)
            return NV_ERR_INVALID_OBJECT_HANDLE;
    }

    // If child of device, we have a pGpu
    if (pMemory->pDevice)
    {
        // NOTE: pGpu and pDevice be NULL for NoDeviceMemory
        pMemory->pGpu = CliGetGpuFromContext(pResourceRef, &pMemory->bBcResource);

        NV_ASSERT_OR_RETURN(pMemory->pGpu != NULL, NV_ERR_INVALID_ARGUMENT);

        // Set thread BC state
        gpuSetThreadBcState(pMemory->pGpu, pMemory->bBcResource);
    }

    if (RS_IS_COPY_CTOR(pParams))
    {
        //
        // Copy constructor path (NvRmDupObject)
        //
        return memCopyConstruct_IMPL(pMemory, pCallContext, pParams);
    }
    else
    {
        //
        // Default constructor path (NvRmAlloc)
        //
    }

    return NV_OK;
}

NV_STATUS
memGetMapAddrSpace_IMPL
(
    Memory *pMemory,
    CALL_CONTEXT *pCallContext,
    NvU32 mapFlags,
    NV_ADDRESS_SPACE *pAddrSpace
)
{
    NV_ADDRESS_SPACE   addrSpace;
    OBJGPU            *pGpu = pMemory->pGpu;
    NvBool             bBcResource = pMemory->bBcResource;
    MEMORY_DESCRIPTOR *pMemDesc = NULL;

    if (pGpu == NULL)
        return NV_ERR_INVALID_OBJECT;

    gpuSetThreadBcState(pGpu, bBcResource);

    pMemDesc = memdescGetMemDescFromGpu(pMemory->pMemDesc, pGpu);

    NV_ASSERT_OK_OR_RETURN(rmapiGetEffectiveAddrSpace(pGpu, pMemDesc, mapFlags, &addrSpace));

    if (addrSpace == ADDR_SYSMEM)
    {
        if (memdescGetFlag(pMemDesc, MEMDESC_FLAGS_BAR0_REFLECT))
        {
            addrSpace = ADDR_REGMEM;
        }
        else if (memdescGetFlag(pMemDesc, MEMDESC_FLAGS_BAR1_REFLECT))
        {
            addrSpace = ADDR_FBMEM;
        }
    }

    if (pAddrSpace)
        *pAddrSpace = addrSpace;

    return NV_OK;
}

/*
 * The last OS-descriptor Memory is about to drop its memdesc reference.
 * UVM's checked release has already removed every imported GPU mapping.
 * Release the original IOVA reference before memdescFree() can invoke its
 * legacy, unchecked IOMMU cleanup and before memdescDestroy() can unpin RAM.
 * A failed barrier leaves the tagged guards, descriptor and pin intact.
 */
#if defined(NV_SUNOS)
NV_STATUS
memReleaseTrackedOsDescGuardsChecked(MEMORY_DESCRIPTOR *pMemDesc,
                                     NvU32 retainedMemoryRefs)
{
    NvU32 guards = os_umem_import_guard_count(pMemDesc);
    NV_STATUS status;
    NvU32 i;

    if (guards == 0)
        return NV_OK;
    if (pMemDesc->DupCount != 0 ||
        pMemDesc->RefCount != guards + retainedMemoryRefs ||
        !os_umem_import_all_hardware_complete(pMemDesc))
        return NV_ERR_INVALID_STATE;

    while (pMemDesc->_pIommuMappings != NULL)
    {
        NvU32 iovaspaceId = pMemDesc->_pIommuMappings->iovaspaceId;

        status = memdescUnmapIommuChecked(pMemDesc, iovaspaceId);
        if (status != NV_OK)
            return status;
    }

    /*
     * Keep completed tokens discoverable until their guards are accounted
     * for.  The final descriptor reference is still held by the last guard
     * when we unlink them, so the memdesc pointer remains valid here.
     */
    for (i = 0; i < guards; i++)
    {
        status = os_umem_import_guard_released(pMemDesc);
        if (status != NV_OK)
            return status;
        if (i + 1 == guards)
            os_umem_import_cancel_completed(pMemDesc);
        memdescDestroy(pMemDesc);
    }
    return NV_OK;
}
#endif

/* SPDX-License-Identifier: MIT */
#if defined(NV_SUNOS)
/* API write lock protects list mutation. API readers may inspect the lists.
 * A device root owns orphaned constructor
 * descriptors; the global list also reserves their client/object handles.
 * No NVOC Memory, Device, client or IOVA-array pointer survives an abort.
 * The memdesc's GPU remains valid because checked device teardown drains
 * this list BEFORE gpuStateUnload/Destroy can delete that GPU. */
typedef struct nv_sysmem_lifetime
{
    struct nv_sysmem_lifetime *next, *deviceNext;
    Memory *memory;                 /* NULL after constructor abort */
    MEMORY_DESCRIPTOR *descriptor;
    nv_priv_t *device;
    NvHandle client, parent, handle;
    NvU32 remote;
    NvBool retiring, released, published;
    NV_STATUS lastError;
} NV_SYSMEM_LIFETIME;

enum { NV_SYSMEM_LOCAL, NV_SYSMEM_REMOTE_UNCERTAIN,
       NV_SYSMEM_REMOTE_REGISTERED, NV_SYSMEM_REMOTE_RETIRED };
static NV_SYSMEM_LIFETIME *nvSysmemOwners;
static volatile NvU32 nvSysmemOwnerCount;

NvBool NV_API_CALL rm_sysmem_owners_pending(void)
{
    return portAtomicOrU32(&nvSysmemOwnerCount, 0) != 0 ||
           virtmemCheckedMappingsPending() || kchannelRetirePendingChecked() ||
           vidmemRetirePendingChecked() ||
           kgraphicsGoldenRetainedPendingChecked();
}

static NV_SYSMEM_LIFETIME *_memSysmemOwner(Memory *memory)
{
    NV_SYSMEM_LIFETIME *owner;
    if (memory == NULL || !rmapiLockIsOwner()) return NULL;
    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
        if (owner->memory == memory) return owner;
    return NULL;
}

/*
 * A checked allocation can have multiple Memory wrappers after an RM
 * DupObject.  The single lifetime record continues to own the backing; the
 * circular Memory dup list owns the individual resource-server wrappers.
 */
static NV_SYSMEM_LIFETIME *_memSysmemBackingOwner(Memory *memory)
{
    NV_SYSMEM_LIFETIME *owner, *match = NULL;
    MEMORY_DESCRIPTOR *descriptor;

    if (memory == NULL || !rmapiLockIsOwner() ||
        (descriptor = memory->pMemDesc) == NULL)
        return NULL;

    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
    {
        if (owner->descriptor != descriptor || owner->memory == NULL)
            continue;
        if (match != NULL)
            return NULL;
        match = owner;
    }
    return match;
}

static NV_STATUS
_memValidateSysmemDupGroupChecked(NV_SYSMEM_LIFETIME *owner)
{
    MEMORY_DESCRIPTOR *descriptor;
    Memory *first, *memory;
    NvU32 count = 0, descriptorOwners = 0;

    if (!rmapiLockIsWriteOwner() || owner == NULL ||
        (descriptor = owner->descriptor) == NULL ||
        (first = owner->memory) == NULL)
        return NV_ERR_INVALID_LOCK_STATE;
    if (owner->remote != NV_SYSMEM_LOCAL || !owner->published ||
        owner->retiring || owner->released || owner->lastError != NV_OK ||
        descriptor->_addressSpace != ADDR_SYSMEM ||
        descriptor->Allocated == 0 || descriptor->RefCount == 0 ||
        descriptor->DupCount == 0 ||
        descriptor->Allocated != descriptor->RefCount ||
        descriptor->RefCount != descriptor->DupCount ||
        memdescGetMemData(descriptor) == NULL ||
        descriptor->_pIommuMappings != NULL ||
        descriptor->childDescriptorCnt != 0 ||
        descriptor->_pParentDescriptor != NULL ||
        memdescIsSubMemoryMemDesc(descriptor) ||
        memdescHasSubDeviceMemDescs(descriptor) ||
        descriptor->_pInternalMapping != NULL ||
        descriptor->_pStandbyBuffer != NULL ||
        descriptor->bInvalidateL2OnFree ||
        memdescGetDestroyCallbackList(descriptor) != NULL ||
        descriptor->_pMemDataReleaseCallback != NULL ||
        memdescIsCarveoutMemory(descriptor) ||
        memdescGetFlag(descriptor, MEMDESC_FLAGS_GUEST_ALLOCATED) ||
        memdescGetFlag(descriptor, MEMDESC_FLAGS_PEER_IO_MEM) ||
        memdescGetFlag(descriptor, MEMDESC_FLAGS_ALLOC_FROM_SCANOUT_CARVEOUT))
        return NV_ERR_NOT_SUPPORTED;

    memory = first;
    do
    {
        RsResourceRef *ref;

        if (memory == NULL || memory->pGpu == NULL ||
            memory->dupListItem.pNext == NULL ||
            memory->dupListItem.pPrev == NULL ||
            memory->pMemDesc != descriptor || memory->pGpu != descriptor->pGpu ||
            memory->pDevice == NULL || !memory->bConstructed ||
            memory->bRpcAlloc || memory->bRegisteredWithGsp ||
            staticCast(memory, RmResource)->bRpcFree ||
            memory->pHwResource != NULL ||
            memory->KernelVAddr != NvP64_NULL ||
            memory->KernelMapPriv != NvP64_NULL ||
            memory->vgpuNsIntr.isSemaMemValidationEnabled)
            return NV_ERR_NOT_SUPPORTED;

        ref = RES_GET_REF(memory);
        if (ref == NULL || ref->pResource != staticCast(memory, RsResource) ||
            ref->externalClassId != NV01_MEMORY_SYSTEM ||
            ref->internalClassId != classId(SystemMemory) ||
            listCount(&ref->cpuMappings) != 0 ||
            listCount(&ref->backRefs) != 0 ||
            mapCount(&ref->interMappingContextMap) != 0 ||
            listCount(&ref->interBackRefsMappable) != 0 ||
            listCount(&ref->interBackRefsContext) != 0 ||
            multimapCountItems(&ref->childRefMap) != 0 ||
            multimapCountItems(&ref->depRefMap) != 0 ||
            multimapCountItems(&ref->depBackRefMap) != 0)
            return NV_ERR_NOT_SUPPORTED;

        if (memory->isMemDescOwner)
            descriptorOwners++;
        count++;
        if (count > descriptor->DupCount)
            return NV_ERR_INVALID_STATE;
        memory = memory->dupListItem.pNext;
    } while (memory != first);

    if (count != descriptor->DupCount || descriptorOwners != 1 ||
        !owner->memory->isMemDescOwner ||
        memdescGetKernelMapping(descriptor) != NvP64_NULL ||
        memdescGetKernelMappingPriv(descriptor) != NvP64_NULL)
        return NV_ERR_NOT_SUPPORTED;
    return NV_OK;
}

NvBool memHasSysmemLifetimeChecked(Memory *memory)
{
    return _memSysmemOwner(memory) != NULL;
}

NV_STATUS memCheckSysmemHandleChecked(NvHandle client, NvHandle handle,
                                     NvBool newClient)
{
    NV_SYSMEM_LIFETIME *owner;
    if (!rmapiLockIsOwner()) return NV_ERR_INVALID_LOCK_STATE;
    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
        if (owner->memory == NULL &&
            ((newClient && owner->client == handle) ||
             (!newClient && owner->client == client && owner->handle == handle)))
            return NV_ERR_STATE_IN_USE;
    return NV_OK;
}

NV_STATUS memCheckSysmemUseChecked(RsResourceRef *ref)
{
    Memory *memory;
    NV_SYSMEM_LIFETIME *owner;
    if (ref == NULL || ref->pResource == NULL) return NV_OK;
    NV_STATUS status = virtmemCheckUseChecked(ref);
    if (status != NV_OK) return status;
    status = kchannelCheckUseRetireChecked(ref);
    if (status != NV_OK) return status;
    status = vidmemCheckUseRetireChecked(ref);
    if (status != NV_OK) return status;
    memory = dynamicCast(ref->pResource, Memory);
    if (memory == NULL) return NV_OK;
    if (!rmapiLockIsOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (memory->pMemDesc == NULL) return NV_ERR_INVALID_OBJECT;
    owner = _memSysmemBackingOwner(memory);
    if (owner != NULL && (owner->retiring || owner->released ||
                         owner->remote == NV_SYSMEM_REMOTE_UNCERTAIN))
        return NV_ERR_STATE_IN_USE;
    return NV_OK;
}

/*
 * Admit the direct mapping observed on the selected TU102 allocation only
 * after its native allocation has no mmap-context or devmap references.
 * The kernel watchdog mapping has no such native user references; a direct
 * client mapping must additionally pass osFreePagesCheck(m, 1).  That check
 * proves RM is the sole remaining native allocation owner without consuming
 * the owner.  RsCpuMapping remains linked until the checked client helper
 * receives NV_OK.
 *
 * Other resource classes keep the ordinary Resource Server path.  Once a
 * published local SystemMemory owner reaches this gate, an unsupported shape
 * must fail closed rather than fall back to the legacy helper which discards
 * the mapping record after an unmap error.
 */
NV_STATUS
memAdmitSysmemCpuUnmapChecked
(
    RsResourceRef *ref,
    RsCpuMapping *mapping,
    NvBool *checked
)
{
    Memory *memory;
    MEMORY_DESCRIPTOR *m;
    NV_SYSMEM_LIFETIME *owner;
    NvBool kernelMapping;

    if (checked == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *checked = NV_FALSE;
    if (ref == NULL || mapping == NULL || ref->pResource == NULL)
        return NV_OK;

    memory = dynamicCast(ref->pResource, Memory);
    if (memory == NULL || (m = memory->pMemDesc) == NULL ||
        m->_addressSpace != ADDR_SYSMEM)
        return NV_OK;

    if (ref->externalClassId == RM_USER_SHARED_DATA)
    {
        GpuUserSharedData *rusd = dynamicCast(ref->pResource,
                                               GpuUserSharedData);
        NV_STATUS nativeStatus = osFreePagesCheck(m, 1);

        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CLEANUP34 U10 rusd=%u internal=0x%x context=%u "
            "context_ext=0x%x context_int=0x%x resourceok=%u private=%u "
            "kernel=%u privgpu=%u privtoken=%u protect=0x%x "
            "offset=0x%llx length=0x%llx size=0x%llx linear=%u "
            "flags=0x%x direct=%u clientspace=%u osdesc=%u ranges=%u "
            "pid=%u current=%u pidmatch=%u internalmap=%u imaprefs=%u "
            "registered=%u kva=%u native=0x%x client=0x%x resource=0x%x\n",
            rusd != NULL, ref->internalClassId,
            mapping->pContextRef != NULL,
            mapping->pContextRef != NULL ?
                mapping->pContextRef->externalClassId : 0,
            mapping->pContextRef != NULL ?
                mapping->pContextRef->internalClassId : 0,
            mapping->pResourceRef == ref, mapping->pPrivate != NULL,
            mapping->pPrivate != NULL && mapping->pPrivate->bKernel,
            mapping->pPrivate != NULL &&
                mapping->pPrivate->pGpu == memory->pGpu,
            mapping->pPrivate != NULL &&
                mapping->pPrivate->pPriv != NvP64_NULL,
            mapping->pPrivate != NULL ? mapping->pPrivate->protect : 0,
            mapping->offset, mapping->length, memdescGetSize(m),
            mapping->pLinearAddress != NvP64_NULL, mapping->flags,
            FLD_TEST_DRF(OS33, _FLAGS, _MAPPING, _DIRECT, mapping->flags),
            FLD_TEST_DRF(OS33, _FLAGS, _MEM_SPACE, _CLIENT, mapping->flags),
            FLD_TEST_DRF(OS33, _FLAGS, _OS_DESCRIPTOR, _ENABLE,
                         mapping->flags),
            mapping->pPrivate != NULL ?
                mapping->pPrivate->memArea.numRanges : 0,
            mapping->processId, osGetCurrentProcess(),
            mapping->processId == osGetCurrentProcess(),
            m->_pInternalMapping != NULL, m->_internalMappingRefCount,
            memory->bRegisteredWithGsp,
            memory->KernelVAddr != NvP64_NULL, nativeStatus,
            ref->pClient->hClient, ref->hResource);

        if (rusd == NULL || !rmapiLockIsWriteOwner() ||
            memory->pGpu == NULL || !IsTU102(memory->pGpu) ||
            IS_VIRTUAL(memory->pGpu) || !IS_GSP_CLIENT(memory->pGpu) ||
            memory->pDevice == NULL || memory->pSubDevice == NULL ||
            GPU_RES_GET_GPU(memory->pSubDevice) != memory->pGpu ||
            GPU_RES_GET_DEVICE(memory->pSubDevice) != memory->pDevice ||
            ref->internalClassId != classId(GpuUserSharedData) ||
            ref->pParentRef != RES_GET_REF(memory->pSubDevice) ||
            m != memory->pGpu->userSharedData.pMemDesc ||
            m->_pInternalMapping != memory->pGpu->userSharedData.pMapBuffer ||
            m->_internalMappingRefCount != 1 || m->RefCount != 2 ||
            m->DupCount != 1 || m->childDescriptorCnt != 0 ||
            m->_pParentDescriptor != NULL || m->_pIommuMappings != NULL ||
            !memory->bConstructed || memory->bRegisteredWithGsp ||
            memory->bRpcAlloc || staticCast(memory, RmResource)->bRpcFree ||
            memory->pHwResource != NULL || memory->KernelVAddr != NvP64_NULL ||
            listCount(&ref->cpuMappings) != 1 ||
            listHead(&ref->cpuMappings) != mapping ||
            listCount(&ref->backRefs) != 0 ||
            mapCount(&ref->interMappingContextMap) != 0 ||
            listCount(&ref->interBackRefsMappable) != 0 ||
            listCount(&ref->interBackRefsContext) != 0 ||
            multimapCountItems(&ref->childRefMap) != 0 ||
            multimapCountItems(&ref->depRefMap) != 0 ||
            multimapCountItems(&ref->depBackRefMap) != 0 ||
            mapping->pResourceRef != ref || mapping->pContextRef == NULL ||
            mapping->pContextRef != ref->pParentRef ||
            mapping->pContextRef->internalClassId != classId(Subdevice) ||
            mapping->pPrivate == NULL || mapping->pPrivate->bKernel ||
            mapping->pPrivate->pGpu != memory->pGpu ||
            mapping->pPrivate->pPriv != NvP64_NULL ||
            mapping->pPrivate->protect != NV_PROTECT_READABLE ||
            mapping->pPrivate->memArea.numRanges != 0 ||
            mapping->offset != 0 || mapping->length != memdescGetSize(m) ||
            mapping->pLinearAddress == NvP64_NULL ||
            mapping->processId != osGetCurrentProcess() ||
            !FLD_TEST_DRF(OS33, _FLAGS, _MAPPING, _DIRECT, mapping->flags) ||
            !FLD_TEST_DRF(OS33, _FLAGS, _MEM_SPACE, _CLIENT, mapping->flags) ||
            FLD_TEST_DRF(OS33, _FLAGS, _OS_DESCRIPTOR, _ENABLE,
                         mapping->flags))
            return NV_ERR_NOT_SUPPORTED;

        /* The native devmap reference outlives the first close callback.
         * Leave the Resource Server mapping linked until that reference has
         * actually drained; the later retry performs the checked unmap. */
        if (nativeStatus != NV_OK)
            return nativeStatus;
        *checked = NV_TRUE;
        return NV_OK;
    }

    if (ref->externalClassId != NV01_MEMORY_SYSTEM)
        return NV_OK;

    if (!rmapiLockIsWriteOwner())
        return NV_ERR_INVALID_LOCK_STATE;
    owner = _memSysmemOwner(memory);
    if (owner == NULL)
        return NV_OK;

    NV_PRINTF(LEVEL_ERROR,
        "RTX615_CPUUNMAP_DIAG U00 client=0x%x resource=0x%x internal=0x%x "
        "owner=%u remote=%u published=%u retiring=%u released=%u "
        "constructed=%u registered=%u rpcalloc=%u rpcfree=%u hw=%u "
        "alloc=%u memdata=%u iommu=%u ref=%u dup=%u childdesc=%u "
        "cpu=%u back=%u child=%u dep=%u depback=%u context=%u "
        "kernel=%u privgpu=%u offset=0x%llx length=0x%llx size=0x%llx "
        "flags=0x%x ranges=%u\n",
        ref->pClient->hClient, ref->hResource, ref->internalClassId,
        owner->memory == memory && owner->descriptor == m,
        owner->remote, owner->published, owner->retiring, owner->released,
        memory->bConstructed, memory->bRegisteredWithGsp, memory->bRpcAlloc,
        staticCast(memory, RmResource)->bRpcFree, memory->pHwResource != NULL,
        m->Allocated, memdescGetMemData(m) != NULL,
        m->_pIommuMappings != NULL, m->RefCount, m->DupCount,
        m->childDescriptorCnt, (NvU32)listCount(&ref->cpuMappings),
        (NvU32)listCount(&ref->backRefs),
        (NvU32)multimapCountItems(&ref->childRefMap),
        (NvU32)multimapCountItems(&ref->depRefMap),
        (NvU32)multimapCountItems(&ref->depBackRefMap),
        mapping->pContextRef != NULL,
        mapping->pPrivate != NULL && mapping->pPrivate->bKernel,
        mapping->pPrivate != NULL && mapping->pPrivate->pGpu == memory->pGpu,
        mapping->offset, mapping->length, memdescGetSize(m), mapping->flags,
        mapping->pPrivate != NULL ? mapping->pPrivate->memArea.numRanges : 0);

    kernelMapping = mapping->pPrivate != NULL && mapping->pPrivate->bKernel;

    if (owner->memory != memory || owner->descriptor != m ||
        owner->device == NULL || owner->remote != NV_SYSMEM_LOCAL ||
        !owner->published || owner->retiring || owner->released ||
        owner->lastError != NV_OK ||
        ref->internalClassId != classId(SystemMemory) ||
        memory->pGpu == NULL || memory->pGpu != m->pGpu ||
        !IsTU102(memory->pGpu) || IS_VIRTUAL(memory->pGpu) ||
        !IS_FW_CLIENT(memory->pGpu) ||
        gpuIsCCFeatureEnabled(memory->pGpu) ||
        memory->pGpu->pGpuArch->bGpuArchIsZeroFb ||
        !memory->bConstructed || memory->bRegisteredWithGsp ||
        memory->bRpcAlloc || staticCast(memory, RmResource)->bRpcFree ||
        memory->pHwResource != NULL ||
        memory->vgpuNsIntr.isSemaMemValidationEnabled ||
        m->Allocated != 1 || memdescGetMemData(m) == NULL ||
        m->_pIommuMappings != NULL || m->RefCount != 1 || m->DupCount != 1 ||
        m->childDescriptorCnt != 0 || m->_pParentDescriptor != NULL ||
        listCount(&ref->cpuMappings) != 1 ||
        listHead(&ref->cpuMappings) != mapping ||
        listCount(&ref->backRefs) != 0 ||
        mapCount(&ref->interMappingContextMap) != 0 ||
        listCount(&ref->interBackRefsMappable) != 0 ||
        listCount(&ref->interBackRefsContext) != 0 ||
        multimapCountItems(&ref->childRefMap) != 0 ||
        multimapCountItems(&ref->depRefMap) != 0 ||
        multimapCountItems(&ref->depBackRefMap) != 0 ||
        mapping->pResourceRef != ref || mapping->pContextRef == NULL ||
        mapping->pContextRef != ref->pParentRef ||
        mapping->pContextRef->internalClassId != classId(Device) ||
        mapping->pPrivate == NULL ||
        mapping->pPrivate->pGpu != memory->pGpu ||
        mapping->offset != 0 || mapping->length == 0 ||
        mapping->length != memory->Length ||
        mapping->length > memdescGetSize(m) ||
        mapping->pLinearAddress == NvP64_NULL ||
        !FLD_TEST_DRF(OS33, _FLAGS, _MAPPING, _DIRECT, mapping->flags) ||
        !FLD_TEST_DRF(OS33, _FLAGS, _MEM_SPACE, _CLIENT, mapping->flags) ||
        FLD_TEST_DRF(OS33, _FLAGS, _OS_DESCRIPTOR, _ENABLE, mapping->flags) ||
        mapping->pPrivate->memArea.numRanges != 0)
        return NV_ERR_NOT_SUPPORTED;

    /*
     * nv_free_user_mapping() is intentionally a no-op on illumos.  Removing
     * the Resource Server record is therefore safe only when the native
     * allocation itself reports that RM owns the sole remaining reference.
     * The existing kernel mapping is not represented by a native user hold.
     */
    if (!kernelMapping && osFreePagesCheck(m, 1) != NV_OK)
        return NV_ERR_STATE_IN_USE;

    *checked = NV_TRUE;
    return NV_OK;
}

NV_STATUS
memCommitSysmemFreeAfterTlsChecked
(
    RsResourceRef *ref
)
{
    GpuUserSharedData *rusd;
    VideoMemory *video;
    Memory *memory;

    if (ref == NULL || ref->pResource == NULL)
        return NV_OK;
    if (ref->externalClassId == RM_USER_SHARED_DATA)
    {
        rusd = dynamicCast(ref->pResource, GpuUserSharedData);
        if (rusd == NULL)
            return NV_ERR_NOT_SUPPORTED;
        return gpushareddataCommitFreeChecked(rusd, ref);
    }

    video = dynamicCast(ref->pResource, VideoMemory);
    if (video == NULL)
        return NV_OK;
    memory = staticCast(video, Memory);
    if (memory->pGpu == NULL || !IsTU102(memory->pGpu) ||
        IS_VIRTUAL(memory->pGpu) || !IS_GSP_CLIENT(memory->pGpu) ||
        memory->pMemDesc == NULL || memory->pMemDesc->DupCount <= 1)
        return NV_OK;

    return memDetachLocalFbWrapperChecked(memory, NV_TRUE);
}

NV_STATUS memBeginSysmemLifetimeChecked(Memory *memory)
{
    NV_SYSMEM_LIFETIME *owner;
    OBJGPU *gpu = memory->pGpu;
    nv_priv_t *device = NULL;
    if (!rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (gpu != NULL)
    {
        if (!IsTU102(gpu) || IS_VIRTUAL(gpu) || !IS_FW_CLIENT(gpu) ||
            gpuIsCCFeatureEnabled(gpu) || gpu->pGpuArch->bGpuArchIsZeroFb)
            return NV_ERR_NOT_SUPPORTED;
        device = NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu));
        if (device == NULL || device->shutdown_checked)
            return NV_ERR_STATE_IN_USE;
    }
    if (gpu == NULL)
    {
        NV_STATUS retry = memRetrySysmemOwnersChecked(NULL, NV_FALSE);
        if (retry != NV_OK) return retry;
    }
    if (_memSysmemOwner(memory) != NULL) return NV_ERR_INVALID_STATE;
    owner = portMemAllocNonPaged(sizeof(*owner));
    if (owner == NULL) return NV_ERR_NO_MEMORY;
    portMemSet(owner, 0, sizeof(*owner));
    owner->memory = memory; owner->device = device;
    owner->client = RES_GET_CLIENT_HANDLE(memory);
    owner->parent = RES_GET_PARENT_HANDLE(memory);
    owner->handle = RES_GET_HANDLE(memory);
    owner->next = nvSysmemOwners; nvSysmemOwners = owner;
    if (device != NULL)
    {
        owner->deviceNext = device->sysmem_owners;
        device->sysmem_owners = owner;
    }
    portAtomicIncrementU32(&nvSysmemOwnerCount);
    return NV_OK;
}

static void _memRemoveSysmemOwner(NV_SYSMEM_LIFETIME *owner)
{
    NV_SYSMEM_LIFETIME **link = &nvSysmemOwners;
    while (*link != owner) link = &(*link)->next;
    *link = owner->next;
    if (owner->device != NULL)
    {
        link = &owner->device->sysmem_owners;
        while (*link != owner) link = &(*link)->deviceNext;
        *link = owner->deviceNext;
    }
    portAtomicDecrementU32(&nvSysmemOwnerCount);
    portMemFree(owner);
}

void memTrackSysmemDescriptorChecked(Memory *memory, MEMORY_DESCRIPTOR *m)
{
    NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(memory);
    if (owner != NULL) owner->descriptor = m;
}

void memPublishSysmemLifetimeChecked(Memory *memory)
{
    NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(memory);
    if (owner != NULL) owner->published = NV_TRUE;
}

/* The completion here is the matched RPC FREE reply for this object, never
 * generic GPU idle. Callers exclude local mappings/dependencies and extra
 * descriptor/IOVA references before entering. A lost reply stays uncertain;
 * NOT_FOUND and FULLCHIP_RESET are not proof of this object's retirement. */
static NV_STATUS _memRetireRemoteSysmemChecked(NV_SYSMEM_LIFETIME *owner)
{
    NV_STATUS status = NV_OK;
    MEMORY_DESCRIPTOR *m = owner->descriptor;
    if (owner->remote == NV_SYSMEM_LOCAL ||
        owner->remote == NV_SYSMEM_REMOTE_RETIRED) return NV_OK;
    if (m == NULL || m->pGpu == NULL ||
        (!rmGpuLockIsOwner() && !rmDeviceGpuLockIsOwner(m->pGpu->gpuInstance)))
        return NV_ERR_INVALID_LOCK_STATE;
    NV_RM_RPC_FREE(m->pGpu, owner->client, owner->parent, owner->handle, status);
    owner->lastError = status;
    if (status != NV_OK)
        return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
    owner->remote = NV_SYSMEM_REMOTE_RETIRED;
    if (owner->memory != NULL) owner->memory->bRegisteredWithGsp = NV_FALSE;
    return NV_OK;
}

/* NoDeviceMemory is CPU_ONLY. SystemMemory selected constructors map their
 * notifier BEFORE registration/tree insertion and have no fallible work
 * after insertion. Thus a failed selected constructor has no published
 * Memory/tree/dup ownership to detach. Keep the actual descriptor intact
 * on failed unbind/cache cleanup; do not move raw IOVA-array pointers. */
NV_STATUS memAbortSysmemCtorChecked(Memory *memory, MEMORY_DESCRIPTOR *m)
{
    NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(memory);
    NV_STATUS status;
    if (!rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (owner == NULL) return NV_ERR_INVALID_STATE;
    if (m == NULL) m = owner->descriptor;
    owner->descriptor = m;
    if (owner->published || memory->bConstructed) return NV_ERR_NOT_SUPPORTED;
    if (memory->KernelVAddr != NvP64_NULL)
    {
        /* Retain the canonical tokens with the descriptor, not the dying
         * Memory. The allocation-wide native KVA stays owned until release. */
        memdescSetKernelMapping(m, memory->KernelVAddr);
        memdescSetKernelMappingPriv(m, memory->KernelMapPriv);
    }
    owner->memory = NULL;
    memory->pMemDesc = NULL;
    memory->KernelVAddr = memory->KernelMapPriv = NvP64_NULL;
    memory->bRegisteredWithGsp = NV_FALSE;
    owner->retiring = NV_TRUE;
    if (m == NULL)
    {
        _memRemoveSysmemOwner(owner); return NV_OK;
    }
    status = memRetrySysmemOwnersChecked(m->pGpu, NV_FALSE);
    /* A record may remain reachable from the device/global root. Returning
     * an error is not a completed free; NVOC may now delete only Memory. */
    return status;
}

static NV_STATUS _memRetrySysmemOwnersChecked(OBJGPU *gpu, NvBool terminal,
                                             NvHandle clientFilter)
{
    NV_SYSMEM_LIFETIME *owner, *next;
    NV_STATUS status;
    if (!rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (terminal && (gpu == NULL || !osGpuTerminalShutdownComplete(gpu)))
        return NV_ERR_INVALID_STATE;
    for (owner = nvSysmemOwners; owner != NULL; owner = next)
    {
        MEMORY_DESCRIPTOR *m = owner->descriptor;
        next = owner->next;
        if (clientFilter != 0 && owner->client != clientFilter) continue;
        if (owner->memory != NULL || m == NULL || m->pGpu != gpu) continue;
        if (owner->published) return NV_ERR_NOT_SUPPORTED;
        if (m->Allocated == 0 && memdescGetMemData(m) == NULL &&
            m->_pIommuMappings == NULL)
        {
            /* Before allocation, a plain constructor-created descriptor has
             * no OS, remote or callback owner to release. Do not destroy an
             * arbitrary descriptor merely because it has no MemData. */
            if (owner->remote != NV_SYSMEM_LOCAL || m->RefCount != 1 ||
                m->DupCount > 1 || m->childDescriptorCnt != 0 ||
                m->_addressSpace != ADDR_SYSMEM ||
                memdescIsSubMemoryMemDesc(m) || memdescHasSubDeviceMemDescs(m) ||
                m->_pInternalMapping != NULL || m->_pStandbyBuffer != NULL ||
                m->bInvalidateL2OnFree || memdescGetDestroyCallbackList(m) != NULL ||
                m->_pMemDataReleaseCallback != NULL || memdescIsCarveoutMemory(m))
                return NV_ERR_NOT_SUPPORTED;
        }
        else
        {
            status = memdescFreeUnpublishedSysmemChecked(m, NV_FALSE);
            if (status != NV_OK) return status;
        }
        if (terminal)
        {
            /* Only never-published failed constructors qualify. Actual
             * terminal GSP/SEC2 completion ends remote descriptor use. */
            owner->remote = NV_SYSMEM_REMOTE_RETIRED;
        }
        status = _memRetireRemoteSysmemChecked(owner);
        if (status != NV_OK) return status;
        if (memdescGetKernelMapping(m) != NvP64_NULL)
        {
            memdescUnmap(m, NV_TRUE, memdescGetKernelMapping(m),
                         memdescGetKernelMappingPriv(m));
            memdescSetKernelMapping(m, NvP64_NULL);
            memdescSetKernelMappingPriv(m, NvP64_NULL);
        }
        if (m->Allocated == 0 && memdescGetMemData(m) == NULL &&
            m->_pIommuMappings == NULL)
            status = NV_OK;
        else
        {
            /* Preserve the real Allocated0 partial-allocation state. */
            status = memdescFreeUnpublishedSysmemChecked(m, NV_TRUE);
        }
        owner->lastError = status;
        if (status != NV_OK) return status;
        memdescDestroy(m);
        _memRemoveSysmemOwner(owner);
    }
    return NV_OK;
}

NV_STATUS memRetrySysmemOwnersChecked(OBJGPU *gpu, NvBool terminal)
{
    return _memRetrySysmemOwnersChecked(gpu, terminal, 0);
}

NV_STATUS memCheckSysmemAncestorFreeChecked(NvHandle client, NvHandle handle)
{
    NV_SYSMEM_LIFETIME *owner;
    NV_STATUS status;
    NvBool retryCpu = NV_FALSE;
    if (!rmapiLockIsOwner()) return NV_ERR_INVALID_LOCK_STATE;
    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
        if (owner->client == client && owner->memory == NULL &&
            owner->descriptor != NULL && owner->descriptor->pGpu == NULL &&
            (handle == client || handle == owner->parent))
            retryCpu = NV_TRUE;
    if (retryCpu)
    {
        status = _memRetrySysmemOwnersChecked(NULL, NV_FALSE, client);
        if (status != NV_OK) return status;
    }
    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
        if (owner->client == client && (handle == client || handle == owner->parent) &&
            (owner->memory == NULL ||
            (owner->retiring && !owner->published)))
            return NV_ERR_STATE_IN_USE;
    return NV_OK;
}

NV_STATUS memCheckSysmemClientFreeChecked(NvHandle client)
{
    return memCheckSysmemAncestorFreeChecked(client, client);
}

NV_STATUS memCheckSysmemDeviceEmptyChecked(OBJGPU *gpu)
{
    NV_SYSMEM_LIFETIME *owner;
    nv_priv_t *device = NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu));
    /* NoDevice OS allocations select an attached dip, without a GPU in the
     * memdesc. Until a per-dip RM ownership interface exists, keep every
     * device attached while any such live/failed-constructor owner remains.
     * Normal successful NoDevice frees remove the reservation. */
    for (owner = nvSysmemOwners; owner != NULL; owner = owner->next)
        if (owner->device == NULL) return NV_ERR_STATE_IN_USE;
    return device != NULL && device->sysmem_owners != NULL ?
           NV_ERR_STATE_IN_USE : NV_OK;
}

void memCommitSysmemResourceChecked(RsResourceRef *ref)
{
    Memory *memory = dynamicCast(ref->pResource, Memory);
    if (memory != NULL) memPublishSysmemLifetimeChecked(memory);
}

/* Declaration of the checked metadata-only companion defined below. */
NV_STATUS memDestructCommonWithDeviceChecked(Memory *);

NV_STATUS memAbortSysmemResourceChecked(RsResourceRef *ref, NvBool *transferred)
{
    Memory *memory = dynamicCast(ref->pResource, Memory);
    NV_SYSMEM_LIFETIME *owner;
    NV_STATUS status;
    *transferred = NV_TRUE;
    if (memory == NULL || (owner = _memSysmemOwner(memory)) == NULL)
        return NV_OK;
    *transferred = NV_FALSE;
    if (!rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (owner->published) return NV_ERR_NOT_SUPPORTED;
    owner->retiring = NV_TRUE;
    /* After class success but before resource-server commit, the btree can
     * be linked even though parent indexing/rights grant subsequently fails.
     * Validate the selected exclusive shape before removing that metadata.
     * A rejected shape keeps the actual resource/ref/device owner alive. */
    status = memPrepareSysmemFreeChecked(ref, NV_FALSE);
    if (status != NV_OK) return status;
    if (memory->bConstructed && memory->pDevice != NULL)
    {
        status = memDestructCommonWithDeviceChecked(memory);
        if (status != NV_OK) return status;
    }
    memory->bConstructed = NV_FALSE;
    status = memAbortSysmemCtorChecked(memory, memory->pMemDesc);
    *transferred = memory->pMemDesc == NULL;
    return status;
}
#endif

#if defined(NV_SUNOS)
/* SPDX-License-Identifier: MIT */
static NV_STATUS _memDetachSysmemNotifierChecked(Memory *memory, NvBool release)
{
    OBJGPU *gpu = memory->pGpu;
    NvU32 i;
    if (gpu == NULL) return NV_OK;
    /* gpuNotifySubDeviceEvent acquires this lock before incrementing the
     * active notification count. Check and clear under that SAME lock. This
     * is CPU-reader exclusion only, never a GPU/DMA completion predicate. */
    portSyncSpinlockAcquire(gpu->pSubdeviceBackReferencesLock);
    for (i = 0; i < gpu->numSubdeviceBackReferences; ++i)
    {
        Subdevice *sub = gpu->pSubdeviceBackReferences[i];
        if (sub != NULL && sub->pNotifierMemory == memory &&
            portAtomicOrU32(&sub->notificationRefCount, 0) != 0)
        {
            portSyncSpinlockRelease(gpu->pSubdeviceBackReferencesLock);
            return NV_ERR_STATE_IN_USE;
        }
    }
    if (release)
        for (i = 0; i < gpu->numSubdeviceBackReferences; ++i)
        {
            Subdevice *sub = gpu->pSubdeviceBackReferences[i];
            if (sub != NULL && sub->pNotifierMemory == memory)
            {
                sub->hNotifierMemory = NV01_NULL_OBJECT;
                sub->pNotifierMemory = NULL;
            }
        }
    portSyncSpinlockRelease(gpu->pSubdeviceBackReferencesLock);
    return NV_OK;
}

/*
 * Release one wrapper from a checked shared SystemMemory descriptor.  The
 * backing owner moves only when its current wrapper is the one being freed.
 * All operations after the btree unlink are non-fallible under the validated
 * RefCount/Allocated/DupCount equality.
 */
static NV_STATUS
_memPrepareSharedSysmemFreeChecked(RsResourceRef *ref,
                                   NV_SYSMEM_LIFETIME *owner,
                                   Memory *memory,
                                   NvBool release)
{
    MEMORY_DESCRIPTOR *descriptor = memory->pMemDesc;
    Memory *successor;
    NV_STATUS status;

    status = _memValidateSysmemDupGroupChecked(owner);
    if (status != NV_OK)
        return status;
    if (descriptor->DupCount <= 1)
        return NV_ERR_INVALID_STATE;
    if (ref != RES_GET_REF(memory))
        return NV_ERR_INVALID_OBJECT;

    /* Keep notifier exclusion, metadata unlink, and notifier removal in one
     * phase.  Once the btree unlink succeeds, every remaining operation is
     * non-fallible under the validated narrow shape. */
    portSyncSpinlockAcquire(memory->pGpu->pSubdeviceBackReferencesLock);
    {
        NvU32 i;
        for (i = 0; i < memory->pGpu->numSubdeviceBackReferences; ++i)
        {
            Subdevice *sub = memory->pGpu->pSubdeviceBackReferences[i];
            if (sub != NULL && sub->pNotifierMemory == memory &&
                portAtomicOrU32(&sub->notificationRefCount, 0) != 0)
            {
                portSyncSpinlockRelease(
                    memory->pGpu->pSubdeviceBackReferencesLock);
                return NV_ERR_STATE_IN_USE;
            }
        }
        if (!release)
        {
            portSyncSpinlockRelease(
                memory->pGpu->pSubdeviceBackReferencesLock);
            return NV_OK;
        }

        status = btreeUnlink(&memory->Node,
                             &memory->pDevice->DevMemoryTable);
        if (status != NV_OK)
        {
            portSyncSpinlockRelease(
                memory->pGpu->pSubdeviceBackReferencesLock);
            return status;
        }
        for (i = 0; i < memory->pGpu->numSubdeviceBackReferences; ++i)
        {
            Subdevice *sub = memory->pGpu->pSubdeviceBackReferences[i];
            if (sub != NULL && sub->pNotifierMemory == memory)
            {
                sub->hNotifierMemory = NV01_NULL_OBJECT;
                sub->pNotifierMemory = NULL;
            }
        }
    }
    portSyncSpinlockRelease(memory->pGpu->pSubdeviceBackReferencesLock);

    successor = memory->dupListItem.pNext;
    descriptor->DupCount--;
    if (memory->isMemDescOwner)
        successor->isMemDescOwner = NV_TRUE;
    memory->dupListItem.pPrev->dupListItem.pNext =
        memory->dupListItem.pNext;
    memory->dupListItem.pNext->dupListItem.pPrev =
        memory->dupListItem.pPrev;
    memory->dupListItem.pNext = memory->dupListItem.pPrev = NULL;
    memory->bConstructed = NV_FALSE;

    NV_ASSERT(successor != NULL && successor != memory);
    NV_ASSERT(descriptor->DupCount > 0);
    NV_ASSERT(descriptor->RefCount == descriptor->DupCount + 1);
    NV_ASSERT(descriptor->Allocated == descriptor->RefCount);

    if (owner->memory == memory)
    {
        owner->memory = successor;
        owner->client = RES_GET_CLIENT_HANDLE(successor);
        owner->parent = RES_GET_PARENT_HANDLE(successor);
        owner->handle = RES_GET_HANDLE(successor);
    }

    descriptor->Allocated--;
    memory->pMemDesc = NULL;
    memory->KernelVAddr = NvP64_NULL;
    memory->KernelMapPriv = NvP64_NULL;
    memdescDestroy(descriptor);

    NV_PRINTF(LEVEL_ERROR,
        "RTX615_EGL_DUPLIFE D02 wrapper-release client=0x%x resource=0x%x "
        "remaining=%u owner_client=0x%x owner_resource=0x%x\n",
        ref->pClient->hClient, ref->hResource, descriptor->DupCount,
        owner->client, owner->handle);
    return NV_OK;
}

/* SPDX-License-Identifier: MIT */
NV_STATUS
memPrepareSysmemFreeChecked(RsResourceRef *ref, NvBool release)
{
    Memory *memory = dynamicCast(ref->pResource, Memory);
    MEMORY_DESCRIPTOR *m;
    NV_SYSMEM_LIFETIME *owner;
    NV_STATUS status;
    NODE *node = NULL;
    NvBool diag, diagRusd;
    if (memory == NULL || (m = memory->pMemDesc) == NULL ||
        m->_addressSpace != ADDR_SYSMEM)
        return NV_OK;
    diag = ref->externalClassId == NV01_MEMORY_SYSTEM;
    diagRusd = ref->externalClassId == RM_USER_SHARED_DATA;
    if (diagRusd)
        return gpushareddataPrepareFreeChecked(
            dynamicCast(ref->pResource, GpuUserSharedData), ref, release);
    owner = _memSysmemBackingOwner(memory);
    if (owner == NULL)
    {
        if (diag)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_DIAG MLEG client=0x%x resource=0x%x "
                "alloc=%u memdata=%u iommu=%u\n",
                ref->pClient->hClient, ref->hResource, m->Allocated,
                memdescGetMemData(m) != NULL, m->_pIommuMappings != NULL);
        if (diagRusd)
        {
            GpuUserSharedData *rusd = dynamicCast(ref->pResource,
                                                   GpuUserSharedData);
            NODE *diagNode = NULL;
            NV_STATUS diagBtree = memory->pDevice != NULL ?
                btreeSearch(memory->Node.keyStart, &diagNode,
                            memory->pDevice->DevMemoryTable) :
                NV_ERR_INVALID_STATE;

            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CLEANUP32 S10 owner=0 apiwrite=%u gpu=%u "
                "rusd=%u alloc=%u memdata=%u iommu=%u ref=%u dup=%u "
                "childdesc=%u parentdesc=%u internal=%u cpu=%u back=%u "
                "inter=%u imappable=%u icontext=%u child=%u dep=%u "
                "depback=%u constructed=%u rpcalloc=%u rpcfree=%u hw=%u "
                "client=0x%x resource=0x%x release=%u\n",
                rmapiLockIsWriteOwner(), m->pGpu != NULL,
                m->pGpu != NULL && m == m->pGpu->userSharedData.pMemDesc,
                m->Allocated, memdescGetMemData(m) != NULL,
                m->_pIommuMappings != NULL, m->RefCount, m->DupCount,
                m->childDescriptorCnt, m->_pParentDescriptor != NULL,
                m->_pInternalMapping != NULL,
                (NvU32)listCount(&ref->cpuMappings),
                (NvU32)listCount(&ref->backRefs),
                (NvU32)mapCount(&ref->interMappingContextMap),
                (NvU32)listCount(&ref->interBackRefsMappable),
                (NvU32)listCount(&ref->interBackRefsContext),
                (NvU32)multimapCountItems(&ref->childRefMap),
                (NvU32)multimapCountItems(&ref->depRefMap),
                (NvU32)multimapCountItems(&ref->depBackRefMap),
                memory->bConstructed, memory->bRpcAlloc,
                staticCast(memory, RmResource)->bRpcFree,
                memory->pHwResource != NULL, ref->pClient->hClient,
                ref->hResource, release);
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CLEANUP33 S13 rusdobj=%u memref=%u device=%u "
                "subdev=%u parentdev=%u nodeok=%u startok=%u endok=%u "
                "dataok=%u btree=0x%x selfnext=%u selfprev=%u "
                "polled=0x%llx interval=%u globalmask=0x%llx "
                "globalinterval=%u defaultinterval=%u mapbuffer=%u "
                "client=0x%x resource=0x%x release=%u\n",
                rusd != NULL, memory->RefCount, memory->pDevice != NULL,
                memory->pSubDevice != NULL,
                memory->pDevice != NULL &&
                    ref->pParentRef == RES_GET_REF(memory->pDevice),
                diagNode == &memory->Node,
                memory->Node.keyStart == ref->hResource,
                memory->Node.keyEnd == ref->hResource,
                memory->Node.Data == memory, diagBtree,
                memory->dupListItem.pNext == memory,
                memory->dupListItem.pPrev == memory,
                rusd != NULL ? rusd->polledDataMask : 0,
                rusd != NULL ? rusd->pollingIntervalMs : 0,
                m->pGpu != NULL ?
                    m->pGpu->userSharedData.lastPolledDataMask : 0,
                m->pGpu != NULL ?
                    m->pGpu->userSharedData.pollingIntervalMs : 0,
                m->pGpu != NULL ?
                    m->pGpu->userSharedData.defaultPollingIntervalMs : 0,
                m->pGpu != NULL &&
                    m->pGpu->userSharedData.pMapBuffer != NULL,
                ref->pClient->hClient, ref->hResource, release);
        }
        /* Keep all other legacy shapes blocked, including allocated-zero
         * descriptors that still own MemData after an allocator abort. */
        return (m->Allocated == 0 && memdescGetMemData(m) == NULL &&
                m->_pIommuMappings == NULL) ?
               NV_OK : NV_ERR_NOT_SUPPORTED;
    }
    if (diagRusd)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CLEANUP32 S11 owner=1 remote=%u published=%u "
            "retiring=%u released=%u error=0x%x client=0x%x "
            "resource=0x%x release=%u\n",
            owner->remote, owner->published, owner->retiring,
            owner->released, owner->lastError, ref->pClient->hClient,
            ref->hResource, release);
    if (!rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
    if (owner->released) return NV_OK;
    if (m->DupCount > 1)
    {
        status = _memPrepareSharedSysmemFreeChecked(ref, owner, memory,
                                                     release);
        if (diagRusd)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CLEANUP32 S12 shared status=0x%x client=0x%x "
                "resource=0x%x release=%u\n",
                status, ref->pClient->hClient, ref->hResource, release);
        return status;
    }
    if (diag)
        NV_PRINTF(LEVEL_ERROR,
        "RTX615_SYSMEM_DIAG M00 client=0x%x resource=0x%x class=0x%x "
        "owner=%u remote=%u retiring=%u released=%u published=%u "
        "lasterror=0x%x ownermem=%u ownerdesc=%u ownerdev=%u gpueq=%u "
        "alloc=%u memdata=%u iommu=%u rpcalloc=%u rpcfree=%u hw=%u "
        "constructed=%u registered=%u sema=%u internal=0x%x as=%u "
        "ref=%u dup=%u childdesc=%u parentdesc=%u cpu=%u back=%u inter=%u "
        "imappable=%u icontext=%u child=%u dep=%u depback=%u\n",
        ref->pClient->hClient, ref->hResource, ref->externalClassId,
        owner != NULL, owner->remote, owner->retiring, owner->released,
        owner->published, owner->lastError, owner->memory == memory,
        owner->descriptor == m, owner->device != NULL,
        memory->pGpu == m->pGpu, m->Allocated, memdescGetMemData(m) != NULL,
        m->_pIommuMappings != NULL, memory->bRpcAlloc,
        staticCast(memory, RmResource)->bRpcFree,
        memory->pHwResource != NULL, memory->bConstructed,
        memory->bRegisteredWithGsp,
        memory->vgpuNsIntr.isSemaMemValidationEnabled,
        ref->internalClassId, m->_addressSpace, m->RefCount, m->DupCount,
        m->childDescriptorCnt, m->_pParentDescriptor != NULL,
        (NvU32)listCount(&ref->cpuMappings),
        (NvU32)listCount(&ref->backRefs),
        (NvU32)mapCount(&ref->interMappingContextMap),
        (NvU32)listCount(&ref->interBackRefsMappable),
        (NvU32)listCount(&ref->interBackRefsContext),
        (NvU32)multimapCountItems(&ref->childRefMap),
        (NvU32)multimapCountItems(&ref->depRefMap),
        (NvU32)multimapCountItems(&ref->depBackRefMap));
    if (owner->descriptor != m || memory->pGpu != m->pGpu ||
        memory->bRpcAlloc || staticCast(memory, RmResource)->bRpcFree ||
        memory->pHwResource != NULL ||
        memory->vgpuNsIntr.isSemaMemValidationEnabled ||
        (ref->internalClassId != classId(SystemMemory) &&
         ref->internalClassId != classId(NoDeviceMemory)) ||
        listCount(&ref->cpuMappings) != 0 || listCount(&ref->backRefs) != 0 ||
        mapCount(&ref->interMappingContextMap) != 0 ||
        listCount(&ref->interBackRefsMappable) != 0 ||
        listCount(&ref->interBackRefsContext) != 0 ||
        multimapCountItems(&ref->childRefMap) != 0 ||
        multimapCountItems(&ref->depRefMap) != 0 ||
        multimapCountItems(&ref->depBackRefMap) != 0)
        return NV_ERR_NOT_SUPPORTED;
    if (m->pGpu != NULL)
    {
        if (diag)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_DIAG M01 tu102=%u virtual=%u fw=%u cc=%u "
                "constructed=%u device=%u gpulock=%u devlock=%u\n",
                IsTU102(m->pGpu), IS_VIRTUAL(m->pGpu),
                IS_FW_CLIENT(m->pGpu), gpuIsCCFeatureEnabled(m->pGpu),
                memory->bConstructed, memory->pDevice != NULL,
                rmGpuLockIsOwner(),
                rmDeviceGpuLockIsOwner(m->pGpu->gpuInstance));
        if (!IsTU102(m->pGpu) || IS_VIRTUAL(m->pGpu) ||
            !IS_FW_CLIENT(m->pGpu) || gpuIsCCFeatureEnabled(m->pGpu) ||
            !memory->bConstructed || memory->pDevice == NULL ||
            (!rmGpuLockIsOwner() && !rmDeviceGpuLockIsOwner(m->pGpu->gpuInstance)))
            return NV_ERR_NOT_SUPPORTED;
        /* The later void metadata destructor has no fallible allocation for
         * this no-HW-resource, single-node/single-dup supported shape. */
        status = btreeSearch(memory->Node.keyStart, &node,
                             memory->pDevice->DevMemoryTable);
        if (diag)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_DIAG M02 status=0x%x node=%u dup=%u "
                "next=%u prev=%u\n",
                status, status == NV_OK && node == &memory->Node,
                m->DupCount, memory->dupListItem.pNext == memory,
                memory->dupListItem.pPrev == memory);
        if (status != NV_OK || node != &memory->Node || m->DupCount != 1 ||
            memory->dupListItem.pNext != memory ||
            memory->dupListItem.pPrev != memory)
            return NV_ERR_NOT_SUPPORTED;
    }
    else
    {
        if (diag)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_DIAG M02N cpuonly=%u registered=%u remote=%u\n",
                memdescGetFlag(m, MEMDESC_FLAGS_CPU_ONLY),
                memory->bRegisteredWithGsp, owner->remote);
        if (!memdescGetFlag(m, MEMDESC_FLAGS_CPU_ONLY) ||
            memory->bRegisteredWithGsp || owner->remote != NV_SYSMEM_LOCAL)
            return NV_ERR_NOT_SUPPORTED;
    }
    if (diag)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_DIAG M03 kvaeq=%u kpriveq=%u kva=%u kpriv=%u "
            "registered=%u remote=%u\n",
            memory->KernelVAddr == memdescGetKernelMapping(m),
            memory->KernelMapPriv == memdescGetKernelMappingPriv(m),
            memory->KernelVAddr != NvP64_NULL,
            memory->KernelMapPriv != NvP64_NULL,
            memory->bRegisteredWithGsp, owner->remote);
    if ((memory->KernelVAddr != memdescGetKernelMapping(m)) ||
        (memory->KernelMapPriv != memdescGetKernelMappingPriv(m)))
        return NV_ERR_NOT_SUPPORTED;
    if (memory->bRegisteredWithGsp &&
        owner->remote != NV_SYSMEM_REMOTE_REGISTERED)
        return NV_ERR_INVALID_STATE;
    status = _memDetachSysmemNotifierChecked(memory, NV_FALSE);
    if (diag)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_DIAG M04 phase=notifier status=0x%x\n", status);
    if (status != NV_OK) return status;
    status = memdescFreeSysmemChecked(m, NV_FALSE);
    if (diag)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_DIAG M04 phase=preflight status=0x%x release=%u\n",
            status, release);
    if (status != NV_OK || !release) return status;
    /* API/client/GPU locks exclude new maps during this transition. After
     * a failed cleanup the resource remains linked, but use/copy/map gates
     * reject it and only the real free retry may finish it. */
    owner->retiring = NV_TRUE;
    status = _memRetireRemoteSysmemChecked(owner);
    if (status != NV_OK) return status;
    status = _memDetachSysmemNotifierChecked(memory, NV_TRUE);
    if (status != NV_OK) return status;
    if (memory->KernelVAddr != NvP64_NULL)
    {
        memdescUnmap(m, NV_TRUE, memory->KernelVAddr, memory->KernelMapPriv);
        memory->KernelVAddr = memory->KernelMapPriv = NvP64_NULL;
        memdescSetKernelMapping(m, NvP64_NULL);
        memdescSetKernelMappingPriv(m, NvP64_NULL);
    }
    status = memdescFreeSysmemChecked(m, NV_TRUE);
    owner->lastError = status;
    if (status == NV_OK) owner->released = NV_TRUE;
    return status;
}

#endif

void
memDestruct_IMPL
(
    Memory *pMemory
)
{
    OBJGPU             *pGpu            = pMemory->pGpu;
    NvHandle            hClient         = RES_GET_CLIENT_HANDLE(pMemory);
    NvHandle            hParent         = RES_GET_PARENT_HANDLE(pMemory);
    NvHandle            hMemory         = RES_GET_HANDLE(pMemory);
    NV_STATUS           status          = NV_OK;
#if defined(NV_SUNOS)
    NvU32               guards;
#endif

    //
    // The default destructor is used when memConstructCommon() is called by
    // the subclass but not memDestructCommon().
    //
    if (pMemory->bConstructed && pMemory->pMemDesc != NULL)
    {
        // Remove the system memory reference from the client
        memDestructCommon(pMemory);
#if defined(NV_SUNOS)
        if (dynamicCast(pMemory, OsDescMemory) != NULL &&
            (guards = os_umem_import_guard_count(pMemory->pMemDesc)) != 0)
        {
            if (nv_original_memory_intermediate(guards,
                pMemory->pMemDesc->DupCount,
                pMemory->pMemDesc->RefCount))
            {
                /* Another Memory still owns the copy; retain the guard. */
                memdescDestroy(pMemory->pMemDesc);
                goto memDestructDone;
            }
            status = memReleaseTrackedOsDescGuardsChecked(
                pMemory->pMemDesc, 1);
            if (status != NV_OK)
            {
                if (status == NV_ERR_INVALID_STATE &&
                    nv_original_memory_release_pending(guards,
                        pMemory->pMemDesc->DupCount,
                        pMemory->pMemDesc->RefCount,
                        os_umem_import_all_hardware_complete(
                            pMemory->pMemDesc)))
                {
                    NV_PRINTF(LEVEL_INFO,
                        "tracked OS descriptor pin retained: GPU import incomplete\n");
                }
                else
                {
                    NV_PRINTF(LEVEL_ERROR,
                        "tracked OS descriptor cannot release pin: 0x%x\n",
                        status);
                }
                /* Drop only this Memory's reference; guards quarantine pin. */
                memdescDestroy(pMemory->pMemDesc);
                goto memDestructDone;
            }
        }
#endif
        memdescFree(pMemory->pMemDesc);
        memdescDestroy(pMemory->pMemDesc);
    }

#if defined(NV_SUNOS)
memDestructDone:
#endif

#if defined(NV_SUNOS)
    {
        NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(pMemory);
        if (owner != NULL && owner->released) _memRemoveSysmemOwner(owner);
    }
#endif
    // if the allocation is RPC-ed, free using RPC
    if (pMemory->bRpcAlloc && (IS_VIRTUAL(pGpu) || IS_FW_CLIENT(pGpu)))
    {
        NV_RM_RPC_FREE(pGpu, hClient, hParent, hMemory, status);
        NV_ASSERT((status == NV_OK) || (status == NV_ERR_GPU_IN_FULLCHIP_RESET));
    }
}

NV_STATUS
memCreateMemDesc_IMPL
(
    OBJGPU             *pGpu,
    MEMORY_DESCRIPTOR **ppMemDesc,
    NV_ADDRESS_SPACE    addrSpace,
    NvU64               FBOffset,
    NvU64               length,
    NvU32               attr,
    NvU32               attr2
)
{
    NV_STATUS          status = NV_OK;
    NvU32              CpuCacheAttrib, gpuCacheAttrib;
    MEMORY_DESCRIPTOR *pMemDesc = NULL;

    *ppMemDesc = NULL;

    if (addrSpace == ADDR_SYSMEM)
        NV_ASSERT_OR_RETURN(FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS, attr), NV_ERR_INVALID_ARGUMENT);

    // setup the CpuCacheAttrib as well.. (if the caller doesn't specify anything it will be 0=UNCACHED)
    switch (DRF_VAL(OS32, _ATTR, _COHERENCY, attr))
    {
        case NVOS32_ATTR_COHERENCY_UNCACHED:
            CpuCacheAttrib = NV_MEMORY_UNCACHED;
            break;
        case NVOS32_ATTR_COHERENCY_WRITE_COMBINE:
            CpuCacheAttrib = NV_MEMORY_WRITECOMBINED;
            break;
        case NVOS32_ATTR_COHERENCY_CACHED:
        case NVOS32_ATTR_COHERENCY_WRITE_THROUGH:
        case NVOS32_ATTR_COHERENCY_WRITE_PROTECT:
        case NVOS32_ATTR_COHERENCY_WRITE_BACK:
            CpuCacheAttrib = NV_MEMORY_CACHED;
            break;
        default:
            NV_ASSERT(0);
            CpuCacheAttrib = NV_MEMORY_UNCACHED;
            break;
    }

    gpuCacheAttrib = FLD_TEST_DRF(OS32, _ATTR2, _GPU_CACHEABLE, _YES, attr2) ? NV_MEMORY_CACHED : NV_MEMORY_UNCACHED;

    // Create and fill in a memory descriptor
    status = memdescCreate(&pMemDesc, pGpu, length, 0, NV_TRUE, addrSpace,
        CpuCacheAttrib,
        MEMDESC_FLAGS_ALLOC_PER_SUBDEVICE_FB_BC_ONLY(pGpu, addrSpace));
    if (status == NV_OK)
    {
        if (memdescHasSubDeviceMemDescs(pMemDesc))
        {
            MEMORY_DESCRIPTOR *pMemDescNext = pMemDesc->_pNext;
            while (pMemDescNext)
            {
                memdescDescribe(pMemDescNext, addrSpace, FBOffset, length);
                memdescSetGpuCacheAttrib(pMemDescNext, gpuCacheAttrib);
                pMemDescNext = pMemDescNext->_pNext;
            }
        }
        else
        {
            memdescDescribe(pMemDesc, addrSpace, FBOffset, length);
            memdescSetGpuCacheAttrib(pMemDesc, gpuCacheAttrib);
        }

        *ppMemDesc = pMemDesc;
    }

    return status;
}

NV_STATUS
memCreateKernelMapping_IMPL
(
    Memory  *pMemory,
    NvU32    Protect,
    NvBool   bClear
)
{
    NV_STATUS status;

    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(pMemory, NV_FALSE));

    if (pMemory->KernelVAddr == NvP64_NULL)
    {
        if (memdescGetAddressSpace(pMemory->pMemDesc) != ADDR_SYSMEM)
        {
            return NV_ERR_NOT_SUPPORTED;
        }

        status = memdescMap(pMemory->pMemDesc, 0, pMemory->Length, NV_TRUE,
            Protect, &pMemory->KernelVAddr, &pMemory->KernelMapPriv);

        if (status != NV_OK)
        {
            pMemory->KernelVAddr = NvP64_NULL;
            pMemory->KernelMapPriv = NvP64_NULL;
            return status;
        }

        memdescSetKernelMapping(pMemory->pMemDesc, pMemory->KernelVAddr);
        memdescSetKernelMappingPriv(pMemory->pMemDesc, pMemory->KernelMapPriv);

        if (bClear)
        {
            portMemSet(NvP64_VALUE(pMemory->KernelVAddr), 0, pMemory->Length);
        }
    }

    return NV_OK;
}

RM_ATTR_PAGE_SIZE
dmaNvos32ToPageSizeAttr
(
    NvU32 attr,
    NvU32 attr2
)
{
    switch (DRF_VAL(OS32, _ATTR, _PAGE_SIZE, attr))
    {
        case NVOS32_ATTR_PAGE_SIZE_DEFAULT:
            return RM_ATTR_PAGE_SIZE_DEFAULT;
        case NVOS32_ATTR_PAGE_SIZE_4KB:
            return RM_ATTR_PAGE_SIZE_4KB;
        case NVOS32_ATTR_PAGE_SIZE_BIG:
            return RM_ATTR_PAGE_SIZE_BIG;
        case NVOS32_ATTR_PAGE_SIZE_HUGE:
            switch (DRF_VAL(OS32, _ATTR2, _PAGE_SIZE_HUGE, attr2))
            {
                case NVOS32_ATTR2_PAGE_SIZE_HUGE_DEFAULT:
                case NVOS32_ATTR2_PAGE_SIZE_HUGE_2MB:
                    return RM_ATTR_PAGE_SIZE_HUGE;
                case NVOS32_ATTR2_PAGE_SIZE_HUGE_512MB:
                    return RM_ATTR_PAGE_SIZE_512MB;
                case NVOS32_ATTR2_PAGE_SIZE_HUGE_256GB:
                    return RM_ATTR_PAGE_SIZE_256GB;
            }
            break;
    }

    NV_ASSERT_FAILED("Invalid attr and attr2 page size arguments");
    return RM_ATTR_PAGE_SIZE_DEFAULT;
}

NV_STATUS
memConstructCommon_IMPL
(
    Memory             *pMemory,
    NvU32               categoryClassId,
    NvU32               flags,
    MEMORY_DESCRIPTOR  *pMemDesc,
    NvU32               heapOwner,
    Heap               *pHeap,
    NvU32               attr,
    NvU32               attr2,
    NvU32               Pitch,
    NvU32               type,
    NvU32               tag,
    HWRESOURCE_INFO    *pHwResource
)
{
    OBJGPU            *pGpu           = NULL;
    NV_STATUS          status         = NV_OK;
    NvHandle           hParent        = RES_GET_PARENT_HANDLE(pMemory);
    NvHandle           hMemory        = RES_GET_HANDLE(pMemory);

    if (pMemDesc == NULL)
        return NV_ERR_INVALID_ARGUMENT;

    // initialize the memory description
    pMemory->categoryClassId = categoryClassId;
    pMemory->pMemDesc        = pMemDesc;
    pMemory->Length          = pMemDesc->Size;
    pMemory->RefCount        = 1;
    pMemory->HeapOwner       = heapOwner;
    pMemory->pHeap           = pHeap;
    pMemory->Attr            = attr;
    pMemory->Attr2           = attr2;
    pMemory->Pitch           = Pitch;
    pMemory->Type            = type;
    pMemory->Flags           = flags;
    pMemory->tag             = tag;
    pMemory->isMemDescOwner  = NV_TRUE;
    pMemory->bRpcAlloc       = NV_FALSE;

    // We are finished if this instance is device-less
    if (pMemory->pDevice == NULL)
    {
        goto done;
    }

    if (pMemDesc->pGpu == NULL)
    {
        return NV_ERR_INVALID_STATE;
    }

    // Memory has hw resources associated with it that need to be tracked.
    if ((pHwResource != NULL) &&
        ((pHwResource->hwResId != 0) || (RES_GET_REF(pMemory)->externalClassId == NV01_MEMORY_HW_RESOURCES)))
    {
        pMemory->pHwResource = portMemAllocNonPaged(sizeof(HWRESOURCE_INFO));
        if (pMemory->pHwResource != NULL)
        {
            *pMemory->pHwResource = *pHwResource;       // struct copy
            pMemory->pHwResource->refCount = 1;
        }
        else
        {
            NV_PRINTF(LEVEL_ERROR,
                      "Unable to allocate HWRESOURCE_INFO tracking structure\n");
            status = NV_ERR_NO_MEMORY;
            goto done;
        }
    }

    NV_ASSERT(status == NV_OK);

    //
    // Apply attr and flags to the memory descriptor. Ideally all should
    // be handled before we get here.
    //

    // Check whether encryption should be enabled
    if (flags & NVOS32_ALLOC_FLAGS_TURBO_CIPHER_ENCRYPTED)
    {
         pGpu = pMemDesc->pGpu;
         SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
         memdescSetFlag(memdescGetMemDescFromGpu(pMemDesc, pGpu), MEMDESC_FLAGS_ENCRYPTED, NV_TRUE);
         SLI_LOOP_END
    }

    if (FLD_TEST_DRF(OS32, _ATTR2, _PROTECTION_USER, _READ_ONLY, attr2))
    {
         pGpu = pMemDesc->pGpu;
         SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
         memdescSetFlag(memdescGetMemDescFromGpu(pMemDesc, pGpu), MEMDESC_FLAGS_USER_READ_ONLY, NV_TRUE);
         SLI_LOOP_END
    }

    if (FLD_TEST_DRF(OS32, _ATTR2, _PROTECTION_DEVICE, _READ_ONLY, attr2))
    {
         pGpu = pMemDesc->pGpu;
         SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
         memdescSetFlag(memdescGetMemDescFromGpu(pMemDesc, pGpu), MEMDESC_FLAGS_DEVICE_READ_ONLY, NV_TRUE);
         SLI_LOOP_END
    }

    // setup GpuP2PCacheAttrib
    switch (DRF_VAL(OS32, _ATTR2, _P2P_GPU_CACHEABLE, attr2))
    {
        case NVOS32_ATTR2_P2P_GPU_CACHEABLE_YES:
            pGpu = pMemDesc->pGpu;
            SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
            memdescSetGpuP2PCacheAttrib(memdescGetMemDescFromGpu(pMemDesc, pGpu), NV_MEMORY_CACHED);
            SLI_LOOP_END
            break;
        default:
            NV_ASSERT(0);
            /*FALLSTHRU*/
        case NVOS32_ATTR2_P2P_GPU_CACHEABLE_NO:
        case NVOS32_ATTR2_P2P_GPU_CACHEABLE_DEFAULT:
            pGpu = pMemDesc->pGpu;
            SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
            memdescSetGpuP2PCacheAttrib(memdescGetMemDescFromGpu(pMemDesc, pGpu), NV_MEMORY_UNCACHED);
            SLI_LOOP_END
            break;
    }

    //
    // Page size may be specified at allocation.  This if for fermi family
    // chips and is a nop for previous generations. At this point the hal call
    // to set the page size should never fail as the memory was just allocated.
    //
    if (pMemDesc->pGpu)
    {
        pGpu = pMemDesc->pGpu;
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)

        RM_ATTR_PAGE_SIZE pageSizeAttr = dmaNvos32ToPageSizeAttr(attr, attr2);
        status = memmgrSetMemDescPageSize_HAL(pGpu, GPU_GET_MEMORY_MANAGER(pGpu), memdescGetMemDescFromGpu(pMemDesc, pGpu),
                                              AT_GPU, pageSizeAttr);
        if (status != NV_OK)
        {
            SLI_LOOP_BREAK;
        }
        SLI_LOOP_END

        if (status != NV_OK)
        {
            goto done;
        }
    }

    pMemory->Node.keyStart = RES_GET_HANDLE(pMemory);
    pMemory->Node.keyEnd = RES_GET_HANDLE(pMemory);
    pMemory->Node.Data = pMemory;

#if defined(NV_SUNOS)
    if (!memHasSysmemLifetimeChecked(pMemory))
    {
#endif
    status = btreeInsert(&pMemory->Node, &pMemory->pDevice->DevMemoryTable);
    if (status != NV_OK)
        goto done;

#if defined(NV_SUNOS)
    }
#endif
    // Make GSP-RM aware of the memory descriptor so it can be used there
    if (FLD_TEST_DRF(OS32, _ATTR2, _REGISTER_MEMDESC_TO_PHYS_RM, _TRUE, attr2))
    {
        status = memRegisterWithGsp(pGpu, RES_GET_CLIENT(pMemory), hParent, hMemory);
        if (status != NV_OK)
            goto done;
    }

#if defined(NV_SUNOS)
    if (memHasSysmemLifetimeChecked(pMemory))
    {
    status = btreeInsert(&pMemory->Node, &pMemory->pDevice->DevMemoryTable);
    if (status != NV_OK)
        goto done;

    }
#endif
    // Initialize the circular list item for tracking dup/sharing of pMemDesc
    pMemory->dupListItem.pNext = pMemory->dupListItem.pPrev = pMemory;

done:
    if (status != NV_OK)
    {
        if (pMemory->pHwResource != NULL)
        {
            portMemFree(pMemory->pHwResource);
        }
    }
    else
    {
        pMemory->bConstructed = NV_TRUE;
    }

    return status;
}

NV_STATUS
memRegisterWithGsp_IMPL
(
    OBJGPU *pGpu,
    RsClient *pClient,
    NvHandle hParent,
    NvHandle hMemory
)
{
    NV_STATUS          status     = NV_OK;
    Memory            *pMemory    = NULL;
    RsResourceRef     *pMemoryRef = NULL;
    MEMORY_DESCRIPTOR *pMemDesc   = NULL;
    NvU32              hClass;

    // Nothing to do without GSP
    if (!IS_FW_CLIENT(pGpu))
    {
        return NV_OK;
    }

    NV_CHECK_OK_OR_RETURN(LEVEL_ERROR, clientGetResourceRef(pClient, hMemory, &pMemoryRef));

    pMemory = dynamicCast(pMemoryRef->pResource, Memory);
    NV_CHECK_OR_RETURN(LEVEL_ERROR, pMemory != NULL, NV_ERR_INVALID_OBJECT);

    pMemDesc = pMemory->pMemDesc;

#if defined(NV_SUNOS)
    NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(pMemory);
    if (owner != NULL && owner->retiring) return NV_ERR_STATE_IN_USE;
    if (owner != NULL && !rmapiLockIsWriteOwner()) return NV_ERR_INVALID_LOCK_STATE;
#endif
    // Check: memory already registered
    if (pMemory->bRegisteredWithGsp)
    {
        return NV_OK;
    }

    // Check:  no subdevice memDescs
    NV_CHECK_OR_RETURN(LEVEL_ERROR,
                       !memdescHasSubDeviceMemDescs(pMemDesc),
                       NV_ERR_INVALID_STATE);

    // Check: SYSMEM or FBMEM only
    if (memdescGetAddressSpace(pMemDesc) == ADDR_FBMEM)
        hClass = NV01_MEMORY_LIST_FBMEM;
    else if  (memdescGetAddressSpace(pMemDesc) == ADDR_SYSMEM)
        hClass = NV01_MEMORY_LIST_SYSTEM;
    else
        return NV_ERR_INVALID_STATE;

    NvU32 os02Flags = 0;

    NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
                          RmDeprecatedConvertOs32ToOs02Flags(pMemory->Attr,
                                                             pMemory->Attr2,
                                                             pMemory->Flags,
                                                             &os02Flags));
#if defined(NV_SUNOS)
    if (memdescGetAddressSpace(pMemDesc) == ADDR_SYSMEM)
    {
        if (owner == NULL || owner->retiring || owner->descriptor != pMemDesc ||
            (!rmGpuLockIsOwner() && !rmDeviceGpuLockIsOwner(pGpu->gpuInstance)))
            return NV_ERR_NOT_SUPPORTED;
        if (owner->remote != NV_SYSMEM_LOCAL) return NV_ERR_STATE_IN_USE;
        owner->remote = NV_SYSMEM_REMOTE_UNCERTAIN;
    }
    else
    {
        status = vidmemRegistrationBeginChecked(pMemory);
        if (status != NV_OK)
            return status;
    }
#endif
    NV_RM_RPC_ALLOC_MEMORY(pGpu,
                           pClient->hClient,
                           hParent,
                           hMemory,
                           hClass,
                           os02Flags,
                           pMemDesc,
                           status);

    if (status == NV_OK)
    {
        // Mark memory as registered in GSP
        pMemory->bRegisteredWithGsp = NV_TRUE;
#if defined(NV_SUNOS)
        if (owner != NULL) owner->remote = NV_SYSMEM_REMOTE_REGISTERED;
#endif
    }
#if defined(NV_SUNOS)
    if (memdescGetAddressSpace(pMemDesc) == ADDR_FBMEM)
        vidmemRegistrationCompleteChecked(pMemory, status);
#endif

    return status;
}

static void
_memUnregisterFromGsp
(
    Memory *pMemory,
    RsClient *pClient,
    NvHandle hParent,
    NvHandle hMemory
)
{
    NV_STATUS status = NV_OK;

    // Nothing to do without GSP
    if ((pMemory->pGpu == NULL) ||
        !IS_FW_CLIENT(pMemory->pGpu))
    {
        return;
    }

    // Nothing to do if memory is not registered to GSP
    if (!pMemory->bRegisteredWithGsp)
    {
        return;
    }

    NV_RM_RPC_FREE(pMemory->pGpu,
                   pClient->hClient,
                   hParent,
                   hMemory,
                   status);

    if (status == NV_OK)
    {
        // Mark memory as not registered in GSP
        pMemory->bRegisteredWithGsp = NV_FALSE;
    }
    else
    {
        NV_PRINTF(LEVEL_ERROR,
                  "Failed to unregister hMemory 0x%08x from GSP, status 0x%08x\n",
                  hMemory, status);
    }
}

#if defined(NV_SUNOS)
NV_STATUS
memValidateLocalFbWrapperChildChecked
(
    Memory *memory,
    Memory *successor
)
{
    MEMORY_DESCRIPTOR *m = memory != NULL ? memory->pMemDesc : NULL;
    RsResourceRef *successorRef = successor != NULL ? RES_GET_REF(successor) : NULL;
    RsResourceRef **ppContextRef;
    RsResourceRef *contextRef;
    RsResourceRef **ppMemoryRef;
    ContextDma *contextDma;
    RsIndexIter contextIt;
    RsIndexIter memoryIt;

    if (memory == NULL || successor == NULL || successor == memory ||
        m == NULL || successor->pMemDesc != m || successorRef == NULL ||
        successorRef->pClient == NULL || successorRef->pResource == NULL ||
        successorRef->pParentRef == NULL || successorRef->bInvalidated ||
        successorRef->internalClassId != classId(VideoMemory) ||
        mapFind(&successorRef->pClient->resourceMap,
                successorRef->hResource) != successorRef ||
        multimapCountItems(&successorRef->depRefMap) != 1)
        return NV_ERR_NOT_SUPPORTED;

    contextIt = indexRefIter(&successorRef->depRefMap, classId(ContextDma));
    ppContextRef = indexRefIterNext(&contextIt) ? contextIt.pValue : NULL;
    if (ppContextRef == NULL || (contextRef = *ppContextRef) == NULL ||
        contextRef->pClient != successorRef->pClient ||
        contextRef->pResource == NULL || contextRef->pParentRef == NULL ||
        contextRef->pParentRef != successorRef->pParentRef ||
        contextRef->bInvalidated ||
        contextRef->internalClassId != classId(ContextDma) ||
        mapFind(&contextRef->pClient->resourceMap,
                contextRef->hResource) != contextRef ||
        indexRefIterNext(&contextIt) ||
        multimapCountItems(&contextRef->depBackRefMap) != 1)
        return NV_ERR_NOT_SUPPORTED;

    memoryIt = indexRefIter(&contextRef->depBackRefMap,
                            classId(VideoMemory));
    ppMemoryRef = indexRefIterNext(&memoryIt) ? memoryIt.pValue : NULL;
    contextDma = dynamicCast(contextRef->pResource, ContextDma);
    if (ppMemoryRef == NULL || *ppMemoryRef != successorRef ||
        indexRefIterNext(&memoryIt) ||
        contextDma == NULL || contextDma->pMemory != successor ||
        RES_GET_REF(contextDma) != contextRef ||
        contextDma->pGpu != memory->pGpu ||
        contextDma->pDevice != memory->pDevice ||
        contextRef->pParentRef != RES_GET_REF(contextDma->pDevice) ||
        contextDma->pMemDesc == NULL ||
        contextDma->pMemDesc->_pParentDescriptor != m ||
        contextDma->pMemDesc->pGpu != m->pGpu)
        return NV_ERR_NOT_SUPPORTED;

    return NV_OK;
}

NV_STATUS
memValidateLocalFbWrapperRollbackChecked
(
    Memory *memory,
    Memory *successor
)
{
    MEMORY_DESCRIPTOR *m = memory != NULL ? memory->pMemDesc : NULL;
    RsResourceRef *ref = memory != NULL ? RES_GET_REF(memory) : NULL;
    RsResourceRef *successorRef = successor != NULL ? RES_GET_REF(successor) : NULL;
    RsResourceRef *refs[2] = { ref, successorRef };
    NvU32 i;

    if (memory == NULL || successor == NULL || successor == memory ||
        m == NULL || successor->pMemDesc != m || m->DupCount != 2 ||
        m->RefCount != 2 || m->childDescriptorCnt != 0 ||
        memory->isMemDescOwner || !successor->isMemDescOwner ||
        ref == NULL || successorRef == NULL || ref->pClient == NULL ||
        successorRef->pClient != ref->pClient)
        return NV_ERR_NOT_SUPPORTED;

    for (i = 0; i < NV_ARRAY_ELEMENTS(refs); ++i)
    {
        RsResourceRef *candidate = refs[i];

        if (candidate->pResource == NULL || candidate->bInvalidated ||
            candidate->internalClassId != classId(VideoMemory) ||
            mapFind(&candidate->pClient->resourceMap,
                    candidate->hResource) != candidate ||
            listCount(&candidate->cpuMappings) != 0 ||
            listCount(&candidate->backRefs) != 0 ||
            multimapCountItems(&candidate->childRefMap) != 0 ||
            multimapCountItems(&candidate->depRefMap) != 0 ||
            multimapCountItems(&candidate->depBackRefMap) != 0 ||
            listCount(&candidate->interBackRefsMappable) != 0 ||
            listCount(&candidate->interBackRefsContext) != 0 ||
            mapCount(&candidate->interMappingContextMap) != 0)
            return NV_ERR_NOT_SUPPORTED;
    }

    return NV_OK;
}

NV_STATUS
memDetachLocalFbWrapperChecked
(
    Memory *memory,
    NvBool  release
)
{
    VideoMemory *video = memory != NULL ? dynamicCast(memory, VideoMemory) : NULL;
    MEMORY_DESCRIPTOR *m = memory != NULL ? memory->pMemDesc : NULL;
    PMA_ALLOC_INFO *pma = m != NULL ? m->pPmaAllocInfo : NULL;
    Memory *successor = memory != NULL ? memory->dupListItem.pNext : NULL;
    RsResourceRef *oldRef = memory != NULL ? RES_GET_REF(memory) : NULL;
    RsResourceRef *successorRef = successor != NULL ? RES_GET_REF(successor) : NULL;
    NvBool ownerTransfer = memory != NULL && memory->isMemDescOwner;
    RsResourceRef *ownerRef = ownerTransfer ? oldRef : successorRef;
    NvBool contextDmaShape = m != NULL && pma != NULL &&
        m->DupCount == 2 && m->RefCount == 3 &&
        m->childDescriptorCnt == 1 && pma->refCount == 2;
    NvBool rollbackShape = m != NULL && pma != NULL &&
        m->DupCount == 2 && m->RefCount == 2 &&
        m->childDescriptorCnt == 0 && pma->refCount == 2 &&
        memory != NULL && !memory->isMemDescOwner;
    NvU64 reject = 0;

#define OWNER_TRANSFER_REJECT(_bit, _condition) \
    do { if (_condition) reject |= NVBIT64(_bit); } while (0)
    OWNER_TRANSFER_REJECT(0, video == NULL || !rmapiLockIsWriteOwner());
    OWNER_TRANSFER_REJECT(1, memory == NULL || memory->pGpu == NULL ||
        memory->pDevice == NULL ||
        (!rmGpuLockIsOwner() && memory != NULL && memory->pGpu != NULL &&
         !rmDeviceGpuLockIsOwner(memory->pGpu->gpuInstance)));
    OWNER_TRANSFER_REJECT(2, memory == NULL || m == NULL || pma == NULL ||
        (!contextDmaShape && !rollbackShape) ||
        osIsRaisedIRQL() || memdescGetDestroyCallbackList(m) != NULL);
    OWNER_TRANSFER_REJECT(3, successor == NULL || successor == memory ||
        (successor != NULL &&
         successor->isMemDescOwner == ownerTransfer) ||
        (successor != NULL && successor->pMemDesc != m));
    OWNER_TRANSFER_REJECT(4, oldRef == NULL || oldRef->pClient == NULL ||
        oldRef->pParentRef == NULL ||
        oldRef->pResource != staticCast(memory, RsResource) ||
        successorRef == NULL ||
        (successorRef != NULL && successorRef->pClient == NULL) ||
        (successorRef != NULL && successorRef->pParentRef == NULL) ||
        (successorRef != NULL &&
         successorRef->pResource != staticCast(successor, RsResource)));
    OWNER_TRANSFER_REJECT(5, pma == NULL || ownerRef == NULL ||
        ownerRef->pClient == NULL || ownerRef->pParentRef == NULL ||
        pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL ||
        pma->sunosFbOwnerClient != ownerRef->pClient->hClient ||
        pma->sunosFbOwnerParent != ownerRef->pParentRef->hResource ||
        pma->sunosFbOwnerMemory != ownerRef->hResource);
    OWNER_TRANSFER_REJECT(6, oldRef == NULL || successor == NULL ||
        successorRef == NULL ||
        successorRef->pClient == NULL || successorRef->pParentRef == NULL ||
        (oldRef != NULL && successorRef->pClient != oldRef->pClient) ||
        successorRef->externalClassId != NV01_MEMORY_LOCAL_USER ||
        successorRef->internalClassId != classId(VideoMemory) ||
        successor->categoryClassId != NV01_MEMORY_LOCAL_USER ||
        successor->pGpu != memory->pGpu || successor->pDevice == NULL ||
        successor->pSubDevice != NULL ||
        successorRef->pParentRef != RES_GET_REF(successor->pDevice) ||
        GPU_RES_GET_GPU(successor->pDevice) != memory->pGpu);
    OWNER_TRANSFER_REJECT(7, successor == NULL ||
        successor->bRegisteredWithGsp || successor->bRpcAlloc ||
        staticCast(successor, RmResource)->bRpcFree);
    OWNER_TRANSFER_REJECT(8, memory == NULL || successor == NULL ||
        memory->RefCount != (ownerTransfer ? 1U : 0U) ||
        successor->RefCount != (ownerTransfer ? 0U : 1U));
    OWNER_TRANSFER_REJECT(9, memory == NULL || memory->pGpu == NULL ||
        !IsTU102(memory->pGpu) || IS_VIRTUAL(memory->pGpu) ||
        !IS_GSP_CLIENT(memory->pGpu));
    OWNER_TRANSFER_REJECT(10, memory != NULL && memory->pHwResource != NULL &&
        (successor == NULL ||
         successor->pHwResource != memory->pHwResource ||
         memory->pHwResource->refCount != 2));
    OWNER_TRANSFER_REJECT(11, memory != NULL &&
        memory->pHwResource == NULL && successor != NULL &&
        successor->pHwResource != NULL);
    OWNER_TRANSFER_REJECT(12, contextDmaShape ?
        memValidateLocalFbWrapperChildChecked(memory, successor) != NV_OK :
        memValidateLocalFbWrapperRollbackChecked(memory, successor) != NV_OK);
#undef OWNER_TRANSFER_REJECT

    if (reject != 0)
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_VIDMEM_DUP V15 transfer-reject mask=0x%llx\n", reject);
        return NV_ERR_NOT_SUPPORTED;
    }

    /* Keep notifier exclusion, the sole fallible unlink, and notifier removal
     * in one phase. All shared-reference and owner changes occur afterward. */
    portSyncSpinlockAcquire(memory->pGpu->pSubdeviceBackReferencesLock);
    {
        NvU32 i;
        NV_STATUS status;

        for (i = 0; i < memory->pGpu->numSubdeviceBackReferences; ++i)
        {
            Subdevice *sub = memory->pGpu->pSubdeviceBackReferences[i];
            if (sub != NULL && sub->pNotifierMemory == memory &&
                portAtomicOrU32(&sub->notificationRefCount, 0) != 0)
            {
                portSyncSpinlockRelease(
                    memory->pGpu->pSubdeviceBackReferencesLock);
                return NV_ERR_STATE_IN_USE;
            }
        }
        if (!release)
        {
            portSyncSpinlockRelease(
                memory->pGpu->pSubdeviceBackReferencesLock);
            return NV_OK;
        }

        status = btreeUnlink(&memory->Node,
                             &memory->pDevice->DevMemoryTable);
        if (status != NV_OK)
        {
            portSyncSpinlockRelease(
                memory->pGpu->pSubdeviceBackReferencesLock);
            return status;
        }
        for (i = 0; i < memory->pGpu->numSubdeviceBackReferences; ++i)
        {
            Subdevice *sub = memory->pGpu->pSubdeviceBackReferences[i];
            if (sub != NULL && sub->pNotifierMemory == memory)
            {
                sub->hNotifierMemory = NV01_NULL_OBJECT;
                sub->pNotifierMemory = NULL;
            }
        }
    }
    portSyncSpinlockRelease(memory->pGpu->pSubdeviceBackReferencesLock);

    if (memory->pHwResource != NULL)
    {
        memory->pHwResource->refCount--;
        memory->pHwResource = NULL;
    }
    if (memory->isMemDescOwner)
    {
        successor->RefCount = memory->RefCount;
        memory->RefCount = 0;
        memory->isMemDescOwner = NV_FALSE;
        successor->isMemDescOwner = NV_TRUE;
        pma->sunosFbOwnerClient = successorRef->pClient->hClient;
        pma->sunosFbOwnerParent = successorRef->pParentRef->hResource;
        pma->sunosFbOwnerMemory = successorRef->hResource;
    }
    m->DupCount--;
    memory->dupListItem.pPrev->dupListItem.pNext =
        memory->dupListItem.pNext;
    memory->dupListItem.pNext->dupListItem.pPrev =
        memory->dupListItem.pPrev;
    memory->dupListItem.pNext = memory->dupListItem.pPrev = NULL;
    memory->bConstructed = NV_FALSE;

    NV_PRINTF(LEVEL_ERROR,
        "RTX615_VIDMEM_DUP V15 wrapper-release owner=%u "
        "old=0x%x/0x%x/0x%x new=0x%x/0x%x/0x%x remaining=%u "
        "ref=%u child=%u pmaref=%u\n",
        ownerTransfer,
        oldRef->pClient->hClient, oldRef->pParentRef->hResource,
        oldRef->hResource, successorRef->pClient->hClient,
        successorRef->pParentRef->hResource, successorRef->hResource,
        m->DupCount, m->RefCount, m->childDescriptorCnt, pma->refCount);
    return NV_OK;
}

NV_STATUS
memDestructCommonWithDeviceChecked
(
    Memory *pMemory
)
{
    NvHandle               hMemory = RES_GET_HANDLE(pMemory);
    OBJGPU                *pGpu = pMemory->pGpu;
    Device                *pDevice = pMemory->pDevice;
    RsResourceRef         *pDeviceRef = RES_GET_REF(pDevice);
    NvHandle               hDevice = RES_GET_HANDLE(pDevice);
    Subdevice             *pSubDeviceInfo;
    DispCommon            *pDispCommon;
    RsClient              *pRsClient = RES_GET_CLIENT(pMemory);
    NV_STATUS              status = NV_OK;
    RS_ITERATOR            subDevIt;
    FB_ALLOC_INFO         *pFbAllocInfo       = NULL;
    FB_ALLOC_PAGE_FORMAT  *pFbAllocPageFormat = NULL;

    gpuSetThreadBcState(pGpu, pMemory->bBcResource);

    subDevIt = clientRefIter(pRsClient, pDeviceRef, classId(Subdevice), RS_ITERATE_CHILDREN, NV_TRUE);
    while (clientRefIterNext(pRsClient, &subDevIt))
    {
         pSubDeviceInfo = dynamicCast(subDevIt.pResourceRef->pResource, Subdevice);

         if (hMemory == pSubDeviceInfo->hNotifierMemory)
         {
             pSubDeviceInfo->hNotifierMemory = NV01_NULL_OBJECT;
             pSubDeviceInfo->pNotifierMemory = NULL;
         }
    }

    dispcmnGetByDevice(pRsClient, hDevice, &pDispCommon);

    //
    // Release any FB HW resources
    //
    if (pMemory->pHwResource && --pMemory->pHwResource->refCount == 0)
    {
        if (!pGpu->getProperty(pGpu, PDB_PROP_GPU_TEGRA_SOC_NVDISPLAY))
        {
            MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);

            pFbAllocInfo = portMemAllocNonPaged(sizeof(FB_ALLOC_INFO));
            if (pFbAllocInfo == NULL)
            {
                NV_ASSERT(0);
                status = NV_ERR_NO_MEMORY;
                goto done;
            }

            pFbAllocPageFormat = portMemAllocNonPaged(sizeof(FB_ALLOC_PAGE_FORMAT));
            if (pFbAllocPageFormat == NULL) {
                NV_ASSERT(0);
                status = NV_ERR_NO_MEMORY;
                goto done;
            }

            portMemSet(pFbAllocInfo, 0, sizeof(FB_ALLOC_INFO));
            portMemSet(pFbAllocPageFormat, 0, sizeof(FB_ALLOC_PAGE_FORMAT));
            pFbAllocInfo->pageFormat = pFbAllocPageFormat;

            pFbAllocInfo->pageFormat->type = pMemory->Type;
            pFbAllocInfo->pageFormat->attr = pMemory->Attr;
            pFbAllocInfo->pageFormat->attr2 = pMemory->Attr2;
            pFbAllocInfo->hwResId = memdescGetHwResId(pMemory->pMemDesc);
            pFbAllocInfo->size = pMemory->Length;
            pFbAllocInfo->format = memdescGetPteKind(pMemory->pMemDesc);
            pFbAllocInfo->hClient = pRsClient->hClient;
            pFbAllocInfo->hDevice = hDevice;

            //
            // Note that while freeing duped memory under a device, the
            // device may not be the memory owning device. Hence, always use
            // memory owning device (pMemDesc->pGpu) to free HW resources.
            //
            if (pMemory->pHwResource->isVgpuHostAllocated)
            {
                //
                // vGPU:
                //
                // Since vGPU does all real hardware management in the
                // host, if we are in guest OS (where IS_VIRTUAL(pGpu) is true),
                // do an RPC to the host to do the hardware update.
                //
                NV_RM_RPC_MANAGE_HW_RESOURCE_FREE(pMemory->pMemDesc->pGpu,
                        RES_GET_CLIENT_HANDLE(pMemory),
                        RES_GET_HANDLE(pDevice),
                        RES_GET_HANDLE(pMemory),
                        NVOS32_DELETE_RESOURCES_ALL,
                        status);
            }
            else
            {
                status = memmgrFreeHwResources(pMemory->pMemDesc->pGpu, pMemoryManager, pFbAllocInfo);
            }
            NV_ASSERT(status == NV_OK);
        }

        portMemFree(pMemory->pHwResource);
        pMemory->pHwResource = NULL;
    }

    NV_ASSERT_OK_OR_GOTO(status, btreeUnlink(&pMemory->Node, &pDevice->DevMemoryTable), done);

    pMemory->pMemDesc->DupCount--;

    // Choose the new owner
    if (pMemory->isMemDescOwner)
    {
        (pMemory->dupListItem.pNext)->isMemDescOwner = NV_TRUE;
    }
    // Remove from circular list tracking dup/sharing of pMemDesc
    pMemory->dupListItem.pPrev->dupListItem.pNext = pMemory->dupListItem.pNext;
    pMemory->dupListItem.pNext->dupListItem.pPrev = pMemory->dupListItem.pPrev;
    pMemory->dupListItem.pNext = pMemory->dupListItem.pPrev = NULL;

    pMemory->bConstructed = NV_FALSE;

done:
    portMemFree(pFbAllocPageFormat);
    portMemFree(pFbAllocInfo);

    // The unmap call(s) above may have changed the broadcast state so restore it here
    gpuSetThreadBcState(pGpu, pMemory->bBcResource);
    return status;
}

static void _memDestructCommonWithDevice(Memory *memory)
{
    NV_STATUS status = memDestructCommonWithDeviceChecked(memory);
    NV_ASSERT(status == NV_OK);
}
#else
static void
_memDestructCommonWithDevice
(
    Memory *pMemory
)
{
    NvHandle               hMemory = RES_GET_HANDLE(pMemory);
    OBJGPU                *pGpu = pMemory->pGpu;
    Device                *pDevice = pMemory->pDevice;
    RsResourceRef         *pDeviceRef = RES_GET_REF(pDevice);
    NvHandle               hDevice = RES_GET_HANDLE(pDevice);
    Subdevice             *pSubDeviceInfo;
    DispCommon            *pDispCommon;
    RsClient              *pRsClient = RES_GET_CLIENT(pMemory);
    NV_STATUS              status = NV_OK;
    RS_ITERATOR            subDevIt;
    FB_ALLOC_INFO         *pFbAllocInfo       = NULL;
    FB_ALLOC_PAGE_FORMAT  *pFbAllocPageFormat = NULL;

    gpuSetThreadBcState(pGpu, pMemory->bBcResource);

    subDevIt = clientRefIter(pRsClient, pDeviceRef, classId(Subdevice), RS_ITERATE_CHILDREN, NV_TRUE);
    while (clientRefIterNext(pRsClient, &subDevIt))
    {
         pSubDeviceInfo = dynamicCast(subDevIt.pResourceRef->pResource, Subdevice);

         if (hMemory == pSubDeviceInfo->hNotifierMemory)
         {
             pSubDeviceInfo->hNotifierMemory = NV01_NULL_OBJECT;
             pSubDeviceInfo->pNotifierMemory = NULL;
         }
    }

    dispcmnGetByDevice(pRsClient, hDevice, &pDispCommon);

    //
    // Release any FB HW resources
    //
    if (pMemory->pHwResource && --pMemory->pHwResource->refCount == 0)
    {
        if (!pGpu->getProperty(pGpu, PDB_PROP_GPU_TEGRA_SOC_NVDISPLAY))
        {
            MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);

            pFbAllocInfo = portMemAllocNonPaged(sizeof(FB_ALLOC_INFO));
            if (pFbAllocInfo == NULL)
            {
                NV_ASSERT(0);
                status = NV_ERR_NO_MEMORY;
                goto done;
            }

            pFbAllocPageFormat = portMemAllocNonPaged(sizeof(FB_ALLOC_PAGE_FORMAT));
            if (pFbAllocPageFormat == NULL) {
                NV_ASSERT(0);
                status = NV_ERR_NO_MEMORY;
                goto done;
            }

            portMemSet(pFbAllocInfo, 0, sizeof(FB_ALLOC_INFO));
            portMemSet(pFbAllocPageFormat, 0, sizeof(FB_ALLOC_PAGE_FORMAT));
            pFbAllocInfo->pageFormat = pFbAllocPageFormat;

            pFbAllocInfo->pageFormat->type = pMemory->Type;
            pFbAllocInfo->pageFormat->attr = pMemory->Attr;
            pFbAllocInfo->pageFormat->attr2 = pMemory->Attr2;
            pFbAllocInfo->hwResId = memdescGetHwResId(pMemory->pMemDesc);
            pFbAllocInfo->size = pMemory->Length;
            pFbAllocInfo->format = memdescGetPteKind(pMemory->pMemDesc);
            pFbAllocInfo->hClient = pRsClient->hClient;
            pFbAllocInfo->hDevice = hDevice;

            //
            // Note that while freeing duped memory under a device, the
            // device may not be the memory owning device. Hence, always use
            // memory owning device (pMemDesc->pGpu) to free HW resources.
            //
            if (pMemory->pHwResource->isVgpuHostAllocated)
            {
                //
                // vGPU:
                //
                // Since vGPU does all real hardware management in the
                // host, if we are in guest OS (where IS_VIRTUAL(pGpu) is true),
                // do an RPC to the host to do the hardware update.
                //
                NV_RM_RPC_MANAGE_HW_RESOURCE_FREE(pMemory->pMemDesc->pGpu,
                        RES_GET_CLIENT_HANDLE(pMemory),
                        RES_GET_HANDLE(pDevice),
                        RES_GET_HANDLE(pMemory),
                        NVOS32_DELETE_RESOURCES_ALL,
                        status);
            }
            else
            {
                status = memmgrFreeHwResources(pMemory->pMemDesc->pGpu, pMemoryManager, pFbAllocInfo);
            }
            NV_ASSERT(status == NV_OK);
        }

        portMemFree(pMemory->pHwResource);
        pMemory->pHwResource = NULL;
    }

    NV_ASSERT_OK_OR_GOTO(status, btreeUnlink(&pMemory->Node, &pDevice->DevMemoryTable), done);

    pMemory->pMemDesc->DupCount--;

    // Choose the new owner
    if (pMemory->isMemDescOwner)
    {
        (pMemory->dupListItem.pNext)->isMemDescOwner = NV_TRUE;
    }
    // Remove from circular list tracking dup/sharing of pMemDesc
    pMemory->dupListItem.pPrev->dupListItem.pNext = pMemory->dupListItem.pNext;
    pMemory->dupListItem.pNext->dupListItem.pPrev = pMemory->dupListItem.pPrev;
    pMemory->dupListItem.pNext = pMemory->dupListItem.pPrev = NULL;

    pMemory->bConstructed = NV_FALSE;

done:
    portMemFree(pFbAllocPageFormat);
    portMemFree(pFbAllocInfo);

    // The unmap call(s) above may have changed the broadcast state so restore it here
    gpuSetThreadBcState(pGpu, pMemory->bBcResource);
}
#endif

void
memDestructCommon_IMPL
(
    Memory *pMemory
)
{
    RsResourceRef      *pResourceRef    = RES_GET_REF(pMemory);
    RsResourceRef      *pParentRef      = pResourceRef->pParentRef;
    RsClient           *pClient         = RES_GET_CLIENT(pMemory);
    NvHandle            hParent         = pParentRef->hResource;
    NvHandle            hMemory         = RES_GET_HANDLE(pMemory);

    if (!pMemory->bConstructed)
        return;

    _memUnregisterFromGsp(pMemory, pClient, hParent, hMemory);

    // Do device specific teardown if we have a device
    if (pMemory->pDevice != NULL)
    {
        _memDestructCommonWithDevice(pMemory);
    }
    else
    {
        pMemory->bConstructed = NV_FALSE;
    }

    if (pMemory->KernelVAddr != NvP64_NULL)
    {
        memdescUnmap(pMemory->pMemDesc, NV_TRUE,
                     pMemory->KernelVAddr, pMemory->KernelMapPriv);
        pMemory->KernelVAddr = NvP64_NULL;
        pMemory->KernelMapPriv = NvP64_NULL;
    }
}

NV_STATUS
memGetByHandleAndDevice_IMPL
(
    RsClient   *pClient,
    NvHandle    hMemory,
    NvHandle    hDevice,
    Memory    **ppMemory
)
{
    NV_STATUS status;

    status = memGetByHandle(pClient, hMemory, ppMemory);
    if (status != NV_OK)
        return status;

    if (hDevice != RES_GET_HANDLE((*ppMemory)->pDevice))
    {
        *ppMemory = NULL;
        return NV_ERR_OBJECT_NOT_FOUND;
    }

    return NV_OK;
}

NV_STATUS
memGetByHandle_IMPL
(
    RsClient  *pClient,
    NvHandle   hMemory,
    Memory   **ppMemory
)
{
    RsResourceRef  *pResourceRef;
    NV_STATUS       status;

    *ppMemory = NULL;

    status = clientGetResourceRef(pClient, hMemory, &pResourceRef);
    if (status != NV_OK)
        return status;

    *ppMemory = dynamicCast(pResourceRef->pResource, Memory);

    if (*ppMemory == NULL)
        return NV_ERR_INVALID_OBJECT_HANDLE;

    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(*ppMemory, NV_FALSE));

    return NV_OK;
}

NV_STATUS
memGetByHandleAndGroupedGpu_IMPL
(
    RsClient  *pClient,
    NvHandle   hMemory,
    OBJGPU    *pGpu,
    Memory   **ppMemory
)
{
    Memory      *pMemory;
    NV_STATUS    status;
    Device      *pDevice;

    status = memGetByHandle(pClient, hMemory, &pMemory);
    if (status != NV_OK)
        return status;

    pDevice = pMemory->pDevice;

    if ((pDevice == NULL) ||
        (gpumgrGetParentGPU(pGpu) != GPU_RES_GET_GPU(pDevice)))
    {
        *ppMemory = NULL;
        return NV_ERR_OBJECT_NOT_FOUND;
    }

    *ppMemory = pMemory;
    return NV_OK;
}

NV_STATUS
memIsReady_IMPL
(
    Memory *pMemory,
    NvBool  bCopyConstructorContext
)
{
#if defined(NV_SUNOS)
    NV_STATUS status = memCheckSysmemUseChecked(RES_GET_REF(pMemory));
    if (status != NV_OK) return status;
#endif
    if (pMemory->pMemDesc == NULL)
        return NV_ERR_INVALID_OBJECT;

    return NV_OK;
}

NV_STATUS
memControl_IMPL
(
    Memory                         *pMemory,
    CALL_CONTEXT                   *pCallContext,
    RS_RES_CONTROL_PARAMS_INTERNAL *pParams
)
{
    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(pMemory, NV_FALSE));

    return resControl_IMPL(staticCast(pMemory, RsResource), pCallContext, pParams);
}

NV_STATUS
memCopyConstruct_IMPL
(
    Memory *pMemory,
    CALL_CONTEXT *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL *pParams
)
{
    RsClient          *pDstClient = pCallContext->pClient;
    RsClient          *pSrcClient = pParams->pSrcClient;
    RsResourceRef     *pDstRef = pCallContext->pResourceRef;
    RsResourceRef     *pSrcRef = pParams->pSrcRef;
    Memory            *pMemorySrc = dynamicCast(pSrcRef->pResource, Memory);
    Memory            *pMemoryDst = pMemory;
    OBJGPU            *pSrcGpu  = NULL;
    OBJGPU            *pDstGpu  = NULL;
    NV_STATUS          status = NV_OK;
    NvBool             bReleaseGpuLock = NV_FALSE;
    Device            *pSrcDevice = NULL;
    Device            *pDstDevice = NULL;
    Subdevice         *pSrcSubDevice = NULL;
    Subdevice         *pDstSubDevice = NULL;
    RsResourceRef     *pSrcParentRef = pSrcRef->pParentRef;
    RsResourceRef     *pDstParentRef = pDstRef->pParentRef;
#if defined(NV_SUNOS)
    NV_SYSMEM_LIFETIME *checkedOwner = NULL;
#endif

    NV_ASSERT_OR_RETURN(pSrcParentRef != NULL, NV_ERR_INVALID_OBJECT_PARENT);
    NV_ASSERT_OR_RETURN(pDstParentRef != NULL, NV_ERR_INVALID_OBJECT_PARENT);
    NV_ASSERT_OR_RETURN(pMemorySrc != NULL, NV_ERR_INVALID_OBJECT_HANDLE);

#if defined(NV_SUNOS)
    checkedOwner = _memSysmemBackingOwner(pMemorySrc);
    if (checkedOwner != NULL)
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_EGL_DUPLIFE D00 copy-admit src_client=0x%x src=0x%x "
            "dst_client=0x%x dst=0x%x ref=%u dup=%u alloc=%u\n",
            pSrcClient->hClient, pSrcRef->hResource,
            pDstClient->hClient, pDstRef->hResource,
            pMemorySrc->pMemDesc->RefCount,
            pMemorySrc->pMemDesc->DupCount,
            pMemorySrc->pMemDesc->Allocated);
        status = _memValidateSysmemDupGroupChecked(checkedOwner);
        if (status != NV_OK)
            return status;
    }
#endif

    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(pMemorySrc, NV_TRUE));

#if defined(NV_SUNOS)
    /* Generic Memory wrappers can share the same pinned OS descriptor. */
    if (!os_umem_copy_allowed(pMemorySrc->pMemDesc))
        return NV_ERR_NOT_SUPPORTED;
#endif

    //
    // Must return early when parent is Client.
    // This copy constructor is very device-specific so it is up
    // to the device-less Memory subclasses to define their own dup behavior.
    //
    if (RES_GET_CLIENT_HANDLE(pMemoryDst) == RES_GET_PARENT_HANDLE(pMemoryDst))
    {
        NV_CHECK_OR_RETURN(LEVEL_ERROR,
                RES_GET_CLIENT_HANDLE(pMemorySrc) == RES_GET_PARENT_HANDLE(pMemorySrc),
                NV_ERR_INVALID_OBJECT_PARENT);
        return NV_OK;
    }

    pSrcGpu  = pMemorySrc->pGpu;
    pDstGpu  = pMemoryDst->pGpu;
    pSrcDevice = pMemorySrc->pDevice;
    pDstDevice = pMemoryDst->pDevice;
    pSrcSubDevice = pMemorySrc->pSubDevice;
    pDstSubDevice = pMemoryDst->pSubDevice;

    // Only children of device are supported
    NV_ASSERT_OR_RETURN(pSrcDevice != NULL, NV_ERR_INVALID_OBJECT_PARENT);
    NV_ASSERT_OR_RETURN(pDstDevice != NULL, NV_ERR_INVALID_OBJECT_PARENT);

    if (!!pSrcSubDevice != !!pDstSubDevice)
    {
        NV_PRINTF(LEVEL_INFO, "Parent type mismatch between Src and Dst objects"
                               "Both should be either device or subDevice\n");
        return NV_ERR_INVALID_OBJECT_PARENT;
    }

    // RS-TODO: This should use pMemorySrc->bBcResource when adding full support for subdevice duping
    gpuSetThreadBcState(pSrcGpu, NV_TRUE);

    if (!rmGpuLockIsOwner() &&
        !(rmDeviceGpuLockIsOwner(pSrcGpu->gpuInstance) &&
          rmDeviceGpuLockIsOwner(pDstGpu->gpuInstance)))
    {
        // LOCK: acquire GPUs lock
        if ((status = rmGpuLocksAcquire(GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_MEM)) != NV_OK)
        {
            NV_PRINTF(LEVEL_ERROR,
                      "Failed to acquire GPU locks, error 0x%x\n", status);
            return status;
        }

        bReleaseGpuLock = NV_TRUE;
    }

    NV_CHECK_OK_OR_GOTO(status, LEVEL_ERROR,
                        memCheckCopyPermissions(pMemorySrc, pDstGpu, pDstDevice), done);

    /* Complete every fallible descriptor preparation before publishing the
     * destination btree node or sharing descriptor/list ownership. */
    {
        OBJGPU *pGpu = pDstGpu; // Need pGpu for SLI loop

        gpuSetThreadBcState(pDstGpu, NV_TRUE);
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY)
        if (memdescGetPageSize(memdescGetMemDescFromGpu(pMemorySrc->pMemDesc, pGpu), AT_GPU) == 0)
        {
            status = memmgrSetMemDescPageSize_HAL(pGpu, GPU_GET_MEMORY_MANAGER(pGpu),
                                                  memdescGetMemDescFromGpu(pMemorySrc->pMemDesc, pGpu),
                                                  AT_GPU, RM_ATTR_PAGE_SIZE_DEFAULT);
            NV_ASSERT(status == NV_OK);
        }
        SLI_LOOP_END
    }
    if (status != NV_OK)
        goto done;

    pMemoryDst->Node.keyStart = RES_GET_HANDLE(pMemoryDst);
    pMemoryDst->Node.keyEnd = RES_GET_HANDLE(pMemoryDst);
    pMemoryDst->Node.Data = pMemoryDst;
    status = btreeInsert(&pMemoryDst->Node, &pDstDevice->DevMemoryTable);
    if (status != NV_OK)
        goto done;

    // Publish Memory only after the final fallible operation.
    pMemoryDst->categoryClassId = pMemorySrc->categoryClassId;
    pMemoryDst->Length          = pMemorySrc->Length;
    pMemoryDst->HeapOwner       = pMemorySrc->HeapOwner;
    pMemoryDst->pHeap           = pMemorySrc->pHeap;
    pMemoryDst->pMemDesc        = pMemorySrc->pMemDesc;
    pMemoryDst->KernelVAddr     = NvP64_NULL;
    pMemoryDst->KernelMapPriv   = NvP64_NULL;
    pMemoryDst->Attr            = pMemorySrc->Attr;
    pMemoryDst->Attr2           = pMemorySrc->Attr2;
    pMemoryDst->Pitch           = pMemorySrc->Pitch;
    pMemoryDst->Type            = pMemorySrc->Type;
    pMemoryDst->Flags           = pMemorySrc->Flags;
    pMemoryDst->tag             = pMemorySrc->tag;
    pMemoryDst->pHwResource     = pMemorySrc->pHwResource;
    pMemoryDst->isMemDescOwner  = NV_FALSE;
    pMemoryDst->bRpcAlloc       = pMemorySrc->bRpcAlloc;

    //
    // ref-count increments for shared structs after all places where we
    // could return early.
    //
    if (pMemoryDst->pHwResource != NULL)
        pMemoryDst->pHwResource->refCount++;

    memdescAddRef(pMemoryDst->pMemDesc);
    pMemoryDst->pMemDesc->DupCount++;
    if (pMemoryDst->pMemDesc->Allocated)
        pMemoryDst->pMemDesc->Allocated++;

    // Insert pMemoryDst after pMemorySrc in circular list to track dup/sharing of pMemDesc
    pMemoryDst->dupListItem.pNext = pMemorySrc->dupListItem.pNext;
    pMemoryDst->dupListItem.pPrev = pMemorySrc;
    pMemorySrc->dupListItem.pNext = pMemoryDst;
    pMemoryDst->dupListItem.pNext->dupListItem.pPrev = pMemoryDst;

#if defined(NV_SUNOS)
    if (checkedOwner != NULL)
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_EGL_DUPLIFE D01 copy-published src_client=0x%x src=0x%x "
            "dst_client=0x%x dst=0x%x ref=%u dup=%u alloc=%u\n",
            pSrcClient->hClient, pSrcRef->hResource,
            pDstClient->hClient, pDstRef->hResource,
            pMemoryDst->pMemDesc->RefCount,
            pMemoryDst->pMemDesc->DupCount,
            pMemoryDst->pMemDesc->Allocated);
    }
#endif

done:

    // If the original allocation was RPCed, also send the Dup.
    if (pMemory->bRpcAlloc && (IS_VIRTUAL(pSrcGpu) || IS_FW_CLIENT(pSrcGpu)))
    {
        NV_RM_RPC_DUP_OBJECT(pSrcGpu, pDstClient->hClient, pDstParentRef->hResource, pDstRef->hResource,
                             pSrcClient->hClient, pSrcRef->hResource, 0,
                             NV_FALSE, // do not automatically issue RPC_FREE on object free
                             NULL,
                             status);
        NV_ASSERT(status == NV_OK);
    }

    // UNLOCK: release GPUs lock
    if (bReleaseGpuLock)
    {
        rmGpuLocksRelease(GPUS_LOCK_FLAGS_NONE, NULL);
    }

    pMemory->bConstructed = (status == NV_OK);
    return status;
}

NV_STATUS
memGetMemInterMapParams_IMPL
(
    Memory *pMemory,
    RMRES_MEM_INTER_MAP_PARAMS *pParams
)
{
    OBJGPU             *pGpu = pParams->pGpu;
    RsResourceRef      *pMemoryRef = pParams->pMemoryRef;

    MEMORY_DESCRIPTOR  *pSrcMemDesc = pMemory->pMemDesc;
    Device             *pDevice;
    Subdevice          *pSubdevice;
    NvBool              bcState = gpumgrGetBcEnabledStatus(pGpu);

    // Don't expect to use default, but safe thing to do is set src=dest
    NvHandle            hMemoryDevice = 0;
    OBJGPU             *pSrcGpu = pGpu;

    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(pMemory, NV_FALSE));

    if (pMemoryRef->pParentRef != NULL)
    {
        pDevice = dynamicCast(pMemoryRef->pParentRef->pResource, Device);
        if (pDevice != NULL)
        {
            pSrcGpu = GPU_RES_GET_GPU(pDevice);
            hMemoryDevice = RES_GET_HANDLE(pDevice);
            GPU_RES_SET_THREAD_BC_STATE(pDevice);
        }
        else
        {
            pSubdevice = dynamicCast(pMemoryRef->pParentRef->pResource, Subdevice);
            if (pSubdevice != NULL)
            {
                pSrcGpu = GPU_RES_GET_GPU(pSubdevice);
                hMemoryDevice = RES_GET_HANDLE(pSubdevice->pDevice);
                GPU_RES_SET_THREAD_BC_STATE(pSubdevice);
            }
        }
    }

    pParams->pSrcGpu = pSrcGpu;
    pParams->hMemoryDevice = hMemoryDevice;

    //
    // Restore pGpu's bcState in case it was overwritten above (i.e.,
    // the case that hMemoryDevice and hBroadcastDevice are the same
    // device, but a unicast mapping was desired).
    //
    gpumgrSetBcEnabledStatus(pGpu, bcState);

    pParams->pSrcMemDesc = pSrcMemDesc;

    return NV_OK;
}

NV_STATUS
memGetMemoryMappingDescriptor_IMPL
(
    Memory *pMemory,
    MEMORY_DESCRIPTOR **ppMemDesc
)
{
    NV_CHECK_OK_OR_RETURN(LEVEL_INFO, memIsReady(pMemory, NV_FALSE));
    if (pMemory->pGpu != NULL)
    {
        *ppMemDesc = memdescGetMemDescFromGpu(pMemory->pMemDesc, pMemory->pGpu);
    }
    else
    {
        *ppMemDesc = pMemory->pMemDesc;
    }
    return NV_OK;
}

NV_STATUS
memIsDuplicate_IMPL
(
    Memory   *pMemory,
    NvHandle  hMemory,
    NvBool   *pDuplicate
)
{
    RsClient *pClient = RES_GET_CLIENT(pMemory);
    Memory *pMemory1;

    NV_CHECK_OK_OR_RETURN(LEVEL_SILENT,
                          memIsReady(pMemory, NV_FALSE));

    NV_CHECK_OK_OR_RETURN(LEVEL_SILENT,
                          memGetByHandle(pClient, hMemory, &pMemory1));

    //
    // Do not dereference pMemdesc here. We only take RMAPI RO lock and
    // client lock in this context.
    //

    *pDuplicate = (pMemory->pMemDesc == pMemory1->pMemDesc);

    return NV_OK;
}

void memSetSysmemCacheAttrib_IMPL
(
    OBJGPU                          *pGpu,
    NV_MEMORY_ALLOCATION_PARAMS     *pAllocData,
    MEMORY_DESCRIPTOR               *pMemDesc
)
{
    MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    NvU32 gpuCacheAttrib, cpuCacheAttrib;

    NV_ASSERT(memdescGetAddressSpace(pMemDesc) == ADDR_SYSMEM);

    //
    // For system memory default to GPU uncached. GPU caching is different from
    // the expected default memory model since it is not coherent.  Clients must
    // understand this and handle any coherency requirements explicitly.
    //
    if (DRF_VAL(OS32, _ATTR2, _GPU_CACHEABLE, pAllocData->attr2) ==
        NVOS32_ATTR2_GPU_CACHEABLE_DEFAULT)
    {
        pAllocData->attr2 = FLD_SET_DRF(OS32, _ATTR2, _GPU_CACHEABLE, _NO,
                                        pAllocData->attr2);
    }

    if (DRF_VAL(OS32, _ATTR2, _GPU_CACHEABLE, pAllocData->attr2) ==
        NVOS32_ATTR2_GPU_CACHEABLE_YES)
    {
        gpuCacheAttrib = NV_MEMORY_CACHED;
    }
    else
    {
        gpuCacheAttrib = NV_MEMORY_UNCACHED;
    }

    if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_UNCACHED)
        cpuCacheAttrib = NV_MEMORY_UNCACHED;
    else if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_CACHED)
        cpuCacheAttrib = NV_MEMORY_CACHED;
    else if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_WRITE_COMBINE)
        cpuCacheAttrib = NV_MEMORY_WRITECOMBINED;
    else if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_WRITE_THROUGH)
        cpuCacheAttrib = NV_MEMORY_CACHED;
    else if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_WRITE_PROTECT)
        cpuCacheAttrib = NV_MEMORY_CACHED;
    else if (DRF_VAL(OS32, _ATTR, _COHERENCY, pAllocData->attr) == NVOS32_ATTR_COHERENCY_WRITE_BACK)
        cpuCacheAttrib = NV_MEMORY_CACHED;
    else
        cpuCacheAttrib = 0;

    ct_assert(NVOS32_ATTR_COHERENCY_UNCACHED      == NVOS02_FLAGS_COHERENCY_UNCACHED);
    ct_assert(NVOS32_ATTR_COHERENCY_CACHED        == NVOS02_FLAGS_COHERENCY_CACHED);
    ct_assert(NVOS32_ATTR_COHERENCY_WRITE_COMBINE == NVOS02_FLAGS_COHERENCY_WRITE_COMBINE);
    ct_assert(NVOS32_ATTR_COHERENCY_WRITE_THROUGH == NVOS02_FLAGS_COHERENCY_WRITE_THROUGH);
    ct_assert(NVOS32_ATTR_COHERENCY_WRITE_PROTECT == NVOS02_FLAGS_COHERENCY_WRITE_PROTECT);
    ct_assert(NVOS32_ATTR_COHERENCY_WRITE_BACK    == NVOS02_FLAGS_COHERENCY_WRITE_BACK);

    memdescSetCpuCacheAttrib(pMemDesc, cpuCacheAttrib);
    memdescSetGpuCacheAttrib(pMemDesc, gpuCacheAttrib);

    memdescSetFlag(pMemDesc, MEMDESC_FLAGS_NON_IO_COHERENT,
                   !memmgrIsMemoryIoCoherent(pGpu, pMemoryManager, pAllocData));
}

NV_STATUS
memSetGpuCacheSnoop_IMPL
(
    OBJGPU                          *pGpu,
    NvU32                           attr,
    MEMORY_DESCRIPTOR               *pMemDesc
)
{
    MemoryManager *pMemoryManager;
    NV_STATUS status = NV_OK;
    // Assume platform is fully coherent to cover nodevicemem case.
    NvBool bPlatformFullyCoherent = NV_TRUE;

    if (pGpu != NULL)
    {
        pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
        bPlatformFullyCoherent = pMemoryManager->bPlatformFullyCoherent;
    }

    // GPU cache snooping is a property of fully coherent platforms.
    if (bPlatformFullyCoherent)
    {
        //
        // The default allows the client to defer the choice to mapping time.
        // This matches old RM behavior.
        //
        if (FLD_TEST_DRF(OS32, _ATTR, _GPU_CACHE_SNOOPABLE, _MAPPING, attr))
        {
            memdescSetGpuCacheSnoop(pMemDesc, MEMDESC_CACHE_SNOOP_DEFER_TO_MAP);
        }
        else if (FLD_TEST_DRF(OS32, _ATTR, _GPU_CACHE_SNOOPABLE, _ON, attr))
        {
            memdescSetGpuCacheSnoop(pMemDesc, MEMDESC_CACHE_SNOOP_ENABLE);
        }
        else if (FLD_TEST_DRF(OS32, _ATTR, _GPU_CACHE_SNOOPABLE, _OFF, attr))
        {
            memdescSetGpuCacheSnoop(pMemDesc, MEMDESC_CACHE_SNOOP_DISABLE);
        }
        else
        {
            status = NV_ERR_INVALID_ARGUMENT;
        }
    }

    return status;
}

#if defined(NV_SUNOS)
void memCompleteNoDeviceDestroyChecked(Memory *memory)
{
    NV_SYSMEM_LIFETIME *owner = _memSysmemOwner(memory);
    if (owner != NULL && owner->released) _memRemoveSysmemOwner(owner);
}
#endif

#if defined(NV_SUNOS)
NV_STATUS memDetachFbMetadataChecked(Memory *memory)
{
    if (!rmapiLockIsWriteOwner() || memory->pHwResource != NULL ||
        memory->KernelVAddr != NvP64_NULL || memory->pMemDesc == NULL ||
        memory->pMemDesc->_addressSpace != ADDR_FBMEM)
        return NV_ERR_NOT_SUPPORTED;
    return memDestructCommonWithDeviceChecked(memory);
}
#endif
