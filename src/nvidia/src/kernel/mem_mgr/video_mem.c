/*
 * SPDX-FileCopyrightText: Copyright (c) 2020-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

#include "mem_mgr/video_mem.h"
#if defined(NV_SUNOS)
#include "nv.h"
#include "nv-priv.h"
#include "gpu/fifo/kernel_channel.h"
#endif
#include "gpu/mem_mgr/mem_desc.h"
#include "gpu/mem_mgr/heap.h"
#include "gpu/mem_mgr/phys_mem_allocator/phys_mem_allocator.h"
#include "gpu/mem_mgr/mem_mgr.h"
#include "gpu/mem_mgr/mem_utils.h"
#include "gpu/mem_sys/kern_mem_sys.h"
#include "kernel/gpu/mig_mgr/kernel_mig_manager.h"
#include "vgpu/rpc.h"
#include "core/locks.h"
#include "kernel/gpu/rc/kernel_rc.h"
#include "diagnostics/gpu_acct.h"
#include "gpu/device/device.h"
#include "gpu/bus/third_party_p2p.h"
#include "gpu/bus/kern_bus.h"
#include "platform/sli/sli.h"

#include "class/cl0040.h" // NV01_MEMORY_LOCAL_USER

#if defined(NV_SUNOS)
static void
_vidmemMarkLocalPmaProvenance
(
    VideoMemory *video,
    NvBool        isPmaAllocation
)
{
    Memory *memory = staticCast(video, Memory);
    MEMORY_DESCRIPTOR *m = memory->pMemDesc;
    PMA_ALLOC_INFO *pma;
    RsResourceRef *ref = RES_GET_REF(memory);
    OBJGPU *gpu = memory->pGpu;

    if (!isPmaAllocation || !rmapiLockIsWriteOwner() || gpu == NULL ||
        (!rmGpuLockIsOwner() && !rmDeviceGpuLockIsOwner(gpu->gpuInstance)) ||
        ref == NULL || ref->externalClassId != NV01_MEMORY_LOCAL_USER ||
        ref->internalClassId != classId(VideoMemory) ||
        memory->categoryClassId != NV01_MEMORY_LOCAL_USER ||
        memory->pDevice == NULL || memory->pSubDevice != NULL ||
        ref->pParentRef != RES_GET_REF(memory->pDevice) ||
        GPU_RES_GET_GPU(memory->pDevice) != gpu || !memory->bConstructed ||
        memory->bRegisteredWithGsp || memory->bRpcAlloc ||
        staticCast(memory, RmResource)->bRpcFree || m == NULL ||
        m->pGpu != gpu || m->_addressSpace != ADDR_FBMEM ||
        m->Allocated != 0 || m->pPmaAllocInfo == NULL ||
        m->pPmaAllocInfo->refCount != 1 || m->pHeap == NULL ||
        memory->pHeap != m->pHeap || m->pHeap->pPmaObject == NULL ||
        m->DupCount != 1 || memory->dupListItem.pNext != memory ||
        memory->dupListItem.pPrev != memory)
        return;

    pma = m->pPmaAllocInfo;
    if (pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_UNKNOWN)
        return;
    pma->sunosFbOwnerClient = ref->pClient->hClient;
    pma->sunosFbOwnerParent = ref->pParentRef->hResource;
    pma->sunosFbOwnerMemory = ref->hResource;
    pma->sunosFbRemoteState = NV_PMA_SUNOS_FB_REMOTE_LOCAL;
}
#endif

/*!
 * _vidmemQueryAlignment
 *
 * @brief
 *     Returns the size and alignment for this allocation.
 *
 * @param[in]  pRVHCP      Pointer to RmVidHeapControlParams data
 * @param[in]  pAllocData  Pointer to VIDHEAP_ALLOC_DATA
 * @param[out] pSize       The size aligned to the HW/requested alignment
 * @param[out] pAlign      The alignment required for this allocation.

 * @returns
 *      NV_OK Operation is successful.
 */
static NV_STATUS
_vidmemQueryAlignment
(
    MEMORY_ALLOCATION_REQUEST *pAllocRequest,
    NvU64                     *pSize,
    NvU64                     *pAlign
)
{
    NV_MEMORY_ALLOCATION_PARAMS *pAllocData     = pAllocRequest->pUserParams;
    OBJGPU                      *pGpu           = pAllocRequest->pGpu;
    MemoryManager               *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    NV_STATUS                    rmStatus       = NV_OK;
    NvU64                        size           = pAllocData->size;
    NvU64                        pageSize       = 0;
    NvU64                        align          = 0;
    NvU32                        retAttr        = pAllocData->attr;
    NvU32                        retAttr2       = pAllocData->attr2;

    NV_ASSERT_OR_RETURN((NULL != pSize) && (NULL != pAlign),
                      NV_ERR_INVALID_ARGUMENT);

    if ((pAllocData->flags & NVOS32_ALLOC_FLAGS_ALIGNMENT_HINT) ||
        (pAllocData->flags & NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE))
        align = pAllocData->alignment;
    else
        align = RM_PAGE_SIZE;

    // Fetch RM page size
    pageSize = memmgrDeterminePageSize(pMemoryManager, pAllocRequest->hClient, size, pAllocData->format,
                                       pAllocData->flags, &retAttr, &retAttr2);

    if (pageSize == 0)
    {
        rmStatus = NV_ERR_INVALID_STATE;
        NV_ASSERT_OK_FAILED("memmgrDeterminePageSize", rmStatus);
        return rmStatus;
    }

    // Fetch memory alignment
    NV_ASSERT_OK_OR_RETURN(memmgrAllocDetermineAlignment_HAL(pGpu, pMemoryManager,
                    &size, &align, 0, pAllocData->flags, retAttr, retAttr2, 0));

    *pSize = size;
    *pAlign = align + 1;

    return rmStatus;
}

/*!
 * _vidmemPmaAllocate
 *
 * @brief
 *     Allocates memory on vidmem through PMA.
 *
 * @param[in] pHeap         Pointer to Heap object
 * @param[in] pAllocRequest Pointer to the MEMORY_ALLOCATION_REQUEST.
 *
 * @returns
 *      NV_OK    Operation is successful
 *      NV_ERR_* Error code in case of errors.
 */
static NV_STATUS
_vidmemPmaAllocate
(
    Heap                      *pHeap,
    MEMORY_ALLOCATION_REQUEST *pAllocRequest
)
{
    NV_MEMORY_ALLOCATION_PARAMS *pAllocData     = pAllocRequest->pUserParams;
    OBJGPU                      *pGpu           = pAllocRequest->pGpu;
    MemoryManager               *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    PMA                         *pPma           = pHeap->pPmaObject;
    NvU64                        size           = 0;
    NvU32                        pageCount      = 0;
    NvU32                        pmaInfoSize;
    NvU64                        pageSize;
    NV_STATUS                    status;
    NvU64                        sizeAlign    = 0;
    PMA_ALLOCATION_OPTIONS       allocOptions = {0};
    NvBool                       bContig;
    NvU32                        subdevInst   = gpumgrGetSubDeviceInstanceFromGpu(pGpu);
    NvU32                        pmaConfig    = PMA_QUERY_NUMA_ENABLED;

    status = pmaQueryConfigs(pPma, &pmaConfig);
    NV_ASSERT(status == NV_OK);

    //
    // In NUMA platforms, contig memory is allocated using page order from
    // kernel and that could lead to memory wastage when the size is not
    // naturally aligned to page order. Prefer non-contig when clients
    // are okay with NON_CONTIG.
    //
    if ((status == NV_OK) && (pmaConfig & PMA_QUERY_NUMA_ENABLED))
    {
        bContig =
            !FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY,
                                _ALLOW_NONCONTIGUOUS, pAllocData->attr) &&
            !FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY,
                          _NONCONTIGUOUS, pAllocData->attr);
    }
    else
    {
        bContig = !FLD_TEST_DRF(OS32, _ATTR,
                                _PHYSICALITY, _NONCONTIGUOUS,
                                pAllocData->attr);
    }

    NV_PRINTF(LEVEL_INFO, "PMA input\n");
    NV_PRINTF(LEVEL_INFO, "          Owner: 0x%x\n", pAllocData->owner);
    NV_PRINTF(LEVEL_INFO, "        hMemory: 0x%x\n", pAllocRequest->hMemory);
    NV_PRINTF(LEVEL_INFO, "           Type: 0x%x\n", pAllocData->type);
    NV_PRINTF(LEVEL_INFO, "          Flags: 0x%x\n", pAllocData->flags);
    NV_PRINTF(LEVEL_INFO, "          Begin: 0x%08llx\n", pAllocData->rangeLo);
    NV_PRINTF(LEVEL_INFO, "            End: 0x%08llx\n", pAllocData->rangeHi);
    NV_PRINTF(LEVEL_INFO, "         Height: 0x%x\n", pAllocData->height);
    NV_PRINTF(LEVEL_INFO, "          Width: 0x%x\n", pAllocData->width);
    NV_PRINTF(LEVEL_INFO, "          Pitch: 0x%x\n", pAllocData->pitch);
    NV_PRINTF(LEVEL_INFO, "           Size: 0x%08llx\n", pAllocData->size);
    NV_PRINTF(LEVEL_INFO, "      Alignment: 0x%08llx\n",
              pAllocData->alignment);
    NV_PRINTF(LEVEL_INFO, "         Offset: 0x%08llx\n", pAllocData->offset);
    NV_PRINTF(LEVEL_INFO, "           Attr: 0x%x\n", pAllocData->attr);
    NV_PRINTF(LEVEL_INFO, "          Attr2: 0x%x\n", pAllocData->attr2);
    NV_PRINTF(LEVEL_INFO, "         Format: 0x%x\n", pAllocData->format);
    NV_PRINTF(LEVEL_INFO, "      ComprCovg: 0x%x\n", pAllocData->comprCovg);
    NV_PRINTF(LEVEL_INFO, "      ZCullCovg: 0x%x\n", pAllocData->zcullCovg);
    NV_PRINTF(LEVEL_INFO, "     CtagOffset: 0x%x\n", pAllocData->ctagOffset);
    NV_PRINTF(LEVEL_INFO, "       hVASpace: 0x%x\n", pAllocData->hVASpace);

    // Get the page size returned by RM.
    pageSize = stdmemQueryPageSize(pMemoryManager, pAllocRequest->hClient, pAllocData);
    NV_ASSERT_OR_RETURN(pageSize != 0, NV_ERR_INVALID_STATE);

    if (pageSize == RM_PAGE_SIZE)
    {
        //
        // TODO Remove this after the suballocator is in place
        // Minimum granularity of PMA is 64K.
        //
        pageSize = RM_PAGE_SIZE_64K;
    }

    // Get the alignment returned by RM without actually allocating.
    status = _vidmemQueryAlignment(pAllocRequest, &size, &sizeAlign);

    //
    // Pass the turn blacklist off flag to PMA Allocation API
    // No need for FB check since PMA only manages FB
    // Bug:2451834, gpuCheckPageRetirementSupport should not be called outside
    // RM lock.
    //
    if (FLD_TEST_DRF(OS32, _ATTR2, _BLACKLIST, _OFF, pAllocData->attr2))
    {
        allocOptions.flags |= PMA_ALLOCATE_TURN_BLACKLIST_OFF;
    }

    NV_ASSERT_OR_RETURN(NV_OK == status, status);

    // RM allocations are always pinned.
    allocOptions.flags |= PMA_ALLOCATE_PINNED;

    if (pAllocData->flags & NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM)
    {
        allocOptions.flags |= PMA_ALLOCATE_PERSISTENT;
    }

    // Check for VPR region.
    if (pAllocData->flags & NVOS32_ALLOC_FLAGS_PROTECTED)
    {
        allocOptions.flags |= PMA_ALLOCATE_PROTECTED_REGION;
    }

    // Check memory alloc direction.
    if (pAllocData->flags & NVOS32_ALLOC_FLAGS_FORCE_REVERSE_ALLOC)
    {
        allocOptions.flags |= PMA_ALLOCATE_REVERSE_ALLOC;
    }

    // Fixed address allocations.
    if (pAllocData->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE)
    {
        NvU64 offsetAlign = NV_MAX(sizeAlign, pageSize);

        allocOptions.flags |= PMA_ALLOCATE_SPECIFY_ADDRESS_RANGE;
        allocOptions.physBegin = NV_ALIGN_DOWN(pAllocData->offset, offsetAlign);
        allocOptions.physEnd   = NV_ALIGN_UP(allocOptions.physBegin + size, offsetAlign) - 1;
        size = allocOptions.physEnd - allocOptions.physBegin + 1;
    }

    // Range based allocations.
    if (pAllocData->flags & NVOS32_ALLOC_FLAGS_USE_BEGIN_END)
    {
        allocOptions.flags |= PMA_ALLOCATE_SPECIFY_ADDRESS_RANGE;
        allocOptions.physBegin = NV_ALIGN_UP(pAllocData->rangeLo, ((NvU64)pageSize));
        allocOptions.physEnd   = NV_ALIGN_DOWN(pAllocData->rangeHi, ((NvU64)pageSize));
        allocOptions.physEnd = (allocOptions.physEnd > 0) ?
                                          allocOptions.physEnd - 1 : 0;
        NV_ASSERT_OR_RETURN(allocOptions.physBegin <= allocOptions.physEnd,
                         NV_ERR_INVALID_ARGUMENT);
    }

    // Skip scrubber, used only by scrubber construction path
    if (pAllocData->internalflags & NVOS32_ALLOC_INTERNAL_FLAGS_SKIP_SCRUB)
    {
        allocOptions.flags |= PMA_ALLOCATE_NO_ZERO;
    }

    // Pass along client requested alignment
    allocOptions.flags |= PMA_ALLOCATE_FORCE_ALIGNMENT;
    allocOptions.alignment = NV_MAX(sizeAlign, pageSize);

    if (FLD_TEST_DRF(OS32, _ATTR2, _ENABLE_LOCALIZED_MEMORY, _UGPU0, pAllocData->attr2))
    {
        allocOptions.flags |= PMA_ALLOCATE_LOCALIZED_UGPU0;
    }
    else if (FLD_TEST_DRF(OS32, _ATTR2, _ENABLE_LOCALIZED_MEMORY, _UGPU1, pAllocData->attr2))
    {
        allocOptions.flags |= PMA_ALLOCATE_LOCALIZED_UGPU1;
    }

    // Get the number of pages to be allocated by PMA
    NV_CHECK_OR_RETURN(LEVEL_ERROR,
        (NV_DIV_AND_CEIL(size, pageSize) <= NV_U32_MAX),
        NV_ERR_NO_MEMORY);
    pageCount = (NvU32) NV_DIV_AND_CEIL(size, pageSize);

retry_alloc:
    // Evaluate the size of the PMA_ALLOC_INFO struct.
    if (bContig)
    {
        allocOptions.flags |= PMA_ALLOCATE_CONTIGUOUS;
        pmaInfoSize = sizeof(PMA_ALLOC_INFO);
    }
    else
    {
        NV_CHECK_OR_RETURN(LEVEL_ERROR,
            portSafeMulU32((pageCount - 1), (sizeof(NvU64)), &pmaInfoSize),
            NV_ERR_NO_MEMORY);
        NV_CHECK_OR_RETURN(LEVEL_ERROR,
            portSafeAddU32(pmaInfoSize, (sizeof(PMA_ALLOC_INFO)), &pmaInfoSize),
            NV_ERR_NO_MEMORY);
    }

    // Alloc the tracking structure and store the values in it.
    pAllocRequest->pPmaAllocInfo[subdevInst] = portMemAllocNonPaged(pmaInfoSize);
    NV_ASSERT_OR_RETURN(NULL != pAllocRequest->pPmaAllocInfo[subdevInst], NV_ERR_NO_MEMORY);
    portMemSet(pAllocRequest->pPmaAllocInfo[subdevInst], 0, pmaInfoSize);

    pAllocRequest->pPmaAllocInfo[subdevInst]->pageSize  = pageSize;
    pAllocRequest->pPmaAllocInfo[subdevInst]->pageCount = pageCount;
    pAllocRequest->pPmaAllocInfo[subdevInst]->allocSize = ((NvU64) pageCount) * pageSize;
    pAllocRequest->pPmaAllocInfo[subdevInst]->bContig   = bContig;
    pAllocRequest->pPmaAllocInfo[subdevInst]->refCount  = 1;
    pAllocRequest->pPmaAllocInfo[subdevInst]->flags     = allocOptions.flags;

    NV_PRINTF(LEVEL_INFO, "\nNVRM:  Size requested: 0x%llx bytes\n", size);
    NV_PRINTF(LEVEL_INFO, "       PageSize: 0x%llx bytes\n", pageSize);
    NV_PRINTF(LEVEL_INFO, "      PageCount: 0x%x\n", pageCount);
    NV_PRINTF(LEVEL_INFO, "    Actual Size: 0x%llx\n",
              pAllocRequest->pPmaAllocInfo[subdevInst]->allocSize);
    NV_PRINTF(LEVEL_INFO, "     Contiguous:  %s\n", bContig ? "YES" : "NO");

    // Get the allocation from PMA.
    status = pmaAllocatePages(pPma, pageCount, pageSize, &allocOptions,
                              pAllocRequest->pPmaAllocInfo[subdevInst]->pageArray);
    if (NV_OK != status)
    {
        portMemFree(pAllocRequest->pPmaAllocInfo[subdevInst]);
        pAllocRequest->pPmaAllocInfo[subdevInst] = NULL;

        if (bContig)
        {
            if (FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _ALLOW_NONCONTIGUOUS, pAllocData->attr) ||
                (FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _DEFAULT, pAllocData->attr) &&
                   pHeap->getProperty(pHeap, PDB_PROP_HEAP_NONCONTIG_ALLOC_BY_DEFAULT)))
            {
                bContig = NV_FALSE;
                allocOptions.flags &= ~PMA_ALLOCATE_CONTIGUOUS;
                NV_PRINTF(LEVEL_INFO,
                          "pmaAllocatePages failed -- retrying as noncontiguous\n");
                goto retry_alloc;
            }
        }

        NV_PRINTF(LEVEL_WARNING, "pmaAllocatePages failed (%x)\n", status);
    }
    else
    {
        pAllocData->attr = (bContig ?
            FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS,    pAllocData->attr) :
            FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS, pAllocData->attr));
    }

    return status;
}

/*!
 * vidmemPmaFree
 *
 * @brief
 *     Frees the memory allocated by PMA
 *
 * @param[in] pGpu           Pointer to OBJGPU
 * @param[in] pHeap          Pointer to Heap object
 * @param[in] pPmaAllocInfo  Pointer to the PMA allocation tracking structure
 * @param[in] flag           Flags to modify PMA behavior
 *
 * @returns NONE
 */
void
vidmemPmaFree
(
    OBJGPU         *pGpu,
    Heap           *pHeap,
    PMA_ALLOC_INFO *pPmaAllocInfo,
    NvU32           flags
)
{
    PMA   *pPma  = pHeap->pPmaObject;
    NvU32 pmaFreeFlags = flags;

    NV_ASSERT_OR_RETURN_VOID(NULL != pPmaAllocInfo);

    // Decrement the refcount and free only in case of zero references.
    pPmaAllocInfo->refCount--;
    if (pPmaAllocInfo->refCount != 0)
    {
        return;
    }

    //
    // Skip the scrubber if the memory is allocated with scrubber skipped.
    // The only use case is scrubber internal allocations.
    //
    if (pPmaAllocInfo->flags & PMA_ALLOCATE_NO_ZERO)
    {
        pmaFreeFlags |= PMA_FREE_SKIP_SCRUB;
    }

    if (pPmaAllocInfo->bContig)
    {
        pmaFreePages(pPma, pPmaAllocInfo->pageArray, 1,
                     pPmaAllocInfo->allocSize, pmaFreeFlags);
    }
    else
    {
        pmaFreePages(pPma, pPmaAllocInfo->pageArray,
                     pPmaAllocInfo->pageCount,
                     pPmaAllocInfo->pageSize, pmaFreeFlags);
    }
    portMemFree(pPmaAllocInfo);
    pPmaAllocInfo = NULL;
}

Heap*
vidmemGetHeap
(
    OBJGPU  *pGpu,
    Device  *pDevice,
    NvBool   bSubheap,
    NvBool   bForceGlobalHeap
)
{
    MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    NV_STATUS      status         = NV_OK;

    if (bSubheap)
    {
        Heap *pHeap = memmgrGetDeviceSuballocator(pMemoryManager, bSubheap);

        NV_CHECK_OR_RETURN(LEVEL_ERROR, pHeap != NULL && pHeap->heapType == HEAP_TYPE_PHYS_MEM_SUBALLOCATOR, NULL);
        return pHeap;
    }

    if (IS_MIG_IN_USE(pGpu) && !bForceGlobalHeap)
    {
        KernelMIGManager *pKernelMIGManager = GPU_GET_KERNEL_MIG_MANAGER(pGpu);
        Heap *pMemoryPartitionHeap = NULL;

        status = kmigmgrGetMemoryPartitionHeapFromDevice(pGpu, pKernelMIGManager, pDevice,
                                                         &pMemoryPartitionHeap);
        if (status == NV_OK)
        {
            if (pMemoryPartitionHeap != NULL)
                return pMemoryPartitionHeap;
        }
        else
        {
            NV_PRINTF(LEVEL_ERROR,
                "failed to get memory partition heap for hClient = 0x%x, hDevice = 0x%x\n",
                RES_GET_CLIENT_HANDLE(pDevice), RES_GET_HANDLE(pDevice));
            return NULL;
        }
    }

    return MEMORY_MANAGER_GET_HEAP(pMemoryManager);
}

static NV_STATUS
vidmemCopyConstruct
(
    VideoMemory                     *pVideoMemory,
    CALL_CONTEXT                    *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL    *pParams
)
{
    Memory            *pMemorySrc   = dynamicCast(pParams->pSrcRef->pResource, Memory);
    OBJGPU            *pGpu         = pMemorySrc->pMemDesc->pGpu;
    MEMORY_DESCRIPTOR *pMemDesc     = pMemorySrc->pMemDesc;
    NV_STATUS          status       = NV_ERR_INVALID_ARGUMENT;
    KernelBus         *pKernelBus    = GPU_GET_KERNEL_BUS(pGpu);
    NvBool             bSrcLockAcquired = NV_FALSE;

    if (!rmDeviceGpuLockIsOwner(pGpu->gpuInstance) && !rmGpuLockIsOwner())
    {
        NV_ASSERT_OK_OR_RETURN(rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_MEM));

        bSrcLockAcquired = NV_TRUE;
    }

    if (kbusShouldRefcountConstruct_HAL(pGpu, pKernelBus, pMemDesc))
    {
        // No flags specified on the initial static BAR1 mapping 
        status = kbusIncreaseStaticBar1Refcount_HAL(pGpu, pKernelBus,
                       pMemDesc, BUS_MAP_FB_FLAGS_NONE);

        if (status == NV_OK)
        {
            // nothing
        }
        else if (status == NV_ERR_NOT_SUPPORTED)
        {
            status = NV_OK;
        }
        else
        {
            return status;
        }
    }

    switch (memdescGetCustomHeap(pMemDesc))
    {
        case MEMDESC_CUSTOM_HEAP_SCANOUT_CARVEOUT:
            status = memmgrDuplicateFromScanoutCarveoutRegion(pGpu,
                        GPU_GET_MEMORY_MANAGER(pGpu), pMemDesc);
            break;
        case MEMDESC_CUSTOM_HEAP_NONE:
            SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY)
                MEMORY_DESCRIPTOR *pSrcMemDesc = memdescGetMemDescFromGpu(pMemorySrc->pMemDesc, pGpu);
                status = heapReference(pGpu, pSrcMemDesc->pHeap, pMemorySrc->HeapOwner,
                                       pSrcMemDesc);
                NV_ASSERT_OK_OR_RETURN(status);
            SLI_LOOP_END
            break;
        default:
            NV_ASSERT_OR_RETURN(0, NV_ERR_INVALID_ARGUMENT);
            break;
    }

    // copy and reference any memory accounting charges
    if (status == NV_OK)
    {
        Memory *pMemory = staticCast(pVideoMemory, Memory);
        pMemory->pCharge = pMemorySrc->pCharge;
        memacctIncrementChargeRefCount(pMemory->pCharge);
    }

    if (bSrcLockAcquired)
    {
        // UNLOCK: release GPUs lock
        rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
    }

    return status;
}

/*!
 * vidmemConstruct
 *
 * @brief
 *     This routine provides common allocation services used by the
 *     following heap allocation functions:
 *       NVOS32_FUNCTION_ALLOC_SIZE
 *       NVOS32_FUNCTION_ALLOC_SIZE_RANGE
 *       NVOS32_FUNCTION_ALLOC_TILED_PITCH_HEIGHT
 *
 * @param[in]  pVideoMemory      Pointer to VideoMemory object
 * @param[in]  pCallContext      Pointer to the current CALL_CONTEXT.
 * @param[in]  pParams           Pointer to the alloc params
 *
 * @return 'NV_OK'
 *     Operation completed successfully.
 * @return 'NV_ERR_NO_MEMORY'
 *     There is not enough available memory to satisfy allocation request.
 * @return 'NV_ERR_NOT_SUPPORTED'
 *     Operation not supported on broken FB.
 * @return 'NV_ERR_INSUFFICIENT_RESOURCES'
 *     Not enough available resources to satisfy allocation request.
 */
NV_STATUS
vidmemConstruct_IMPL
(
    VideoMemory                  *pVideoMemory,
    CALL_CONTEXT                 *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL *pParams
)
{
    Memory                      *pMemory               = staticCast(pVideoMemory, Memory);
    NV_MEMORY_ALLOCATION_PARAMS *pAllocData            = pParams->pAllocParams;
    NvHandle                     hClient               = pCallContext->pClient->hClient;
    NvHandle                     hParent               = pCallContext->pResourceRef->pParentRef->hResource;
    MEMORY_ALLOCATION_REQUEST    allocRequest          = {0};
    MEMORY_ALLOCATION_REQUEST   *pAllocRequest         = &allocRequest;
    OBJGPU                      *pGpu                  = pMemory->pGpu;
    MemoryManager               *pMemoryManager        = GPU_GET_MEMORY_MANAGER(pGpu);
    Heap                        *pHeap                 = NULL;
    NvBool                       bSubheap              = NV_FALSE;
    NvBool                       bRsvdHeap             = NV_FALSE;
    MEMORY_DESCRIPTOR           *pTopLevelMemDesc      = NULL;
    MEMORY_DESCRIPTOR           *pTempMemDesc          = NULL;
    HWRESOURCE_INFO              hwResource            = {0};
    RsClient                    *pRsClient             = pCallContext->pClient;
    RmClient                    *pRmClient             = dynamicCast(pRsClient, RmClient);
    RsResourceRef               *pResourceRef          = pCallContext->pResourceRef;
    RsResourceRef               *pDeviceRef;
    Device                      *pDevice;
    NvU32                        gpuCacheAttrib;
    NvBool                       bIsPmaAlloc           = NV_FALSE;
    NvU64                        sizeOut;
    NvU64                        offsetOut;
    NvU64                        offsetOutTemp;
    NvBool                       bLockAcquired         = NV_FALSE;
    NvU32                        attr                  = 0;
    NvU32                        attr2                 = 0;
    FB_ALLOC_INFO               *pFbAllocInfo          = NULL;
    FB_ALLOC_PAGE_FORMAT        *pFbAllocPageFormat    = NULL;
    NV_STATUS                    rmStatus              = NV_OK;
    KernelBus                   *pKernelBus            = GPU_GET_KERNEL_BUS(pGpu);

    NV_ASSERT_OR_RETURN(pRmClient != NULL, NV_ERR_INVALID_CLIENT);

    NV_ASSERT_OK_OR_RETURN(
        refFindAncestorOfType(pResourceRef, classId(Device), &pDeviceRef));

    pDevice = dynamicCast(pDeviceRef->pResource, Device);

    if (RS_IS_COPY_CTOR(pParams))
    {
        // No need to lock this GPU
        rmStatus = vidmemCopyConstruct(pVideoMemory, pCallContext, pParams);
        goto done;
    }

    if (FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _DEFAULT, pAllocData->attr))
    {
        pAllocData->attr =
            FLD_SET_DRF_NUM(OS32, _ATTR, _PHYSICALITY,
                            pDevice->defaultVidmemPhysicalityOverride,
                            pAllocData->attr);
    }

    NV_CHECK_OK_OR_RETURN(LEVEL_WARNING, stdmemValidateParams(pGpu, pRmClient, pAllocData));
    NV_CHECK_OR_RETURN(LEVEL_WARNING,
                       DRF_VAL(OS32, _ATTR, _LOCATION, pAllocData->attr) == NVOS32_ATTR_LOCATION_VIDMEM &&
                           !(pAllocData->flags & NVOS32_ALLOC_FLAGS_VIRTUAL),
                       NV_ERR_INVALID_ARGUMENT);

    stdmemDumpInputAllocParams(pAllocData, pCallContext);

    if (!IS_MIG_ENABLED(pGpu))
    {
        NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
            memacctTryCharge(pRmClient, pGpu->gpuId, pAllocData->size, &pMemory->pCharge));
    }

    if (pCallContext->secInfo.privLevel >= RS_PRIV_LEVEL_KERNEL)
    {
        bRsvdHeap = FLD_TEST_DRF(OS32, _ATTR, _ALLOCATE_FROM_RESERVED_HEAP, _YES, pAllocData->attr);
    }

    bSubheap = FLD_TEST_DRF(OS32, _ATTR2, _ALLOCATE_FROM_SUBHEAP, _YES, pAllocData->attr2);
    pHeap = vidmemGetHeap(pGpu, pDevice, bSubheap, bRsvdHeap);
    NV_CHECK_OR_ELSE(LEVEL_INFO,
        pHeap != NULL,
        rmStatus = NV_ERR_INVALID_STATE;
        goto done);

    attr  = pAllocData->attr;
    attr2 = pAllocData->attr2;

    if (gpuIsCCFeatureEnabled(pGpu) &&
        !FLD_TEST_DRF(OS32, _ATTR2, _MEMORY_PROTECTION, _UNPROTECTED, pAllocData->attr2))
    {
        pAllocData->flags |= NVOS32_ALLOC_FLAGS_PROTECTED;
    }
    else if (gpuIsCCFeatureEnabled(pGpu) &&
             FLD_TEST_DRF(OS32, _ATTR2, _MEMORY_PROTECTION, _UNPROTECTED, pAllocData->attr2))
    {
        // CC-TODO: Remove this once non-CPR regions are created
        NV_PRINTF(LEVEL_ERROR, "Non-CPR region not yet created\n");
        NV_ASSERT_OR_ELSE(0,
            rmStatus = NV_ERR_INVALID_ARGUMENT;
            goto done);
    }
    else if (!gpuIsCCFeatureEnabled(pGpu) &&
             FLD_TEST_DRF(OS32, _ATTR2, _MEMORY_PROTECTION, _PROTECTED, pAllocData->attr2))
    {
        NV_PRINTF(LEVEL_ERROR, "Protected memory not enabled but PROTECTED flag is set by client");
        rmStatus = NV_ERR_INVALID_ARGUMENT;
        goto done;
    }

    pAllocRequest->classNum = NV01_MEMORY_LOCAL_USER;
    pAllocRequest->pUserParams = pAllocData;
    pAllocRequest->hMemory = pResourceRef->hResource;
    pAllocRequest->hClient = hClient;
    pAllocRequest->hParent = hParent;
    pAllocRequest->pGpu = pGpu;
    pAllocRequest->internalflags = NVOS32_ALLOC_INTERNAL_FLAGS_CLIENTALLOC;
    pAllocRequest->pHwResource = &hwResource;

    // Unsure if we need to keep separate copies, but keeping old behavior for now.
    sizeOut = pAllocData->size;
    offsetOut = pAllocData->offset;

    bIsPmaAlloc = memmgrIsPmaInitialized(pMemoryManager) &&
                  !bSubheap &&
                  !bRsvdHeap &&
                  !FLD_TEST_DRF(OS32, _ATTR2, _USE_SCANOUT_CARVEOUT, _TRUE, attr2) &&
                  !(pAllocData->flags & NVOS32_ALLOC_FLAGS_WPR1) &&
                  !(pAllocData->flags & NVOS32_ALLOC_FLAGS_WPR2) &&
                  (!(pAllocData->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE) ||
                      heapIsPmaManaged(pGpu, pHeap, pAllocData->offset, pAllocData->offset+pAllocData->size-1));

    // Scrub-on-free is not supported by heap. Make sure clients don't get unscrubbed allocations
    NV_CHECK_OR_ELSE(LEVEL_WARNING,
        !memmgrIsScrubOnFreeEnabled(pMemoryManager) || bIsPmaAlloc || bSubheap || bRsvdHeap,
            rmStatus = NV_ERR_INVALID_STATE;
            goto done);

    if (!FLD_TEST_DRF(OS32, _ATTR2, _ENABLE_LOCALIZED_MEMORY, _DEFAULT, pAllocData->attr2))
    {
        if (!bIsPmaAlloc)
        {
            // heap does not support localized allocations
            rmStatus = NV_ERR_NOT_SUPPORTED;
            goto done;
        }
    }

    // Get the allocation from PMA if enabled.
    if (bIsPmaAlloc)
    {
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
        pAllocRequest->pGpu = pGpu;
        rmStatus = _vidmemPmaAllocate(vidmemGetHeap(pGpu, pDevice, NV_FALSE, NV_FALSE), pAllocRequest);
        if (NV_OK != rmStatus)
            SLI_LOOP_GOTO(done);
        SLI_LOOP_END;
    }

    if (RMCFG_FEATURE_RM_BASIC_LOCK_MODEL)
    {
        //
        // Can't move locking up as PMA locks need to be taken first.
        // Acquire the lock *only after* PMA is done allocating.
        //
        if (!rmDeviceGpuLockIsOwner(pGpu->gpuInstance) && !rmGpuLockIsOwner())
        {
            rmStatus = rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE,
                                               RM_LOCK_MODULES_MEM);
            NV_ASSERT_OR_GOTO(NV_OK == rmStatus, done);

            bLockAcquired = NV_TRUE;
        }
        else
        {
            NV_ASSERT(0);
        }
    }

    {
        //
        // If using thwap to generate an allocation failure here, fail the
        // alloc right away.
        //
        KernelRc *pKernelRc = GPU_GET_KERNEL_RC(pGpu);
        if (pKernelRc != NULL &&
            !krcTestAllowAlloc(pGpu, pKernelRc,
                               NV_ROBUST_CHANNEL_ALLOCFAIL_HEAP))
        {
            rmStatus = NV_ERR_INSUFFICIENT_RESOURCES;
            goto done;
        }
    }

    // Don't allow FB allocations if FB is broken unless it is a virtual allocation or running in L2 cache only mode
    if (pGpu->getProperty(pGpu, PDB_PROP_GPU_BROKEN_FB) &&
        !FLD_TEST_DRF(OS32, _ATTR2, _USE_SCANOUT_CARVEOUT, _TRUE, pAllocData->attr2) &&
        !gpuIsCacheOnlyModeEnabled(pGpu))
    {
        NV_ASSERT_FAILED("Video memory requested despite BROKEN FB");
        rmStatus = NV_ERR_NOT_SUPPORTED;
        goto done;
    }

    if (gpuIsDebuggerActive_HAL(pGpu))
    {
        // Bug 643431 - WAR for GR WFI timeouts when debugger is active
        rmStatus = NV_ERR_BUSY_RETRY;
        goto done;
    }

    pFbAllocInfo = portMemAllocNonPaged(sizeof(FB_ALLOC_INFO));
    NV_ASSERT_TRUE_OR_GOTO(rmStatus, pFbAllocInfo != NULL, NV_ERR_NO_MEMORY, done);

    pFbAllocPageFormat = portMemAllocNonPaged(sizeof(FB_ALLOC_PAGE_FORMAT));
    NV_ASSERT_TRUE_OR_GOTO(rmStatus, pFbAllocPageFormat != NULL, NV_ERR_NO_MEMORY, done);

    // Call heapAlloc to get memory.
    if (gpumgrGetBcEnabledStatus(pGpu))
    {
        MEMORY_DESCRIPTOR *pPrev = NULL;

        // VGPU won't run in SLI. So no need to set subheap and bRsvdHeap flags in memdesc.
        NV_ASSERT(!bSubheap);
        NV_ASSERT(!bRsvdHeap);

        // Create dummy top level memdesc
        rmStatus = memdescCreate(&pTopLevelMemDesc, pGpu, RM_PAGE_SIZE, 0,
            NV_TRUE,
            ADDR_FBMEM,
            NV_MEMORY_UNCACHED,
            MEMDESC_FLAGS_DUMMY_TOPLEVEL);
        if (rmStatus != NV_OK)
            goto done;
        pPrev = pTopLevelMemDesc;
        pTopLevelMemDesc->_subDeviceAllocCount = gpumgrGetSubDeviceCountFromGpu(pGpu); // very important to have this here
        pTopLevelMemDesc->_flags |=  MEMDESC_FLAGS_ALLOC_PER_SUBDEVICE;

        offsetOutTemp = ~((NvU64)0);
        offsetOut = 0;
        sizeOut = 0;
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
        {
            // Call heapAlloc to get memory.
            pAllocRequest->pMemDesc = NULL; // heapAlloc_IMPL needs a NULL pMemdesc in order for it to be allocated,

            portMemSet(pFbAllocInfo, 0, sizeof(FB_ALLOC_INFO));
            portMemSet(pFbAllocPageFormat, 0, sizeof(FB_ALLOC_PAGE_FORMAT));
            pFbAllocInfo->pageFormat = pFbAllocPageFormat;

            memUtilsInitFBAllocInfo(pAllocRequest->pUserParams, pFbAllocInfo, hClient, pDeviceRef->hResource);

            rmStatus = memmgrAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo);
            if (rmStatus != NV_OK)
                SLI_LOOP_GOTO(done);

            rmStatus = vidmemAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo,
                                            vidmemGetHeap(pGpu, pDevice, NV_FALSE, NV_FALSE));
            if (rmStatus != NV_OK)
                SLI_LOOP_GOTO(done);

            NV_ASSERT(pAllocRequest->pMemDesc);

            //
            // Spoof the flags contiguity, size and alignment of heapAlloc'ed subdev memdesc
            // to dummy top level memdesc we created
            //
            pTopLevelMemDesc->Alignment  = pAllocRequest->pMemDesc->Alignment;
            pTopLevelMemDesc->_flags     = pAllocRequest->pMemDesc->_flags | MEMDESC_FLAGS_ALLOC_PER_SUBDEVICE | MEMDESC_FLAGS_DUMMY_TOPLEVEL;
            pTopLevelMemDesc->Size       = pAllocRequest->pMemDesc->Size;
            pTopLevelMemDesc->ActualSize = pAllocRequest->pMemDesc->ActualSize;
            pTopLevelMemDesc->_pageSize  = pAllocRequest->pMemDesc->_pageSize;
            pTopLevelMemDesc->pHeap      = pAllocRequest->pMemDesc->pHeap;

            // add pAllocData->pMemDesc for subdev to linked list
            pPrev->_pNext         = pAllocRequest->pMemDesc;
            pPrev                 = pAllocRequest->pMemDesc;

            //
            // After Bugs 1967134, 1511574, 1448340, 1761278, 1993033 are implemented, remove the code below and
            // always set offsetOut = ~0 for the broadcast case.
            // Then remove the interface to remove the physical offset.
            //
            if (offsetOutTemp == ~((NvU64)0)) // 1st
                offsetOut = offsetOutTemp = memdescGetPhysAddr(pAllocRequest->pMemDesc, AT_GPU, 0);
            else if (offsetOut != ~((NvU64)0))
            {
                offsetOutTemp = memdescGetPhysAddr(pAllocRequest->pMemDesc, AT_GPU, 0);
                if (offsetOut != offsetOutTemp)
                {
                    offsetOut = ~((NvU64)0);
                }
            }

            NV_ASSERT(!sizeOut || pAllocRequest->pMemDesc->Size == sizeOut);
            sizeOut = pAllocRequest->pMemDesc->Size;
        }
        SLI_LOOP_END;

        pTempMemDesc = memdescGetMemDescFromGpu(pTopLevelMemDesc, pGpu);
    }
    else
    {

        portMemSet(pFbAllocInfo, 0, sizeof(FB_ALLOC_INFO));
        portMemSet(pFbAllocPageFormat, 0, sizeof(FB_ALLOC_PAGE_FORMAT));
        pFbAllocInfo->pageFormat = pFbAllocPageFormat;

        memUtilsInitFBAllocInfo(pAllocRequest->pUserParams, pFbAllocInfo, hClient, pDeviceRef->hResource);

        rmStatus = memmgrAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo);
        if (rmStatus != NV_OK)
            goto done;

        rmStatus = vidmemAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo, pHeap);
        if (rmStatus != NV_OK)
            goto done;

        NV_ASSERT(pAllocRequest->pMemDesc);

        pTempMemDesc = pTopLevelMemDesc = pAllocRequest->pMemDesc;
        offsetOut = memdescGetPhysAddr(pTempMemDesc, AT_GPU, 0);
        sizeOut   = pTempMemDesc->Size;

        if (bSubheap)
            memdescSetFlag(pTempMemDesc, MEMDESC_FLAGS_OWNED_BY_CURRENT_DEVICE, NV_TRUE);
    }

    pAllocData->limit = sizeOut - 1;

    if (bIsPmaAlloc)
    {
        // Cache the PMA_ALLOC_INFO structure.
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
        memdescGetMemDescFromGpu(pTopLevelMemDesc, pGpu)->pPmaAllocInfo = pAllocRequest->pPmaAllocInfo[gpumgrGetSubDeviceInstanceFromGpu(pGpu)];
        SLI_LOOP_END;
    }

    //
    // Set the unprotected flag in memdesc. Some control calls will use
    // this flag to determine if this memory lies in the protected or
    // unprotected region and use that to gather statistics like total
    // protected and unprotected memory usage by different clients, etc
    //
    if (gpuIsCCFeatureEnabled(pGpu) &&
        FLD_TEST_DRF(OS32, _ATTR2, _MEMORY_PROTECTION, _UNPROTECTED, pAllocData->attr2))
    {
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
        memdescSetFlag(memdescGetMemDescFromGpu(pTopLevelMemDesc, pGpu),
                       MEMDESC_FLAGS_ALLOC_IN_UNPROTECTED_MEMORY, NV_TRUE);
        SLI_LOOP_END;
    }

    if (!memdescGetFlag(pTempMemDesc, MEMDESC_FLAGS_ALLOC_FROM_SCANOUT_CARVEOUT))
    {
        //
        // Video memory is always locally transparently cached.  It does not require
        // any cache management.  Marked cached unconditionally.  Non-coherent peer
        // caching is handled with an override at mapping time.
        //
        if (DRF_VAL(OS32, _ATTR2, _GPU_CACHEABLE, pAllocData->attr2) ==
            NVOS32_ATTR2_GPU_CACHEABLE_DEFAULT)
        {
            pAllocData->attr2 = FLD_SET_DRF(OS32, _ATTR2, _GPU_CACHEABLE, _YES,
                                            pAllocData->attr2);
        }
        gpuCacheAttrib = NV_MEMORY_CACHED;

        // ClientDB can set the pagesize for memdesc.
        // With GPU SMMU mapping, this needs to be set on the SMMU memdesc.
        // So SMMU allocation should happen before memConstructCommon()
        // Eventually SMMU allocation will be part of memdescAlloc().

        //
        // There are a few cases where the heap will return an existing
        // memdesc.  Only update attributes if it is new.
        //
        // @todo attr tracking should move into heapAlloc
        //
        if (pTempMemDesc->RefCount == 1)
        {
            SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY);
            memdescSetGpuCacheAttrib(memdescGetMemDescFromGpu(pTopLevelMemDesc, pGpu), gpuCacheAttrib);
            SLI_LOOP_END;


            // An SMMU mapping will be added to FB allocations in the following cases:
            // 1. RM clients forcing SMMU mapping via flags
            //    GPU Arch verification with VPR is one such usecase.

            if (FLD_TEST_DRF(OS32, _ATTR2, _SMMU_ON_GPU, _ENABLE, pAllocData->attr2))
            {
                NV_ASSERT_FAILED("SMMU mapping allocation is not supported for ARMv7");
                rmStatus = NV_ERR_NOT_SUPPORTED;

                memdescFree(pTopLevelMemDesc);
                memdescDestroy(pTopLevelMemDesc);
                goto done;
            }
        }
    }

    rmStatus = memConstructCommon(pMemory, pAllocRequest->classNum, pAllocData->flags,
                                  pTopLevelMemDesc, pAllocData->owner, pHeap, pAllocData->attr,
                                  pAllocData->attr2, 0, pAllocData->type,
                                  pAllocData->tag, &hwResource);
    if (rmStatus != NV_OK)
    {
        memdescFree(pTopLevelMemDesc);
        memdescDestroy(pTopLevelMemDesc);

        goto done;
    }
    NV_ASSERT(pMemory->pMemDesc);
    NV_ASSERT(pMemory->pHeap);

    //
    // vGPU:
    //
    // Since vGPU does all real hardware management in the
    // host, if we are in guest OS (where IS_VIRTUAL(pGpu) is true),
    // do an RPC to the host to do the hardware update.
    //
    // XXX: This is a hack for now. No Hw resources are assumed to be used in the call.
    // The host is only requested to make an alias to the allocated heap.

    //
    // Heap alloc may allocate non-contiguous pages when it is not able to
    // find contiguous pages. Replace this field before passing to RPC.
    //
    attr = (pAllocData->attr &  DRF_SHIFTMASK(NVOS32_ATTR_PHYSICALITY)) |
           (attr             & ~DRF_SHIFTMASK(NVOS32_ATTR_PHYSICALITY));

    if (!IS_GSP_CLIENT(pGpu))
    {
        NV_RM_RPC_ALLOC_VIDMEM(pGpu,
                               hClient,
                               hParent,
                               pAllocRequest->hMemory,
                               pTopLevelMemDesc,
                               sizeOut,
                               attr,
                               attr2,
                               pAllocData->type,
                               pAllocData->flags,
                               pAllocData->height,
                               pAllocData->width,
                               pAllocData->format,
                               pAllocData->comprCovg,
                               pAllocData->zcullCovg,
                               pAllocData->alignment,
                               pAllocData->pitch,
                               pAllocData->ctagOffset,
                               rmStatus);

        if (rmStatus != NV_OK)
        {
            memDestructCommon(pMemory);
            memdescFree(pTopLevelMemDesc);
            memdescDestroy(pTopLevelMemDesc);
            pTopLevelMemDesc = NULL;
            goto done;
        }

        pMemory->bRpcAlloc = NV_TRUE;
    }

    if (RMCFG_MODULE_GPUACCT)
    {
        OBJGPU *pGpu = pMemory->pGpu;
        OBJSYS *pSys = SYS_GET_INSTANCE();
        GpuAccounting *pGpuAcct = SYS_GET_GPUACCT(pSys);
        RmClient *pClient = dynamicCast(pRsClient, RmClient);
        NvU64 fbUsage;
        NV2080_CTRL_GPU_PID_INFO_DATA pidInfoData;
        NV2080_CTRL_SMC_SUBSCRIPTION_INFO smcInfo;

        if (pGpu->getProperty(pGpu, PDB_PROP_GPU_ACCOUNTING_ON) &&
            (pMemory->pSubDevice == NULL) &&  // Skipping for subdevice memory allocations. Was this intentional?
            (pCallContext->secInfo.privLevel < RS_PRIV_LEVEL_KERNEL))
        {
            KernelMIGManager *pKernelMIGManager = GPU_GET_KERNEL_MIG_MANAGER(pGpu);
            NvBool bSmcGpuPartitioningEnabled = IS_MIG_IN_USE(pGpu);
            MIG_INSTANCE_REF partitionRef = kmigmgrMakeNoMIGReference();
            NvBool bGlobalInfo = NV_TRUE;
            smcInfo.computeInstanceId = PARTITIONID_INVALID;
            smcInfo.gpuInstanceId = PARTITIONID_INVALID;
            //
            // With SMC GPU partitioning enabled, get associated partition ref and
            // only account for partitionLocal usages
            //
            if (bSmcGpuPartitioningEnabled)
            {
                NV_CHECK_OK_OR_GOTO(rmStatus, LEVEL_ERROR,
                                    kmigmgrGetInstanceRefFromDevice(pGpu, pKernelMIGManager,
                                                                    pDevice, &partitionRef),
                                    done);
                bGlobalInfo = NV_FALSE;
            }
            portMemSet(&pidInfoData, 0, sizeof(NV2080_CTRL_GPU_PID_INFO_DATA));

            gpuFindClientInfoWithPidIterator(pGpu, pClient->ProcID,
                                             pClient->SubProcessID,
                                             classId(Memory),
                                             &pidInfoData,
                                             &smcInfo,
                                             &partitionRef,
                                             bGlobalInfo);

            // Only account for memory owned by the process.
            fbUsage = pidInfoData.vidMemUsage.memPrivate +
                pidInfoData.vidMemUsage.memSharedOwned;

            gpuacctUpdateProcPeakFbUsage(pGpuAcct, pGpu->gpuInstance,
                pClient->ProcID, pClient->SubProcessID,fbUsage);
        }
    }

    if (kbusShouldRefcountConstruct_HAL(pGpu, pKernelBus, pMemory->pMemDesc))
    {
        // No flags specified on the initial static BAR1 mapping 
        rmStatus = kbusIncreaseStaticBar1Refcount_HAL(pGpu, pKernelBus,
                       pMemory->pMemDesc, BUS_MAP_FB_FLAGS_NONE);

        if (rmStatus == NV_OK)
        {
            // nothing
        }
        else if (rmStatus == NV_ERR_NOT_SUPPORTED)
        {
            rmStatus = NV_OK;
        }
        else
        {
            if (pMemory->bRpcAlloc)
            {
                NV_STATUS status = NV_OK;
                NV_RM_RPC_FREE(pGpu, hClient, hParent,
                               pAllocRequest->hMemory, status);
                NV_ASSERT(status == NV_OK);
            }
            memDestructCommon(pMemory);
            memdescFree(pTopLevelMemDesc);
            memdescDestroy(pTopLevelMemDesc);
            pTopLevelMemDesc = NULL;
            goto done;
        }
    }

    pAllocData->size = sizeOut;
    pAllocData->offset = offsetOut;

    stdmemDumpOutputAllocParams(pAllocData);

done:
    if (pMemory->pCharge != NULL && rmStatus != NV_OK)
        memacctReleaseCharge(pMemory->pCharge);

    if (bSubheap && pTempMemDesc != NULL && rmStatus != NV_OK)
        heapRemoveRef(pHeap);

    portMemFree(pFbAllocPageFormat);
    portMemFree(pFbAllocInfo);

#if defined(NV_SUNOS)
    /* A registration attempt made inside memConstructCommon taints the
     * zeroed PMA state before this final constructor commit. */
    if (rmStatus == NV_OK && !RS_IS_COPY_CTOR(pParams))
        _vidmemMarkLocalPmaProvenance(pVideoMemory, bIsPmaAlloc);
#endif

    if (bLockAcquired)
    {
        // UNLOCK: release GPUs lock
        rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
    }

    if (bIsPmaAlloc && NV_OK != rmStatus)
    {
        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)

        if (pAllocRequest->pPmaAllocInfo[gpumgrGetSubDeviceInstanceFromGpu(pGpu)])
            vidmemPmaFree(pGpu, vidmemGetHeap(pGpu, pDevice, NV_FALSE, NV_FALSE),
                          pAllocRequest->pPmaAllocInfo[gpumgrGetSubDeviceInstanceFromGpu(pGpu)], 0);
        SLI_LOOP_END;
    }

    return rmStatus;
}

/* SPDX-License-Identifier: MIT */
#if defined(NV_SUNOS)
typedef struct nv_fb_retire {
    struct nv_fb_retire *next;
    RsResourceRef *ref;
    NvBool localOnly, remoteDone, localDetached, hadHw, hwDone;
    NvU32 provenance;
} NV_FB_RETIRE;
static volatile NvU32 nvFbRetireCount;
static NV_FB_RETIRE *_vidmemRetireRecord(Memory *memory)
{
    nv_priv_t *device = NV_GET_NV_PRIV(NV_GET_NV_STATE(memory->pGpu));
    NV_FB_RETIRE *record;
    if (device == NULL) return NULL;
    for (record = device->fb_retire; record != NULL; record = record->next)
        if (record->ref == RES_GET_REF(memory)) return record;
    return NULL;
}

NV_STATUS vidmemRegistrationBeginChecked(Memory *memory)
{
    VideoMemory *video = dynamicCast(memory, VideoMemory);
    MEMORY_DESCRIPTOR *m;
    PMA_ALLOC_INFO *pma;
    RsResourceRef *ref;
    OBJGPU *gpu;

    if (video == NULL || (m = memory->pMemDesc) == NULL ||
        (pma = m->pPmaAllocInfo) == NULL)
        return NV_OK;
    gpu = memory->pGpu;
    ref = RES_GET_REF(memory);
    if (!rmapiLockIsWriteOwner() || gpu == NULL ||
        (!rmGpuLockIsOwner() && !rmDeviceGpuLockIsOwner(gpu->gpuInstance)))
        return NV_ERR_INVALID_LOCK_STATE;
    if (_vidmemRetireRecord(memory) != NULL)
        return NV_ERR_STATE_IN_USE;
    if (ref == NULL || ref->pParentRef == NULL ||
        (pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_UNKNOWN &&
         pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL))
        return NV_ERR_STATE_IN_USE;
    pma->sunosFbOwnerClient = ref->pClient->hClient;
    pma->sunosFbOwnerParent = ref->pParentRef->hResource;
    pma->sunosFbOwnerMemory = ref->hResource;
    /* This is deliberately set before the RPC and never rolled back. */
    pma->sunosFbRemoteState = NV_PMA_SUNOS_FB_REMOTE_UNCERTAIN;
    return NV_OK;
}

void vidmemRegistrationCompleteChecked(Memory *memory, NV_STATUS status)
{
    MEMORY_DESCRIPTOR *m = memory->pMemDesc;
    PMA_ALLOC_INFO *pma;
    RsResourceRef *ref = RES_GET_REF(memory);

    if (status != NV_OK || m == NULL || (pma = m->pPmaAllocInfo) == NULL ||
        ref == NULL || ref->pParentRef == NULL)
        return;
    if (pma->sunosFbRemoteState == NV_PMA_SUNOS_FB_REMOTE_UNCERTAIN &&
        pma->sunosFbOwnerClient == ref->pClient->hClient &&
        pma->sunosFbOwnerParent == ref->pParentRef->hResource &&
        pma->sunosFbOwnerMemory == ref->hResource)
        pma->sunosFbRemoteState = NV_PMA_SUNOS_FB_REMOTE_REGISTERED;
}

NvBool vidmemRetirePendingChecked(void)
{
    return portAtomicOrU32(&nvFbRetireCount, 0) != 0;
}

/*
 * Release one wrapper from a local PMA-backed FB allocation without
 * retiring the shared pages.  NVKMS intentionally allocates a class-0040
 * surface, duplicates it, binds a ContextDma child to the duplicate, and
 * then frees the original handle.  The final-retirement path must not treat
 * that original-handle free as the last owner of the backing allocation.
 *
 * This path is deliberately narrower than ordinary Memory destruction. It
 * admits only one exact local-PMA duplicate group and validates every wrapper
 * and reference count. A status-returning detach unlinks first, then transfers
 * local PMA ownership to the surviving wrapper without another failure point.
 */
static NV_STATUS
_vidmemPrepareSharedLocalWrapperFreeChecked
(
    RsResourceRef *ref,
    VideoMemory   *video,
    NvBool         release
)
{
    Memory *memory = staticCast(video, Memory);
    MEMORY_DESCRIPTOR *m = memory->pMemDesc;
    PMA_ALLOC_INFO *pma = m != NULL ? m->pPmaAllocInfo : NULL;
    OBJGPU *gpu = memory->pGpu;
    Memory *wrapper, *successor = NULL, *descriptorOwner = NULL;
    NvBool contextDmaShape, rollbackShape;
    NvU32 wrappers = 0, descriptorOwners = 0, pmaOwners = 0;
    NV_STATUS status;

    /* The diagnostic below dereferences the client.  Reject malformed
     * Resource Server state before entering the numbered predicate set. */
    if (ref == NULL || ref->pClient == NULL)
        return NV_ERR_NOT_SUPPORTED;
#define VIDMEM_DUP_REJECT(_id, _condition)                                 \
    do {                                                                   \
        if (_condition)                                                    \
        {                                                                  \
            NV_PRINTF(LEVEL_ERROR,                                         \
                "RTX615_VIDMEM_DUP V14 reject=%u client=0x%x "           \
                "resource=0x%x release=%u ref=%u dup=%u child=%u "       \
                "pmaref=%u remote=%u\n",                                \
                (_id), ref->pClient->hClient, ref->hResource, release,     \
                m != NULL ? m->RefCount : 0,                              \
                m != NULL ? m->DupCount : 0,                              \
                m != NULL ? m->childDescriptorCnt : 0,                    \
                pma != NULL ? pma->refCount : 0,                           \
                pma != NULL ? pma->sunosFbRemoteState : 0);                \
            return NV_ERR_NOT_SUPPORTED;                                   \
        }                                                                  \
    } while (0)

    VIDMEM_DUP_REJECT(41, gpu == NULL || m == NULL || pma == NULL ||
        ref != RES_GET_REF(memory) || memory->pDevice == NULL ||
        memory->pSubDevice != NULL ||
        memory->HeapOwner == NVOS32_BLOCK_TYPE_FREE);
    VIDMEM_DUP_REJECT(42, m->pGpu != gpu ||
        m->_addressSpace != ADDR_FBMEM || m->Allocated != 0 ||
        m->_pParentDescriptor != NULL || m->_pIommuMappings != NULL ||
        m->_subDeviceAllocCount != 1 || memdescIsSubMemoryMemDesc(m) ||
        memdescHasSubDeviceMemDescs(m) || memdescIsCarveoutMemory(m) ||
        memdescGetMemData(m) != NULL ||
        m->_pMemDataReleaseCallback != NULL ||
        memdescGetDestroyCallbackList(m) != NULL ||
        m->_pInternalMapping != NULL || m->_pStandbyBuffer != NULL ||
        m->bDeferredFree || m->pHeap == NULL ||
        m->pHeap->pPmaObject == NULL || memory->pHeap != m->pHeap ||
        memdescGetCustomHeap(m) != MEMDESC_CUSTOM_HEAP_NONE ||
        memdescGetFlag(m, MEMDESC_FLAGS_GUEST_ALLOCATED) ||
        memdescGetFlag(m, MEMDESC_FLAGS_PEER_IO_MEM) ||
        memdescGetFlag(m, MEMDESC_FLAGS_ALLOC_FROM_SCANOUT_CARVEOUT));
    contextDmaShape = m->DupCount == 2 && m->RefCount == 3 &&
        m->childDescriptorCnt == 1 && pma->refCount == 2;
    rollbackShape = m->DupCount == 2 && m->RefCount == 2 &&
        m->childDescriptorCnt == 0 && pma->refCount == 2 &&
        !memory->isMemDescOwner;
    VIDMEM_DUP_REJECT(43, (!contextDmaShape && !rollbackShape) ||
        pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL ||
        osIsRaisedIRQL());
    VIDMEM_DUP_REJECT(44, memory->KernelVAddr != NvP64_NULL ||
        kbusShouldRefcountConstruct_HAL(gpu, GPU_GET_KERNEL_BUS(gpu), m));
    VIDMEM_DUP_REJECT(45, listCount(&ref->cpuMappings) != 0 ||
        listCount(&ref->backRefs) != 0 ||
        multimapCountItems(&ref->childRefMap) != 0 ||
        multimapCountItems(&ref->depRefMap) != 0 ||
        multimapCountItems(&ref->depBackRefMap) != 0 ||
        listCount(&ref->interBackRefsMappable) != 0 ||
        listCount(&ref->interBackRefsContext) != 0 ||
        mapCount(&ref->interMappingContextMap) != 0);

    wrapper = memory;
    do
    {
        RsResourceRef *wrapperRef;
        NODE *node = NULL;

        VIDMEM_DUP_REJECT(46, wrapper == NULL ||
            ++wrappers > m->DupCount || wrapper->pMemDesc != m ||
            wrapper->pGpu != gpu || wrapper->pDevice != memory->pDevice ||
            wrapper->pSubDevice != NULL || wrapper->pHeap != memory->pHeap ||
            wrapper->HeapOwner != memory->HeapOwner ||
            wrapper->pCharge != memory->pCharge ||
            wrapper->Length != memory->Length ||
            wrapper->categoryClassId != NV01_MEMORY_LOCAL_USER ||
            wrapper->KernelVAddr != NvP64_NULL ||
            wrapper->KernelMapPriv != NvP64_NULL ||
            wrapper->vgpuNsIntr.isSemaMemValidationEnabled ||
            !wrapper->bConstructed || wrapper->bRpcAlloc ||
            wrapper->bRegisteredWithGsp ||
            staticCast(wrapper, RmResource)->bRpcFree ||
            wrapper->dupListItem.pNext == NULL ||
            wrapper->dupListItem.pPrev == NULL ||
            wrapper->dupListItem.pNext->dupListItem.pPrev != wrapper ||
            wrapper->dupListItem.pPrev->dupListItem.pNext != wrapper);
        wrapperRef = RES_GET_REF(wrapper);
        VIDMEM_DUP_REJECT(47, wrapperRef == NULL ||
            wrapperRef->pResource != staticCast(wrapper, RsResource) ||
            wrapperRef->pParentRef == NULL ||
            dynamicCast(wrapper, VideoMemory) == NULL ||
            wrapperRef->pClient != ref->pClient ||
            wrapperRef->externalClassId != NV01_MEMORY_LOCAL_USER ||
            wrapperRef->internalClassId != classId(VideoMemory) ||
            wrapperRef->pParentRef != RES_GET_REF(wrapper->pDevice) ||
            GPU_RES_GET_GPU(wrapper->pDevice) != gpu ||
            _vidmemRetireRecord(wrapper) != NULL);
        status = btreeSearch(wrapper->Node.keyStart, &node,
                             wrapper->pDevice->DevMemoryTable);
        VIDMEM_DUP_REJECT(48, status != NV_OK || node != &wrapper->Node ||
            wrapper->Node.keyStart != wrapperRef->hResource ||
            wrapper->Node.keyEnd != wrapperRef->hResource ||
            wrapper->Node.Data != wrapper);
        if (wrapper->isMemDescOwner)
        {
            descriptorOwners++;
            descriptorOwner = wrapper;
            VIDMEM_DUP_REJECT(49, wrapper->RefCount != 1);
        }
        else
            VIDMEM_DUP_REJECT(50, wrapper->RefCount != 0);
        if (pma->sunosFbOwnerClient == wrapperRef->pClient->hClient &&
            pma->sunosFbOwnerParent == wrapperRef->pParentRef->hResource &&
            pma->sunosFbOwnerMemory == wrapperRef->hResource)
            pmaOwners++;
        if (successor == NULL && wrapper != memory)
            successor = wrapper;
        wrapper = wrapper->dupListItem.pNext;
    } while (wrapper != memory);

    VIDMEM_DUP_REJECT(51, wrappers != m->DupCount ||
        descriptorOwners != 1 || pmaOwners != 1 ||
        descriptorOwner == NULL ||
        pma->sunosFbOwnerClient !=
            RES_GET_REF(descriptorOwner)->pClient->hClient ||
        pma->sunosFbOwnerParent !=
            RES_GET_REF(descriptorOwner)->pParentRef->hResource ||
        pma->sunosFbOwnerMemory != RES_GET_REF(descriptorOwner)->hResource ||
        successor == NULL || successor == memory);
    VIDMEM_DUP_REJECT(54, contextDmaShape ?
        memValidateLocalFbWrapperChildChecked(memory, successor) != NV_OK :
        memValidateLocalFbWrapperRollbackChecked(memory, successor) != NV_OK);
    if (memory->pHwResource != NULL)
    {
        MemoryManager *memoryManager = GPU_GET_MEMORY_MANAGER(gpu);
        NvU32 hwResId = memory->pHwResource->hwResId;

        VIDMEM_DUP_REJECT(52,
            successor->pHwResource != memory->pHwResource ||
            memory->pHwResource->refCount != m->DupCount ||
            memory->pHwResource->isVgpuHostAllocated ||
            memory->pHwResource->comprCovg != 0 ||
            memory->pHwResource->ctagOffset != 0 ||
            hwResId != FB_HWRESID_CTAGID_NUM_FERMI(
                FB_HWRESID_CTAGID_VAL_FERMI(-1)) ||
            memdescGetHwResId(m) != hwResId ||
            !memmgrIsScrubOnFreeEnabled(memoryManager) ||
            (pma->flags & PMA_ALLOCATE_NO_ZERO) != 0 ||
            !memmgrIsKind_HAL(memoryManager, FB_IS_KIND_ZBC,
                              memdescGetPteKind(m)) ||
            FLD_TEST_DRF(OS32, _ATTR2, _ZBC_SKIP_ZBCREFCOUNT, _YES,
                         memory->pHwResource->attr2));
    }
    else
        VIDMEM_DUP_REJECT(53, successor->pHwResource != NULL);

    NV_PRINTF(LEVEL_ERROR,
        "RTX615_VIDMEM_DUP V14 wrapper client=0x%x resource=0x%x "
        "owner=%u successor=0x%x release=%u ref=%u dup=%u child=%u "
        "pmaref=%u hwref=%u\n",
        ref->pClient->hClient, ref->hResource,
        descriptorOwner == memory, RES_GET_HANDLE(successor), release,
        m->RefCount, m->DupCount, m->childDescriptorCnt, pma->refCount,
        memory->pHwResource != NULL ? memory->pHwResource->refCount : 0);

    /* Both RM free prologues are validation-only. The status-returning detach
     * commits only after resservSwapTlsCallContext succeeds. */
    return memDetachLocalFbWrapperChecked(memory, NV_FALSE);
#undef VIDMEM_DUP_REJECT
}

NV_STATUS vidmemCheckUseRetireChecked(RsResourceRef *ref)
{
    VideoMemory *video;
    if (ref == NULL || ref->pResource == NULL) return NV_OK;
    video = dynamicCast(ref->pResource, VideoMemory);
    if (video == NULL) return NV_OK;
    if (!rmapiLockIsOwner()) return NV_ERR_INVALID_LOCK_STATE;
    return _vidmemRetireRecord(staticCast(video, Memory)) != NULL ?
           NV_ERR_STATE_IN_USE : NV_OK;
}
NV_STATUS vidmemPrepareFreeRetireChecked(RsResourceRef *ref, NvBool release)
{
    VideoMemory *video = dynamicCast(ref->pResource, VideoMemory);
    Memory *memory;
    MEMORY_DESCRIPTOR *m;
    PMA_ALLOC_INFO *pma;
    OBJGPU *gpu;
    nv_priv_t *device;
    NV_FB_RETIRE *record;
    NODE *node = NULL;
    NV_STATUS status;
    FB_ALLOC_INFO zbcInfo;
    FB_ALLOC_PAGE_FORMAT zbcFormat;
#define VIDMEM_REJECT(_id, _condition)                                      \
    do {                                                                   \
        if (_condition)                                                    \
        {                                                                  \
            NV_PRINTF(LEVEL_ERROR,                                         \
                "RTX615_CLEANUP32 V10 reject=%u client=0x%x resource=0x%x " \
                "class=0x%x release=%u\n",                               \
                (_id), ref->pClient->hClient, ref->hResource,              \
                ref->externalClassId, release);                            \
            return NV_ERR_NOT_SUPPORTED;                                   \
        }                                                                  \
    } while (0)
    if (video == NULL) return NV_OK;
    memory = staticCast(video, Memory); gpu = memory->pGpu;
    if (gpu == NULL || !IsTU102(gpu) || IS_VIRTUAL(gpu) || !IS_GSP_CLIENT(gpu)) return NV_OK;
    if (!rmapiLockIsWriteOwner() || (!rmGpuLockIsOwner() &&
        !rmDeviceGpuLockIsOwner(gpu->gpuInstance))) return NV_ERR_INVALID_LOCK_STATE;
    device = NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu)); m = memory->pMemDesc;
    pma = m != NULL ? m->pPmaAllocInfo : NULL;
    /* Diagnostic-only decomposition of the existing fail-closed predicate.
     * IDs follow the original expression order and change no admission. */
    VIDMEM_REJECT(1, device == NULL);
    VIDMEM_REJECT(2, gpuIsCCFeatureEnabled(gpu));
    VIDMEM_REJECT(3, IsSLIEnabled(gpu));
    VIDMEM_REJECT(4, gpumgrGetBcEnabledStatus(gpu));
    VIDMEM_REJECT(5, gpu->pGpuArch->bGpuArchIsZeroFb);
    VIDMEM_REJECT(6, m == NULL);
    VIDMEM_REJECT(7, m->_addressSpace != ADDR_FBMEM);
    VIDMEM_REJECT(8, m->Allocated != 0);
    if (m->DupCount > 1)
        return _vidmemPrepareSharedLocalWrapperFreeChecked(ref, video,
                                                           release);
    if (m->RefCount != 1)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CACHE47 V13 client=0x%x resource=0x%x memref=%u "
            "dup=%u childdesc=%u parent=%u\n",
            ref->pClient->hClient, ref->hResource, m->RefCount,
            m->DupCount, m->childDescriptorCnt,
            m->_pParentDescriptor != NULL);
    VIDMEM_REJECT(9, m->RefCount != 1);
    VIDMEM_REJECT(10, m->childDescriptorCnt != 0);
    VIDMEM_REJECT(11, m->_pParentDescriptor != NULL);
    VIDMEM_REJECT(12, m->_pIommuMappings != NULL);
    VIDMEM_REJECT(13, m->_subDeviceAllocCount != 1);
    VIDMEM_REJECT(14, memdescHasSubDeviceMemDescs(m));
    VIDMEM_REJECT(15, memdescGetMemData(m) != NULL);
    VIDMEM_REJECT(16, m->_pMemDataReleaseCallback != NULL);
    VIDMEM_REJECT(17, memdescGetDestroyCallbackList(m) != NULL);
    VIDMEM_REJECT(18, m->_pInternalMapping != NULL);
    VIDMEM_REJECT(19, m->_pStandbyBuffer != NULL);
    VIDMEM_REJECT(20, m->bDeferredFree);
    VIDMEM_REJECT(21, pma == NULL);
    VIDMEM_REJECT(22, pma->refCount != 1);
    VIDMEM_REJECT(23, memory->pDevice == NULL);
    VIDMEM_REJECT(24, m->pHeap == NULL);
    VIDMEM_REJECT(25, m->pHeap->pPmaObject == NULL);
    VIDMEM_REJECT(26, memory->pHeap != m->pHeap);
    VIDMEM_REJECT(27, memory->HeapOwner == NVOS32_BLOCK_TYPE_FREE);
    VIDMEM_REJECT(28, memdescGetCustomHeap(m) != MEMDESC_CUSTOM_HEAP_NONE);
    if (memory->pHwResource != NULL)
    {
        MemoryManager *memoryManager = GPU_GET_MEMORY_MANAGER(gpu);
        NvU32 kind = memdescGetPteKind(m);
        NvU32 hwResId = memory->pHwResource->hwResId;
        NvU32 ctagId = FB_HWRESID_CTAGID_VAL_FERMI(hwResId);

        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CLEANUP33 V12 hwref=%u host=%u attr=0x%x attr2=0x%x "
            "compr=0x%x ctag=0x%x hwres=0x%x deschw=0x%x ctagid=0x%x "
            "canonical=%u kind=0x%x zbc=%u zbcskip=%u scrub=%u "
            "client=0x%x resource=0x%x release=%u\n",
            memory->pHwResource->refCount,
            memory->pHwResource->isVgpuHostAllocated,
            memory->pHwResource->attr, memory->pHwResource->attr2,
            memory->pHwResource->comprCovg,
            memory->pHwResource->ctagOffset, hwResId,
            memdescGetHwResId(m), ctagId,
            ctagId == FB_HWRESID_CTAGID_VAL_FERMI(-1), kind,
            memmgrIsKind_HAL(memoryManager, FB_IS_KIND_ZBC, kind),
            FLD_TEST_DRF(OS32, _ATTR2, _ZBC_SKIP_ZBCREFCOUNT, _YES,
                         memory->pHwResource->attr2),
            memmgrIsScrubOnFreeEnabled(memoryManager),
            ref->pClient->hClient, ref->hResource, release);
    }
    if (memory->pHwResource != NULL)
    {
        MemoryManager *memoryManager = GPU_GET_MEMORY_MANAGER(gpu);
        NvU32 hwResId = memory->pHwResource->hwResId;

        VIDMEM_REJECT(29, memory->pHwResource->refCount != 1 ||
            memory->pHwResource->isVgpuHostAllocated ||
            memory->pHwResource->comprCovg != 0 ||
            memory->pHwResource->ctagOffset != 0 ||
            hwResId != FB_HWRESID_CTAGID_NUM_FERMI(
                FB_HWRESID_CTAGID_VAL_FERMI(-1)) ||
            memdescGetHwResId(m) != hwResId ||
            memory->bRegisteredWithGsp ||
            !memmgrIsScrubOnFreeEnabled(memoryManager) ||
            (pma->flags & PMA_ALLOCATE_NO_ZERO) != 0 ||
            !memmgrIsKind_HAL(memoryManager, FB_IS_KIND_ZBC,
                              memdescGetPteKind(m)) ||
            FLD_TEST_DRF(OS32, _ATTR2, _ZBC_SKIP_ZBCREFCOUNT, _YES,
                         memory->pHwResource->attr2));
    }
    VIDMEM_REJECT(30, memory->KernelVAddr != NvP64_NULL);
    VIDMEM_REJECT(31, memory->RefCount != 1);
    VIDMEM_REJECT(32,
        kbusShouldRefcountConstruct_HAL(gpu, GPU_GET_KERNEL_BUS(gpu), m));
    VIDMEM_REJECT(33, listCount(&ref->cpuMappings) != 0);
    VIDMEM_REJECT(34, listCount(&ref->backRefs) != 0);
    VIDMEM_REJECT(35, multimapCountItems(&ref->childRefMap) != 0);
    VIDMEM_REJECT(36, multimapCountItems(&ref->depRefMap) != 0);
    VIDMEM_REJECT(37, multimapCountItems(&ref->depBackRefMap) != 0);
    VIDMEM_REJECT(38, listCount(&ref->interBackRefsMappable) != 0);
    VIDMEM_REJECT(39, listCount(&ref->interBackRefsContext) != 0);
    VIDMEM_REJECT(40, mapCount(&ref->interMappingContextMap) != 0);
    record = _vidmemRetireRecord(memory);
    if (record != NULL && record->localDetached)
    {
        /* A prior release prologue may have committed metadata detach before
         * a later TLS installation failed.  Admit only that exact retained
         * retirement transaction; the resource must no longer be visible in
         * the device table and every completed phase must agree with it. */
        status = btreeSearch(memory->Node.keyStart, &node,
                             memory->pDevice->DevMemoryTable);
        if (status == NV_OK || node == &memory->Node ||
            memory->bConstructed || m->DupCount != 0 ||
            memory->dupListItem.pNext != NULL ||
            memory->dupListItem.pPrev != NULL ||
            memory->pHwResource != NULL ||
            (record->hadHw && !record->hwDone) ||
            (!record->localOnly && !record->remoteDone) ||
            (record->localOnly &&
             (record->provenance != NV_PMA_SUNOS_FB_REMOTE_LOCAL ||
              pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL)) ||
            (!record->localOnly &&
             (record->provenance != NV_PMA_SUNOS_FB_REMOTE_RELEASED ||
              pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_RELEASED ||
              memory->bRegisteredWithGsp)))
            return NV_ERR_NOT_SUPPORTED;
    }
    else
    {
        status = btreeSearch(memory->Node.keyStart, &node,
                             memory->pDevice->DevMemoryTable);
        if (status != NV_OK || node != &memory->Node ||
            memory->Node.keyStart != ref->hResource ||
            memory->Node.keyEnd != ref->hResource ||
            memory->Node.Data != memory)
        {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CLEANUP32 V11 btree status=0x%x node=%u start=%u "
                "end=%u data=%u client=0x%x resource=0x%x release=%u\n",
                status, node == &memory->Node,
                memory->Node.keyStart == ref->hResource,
                memory->Node.keyEnd == ref->hResource,
                memory->Node.Data == memory, ref->pClient->hClient,
                ref->hResource, release);
            return NV_ERR_NOT_SUPPORTED;
        }
    }
#undef VIDMEM_REJECT
    if (!ref->pClient->bDisabled)
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_ACTIVE_FREE A03 vidmem client=0x%x resource=0x%x\n",
            ref->pClient->hClient, ref->hResource);
    if (record == NULL) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_FB_FREE_DIAG F00 client=0x%x resource=0x%x "
            "constructed=%u registered=%u rpcalloc=%u dup=%u selfnext=%u "
            "selfprev=%u\n",
            ref->pClient->hClient, ref->hResource, memory->bConstructed,
            memory->bRegisteredWithGsp, memory->bRpcAlloc, m->DupCount,
            memory->dupListItem.pNext == memory,
            memory->dupListItem.pPrev == memory);
        if (!memory->bConstructed || memory->bRpcAlloc ||
            staticCast(memory, RmResource)->bRpcFree ||
            m->DupCount != 1 || memory->dupListItem.pNext != memory ||
            memory->dupListItem.pPrev != memory) return NV_ERR_NOT_SUPPORTED;
        if (memory->bRegisteredWithGsp) {
            if (pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_REGISTERED ||
                pma->sunosFbOwnerClient != ref->pClient->hClient ||
                pma->sunosFbOwnerParent != ref->pParentRef->hResource ||
                pma->sunosFbOwnerMemory != ref->hResource)
                return NV_ERR_NOT_SUPPORTED;
        } else {
            if (pma->sunosFbRemoteState != NV_PMA_SUNOS_FB_REMOTE_LOCAL ||
                pma->sunosFbOwnerClient != ref->pClient->hClient ||
                pma->sunosFbOwnerParent != ref->pParentRef->hResource ||
                pma->sunosFbOwnerMemory != ref->hResource ||
                ref->externalClassId != NV01_MEMORY_LOCAL_USER ||
                ref->internalClassId != classId(VideoMemory) ||
                memory->categoryClassId != NV01_MEMORY_LOCAL_USER ||
                memory->pDevice == NULL || memory->pSubDevice != NULL ||
                ref->pParentRef != RES_GET_REF(memory->pDevice) ||
                GPU_RES_GET_GPU(memory->pDevice) != gpu)
                return NV_ERR_NOT_SUPPORTED;
        }
        record = portMemAllocNonPaged(sizeof(*record));
        if (record == NULL) return NV_ERR_NO_MEMORY;
        portMemSet(record, 0, sizeof(*record)); record->ref = ref;
        record->localOnly = !memory->bRegisteredWithGsp;
        record->hadHw = memory->pHwResource != NULL;
        record->provenance = pma->sunosFbRemoteState;
        record->next = device->fb_retire; device->fb_retire = record;
        portAtomicIncrementU32(&nvFbRetireCount);
    }
    if (record->localOnly && !record->localDetached) {
        /* Recheck exclusion on each retry until metadata detach commits. */
        status = kchannelAdmitVaRetireChecked(ref->pClient, gpu, NULL);
        if (status != NV_OK) return status;
    }
    if (!record->localOnly && !record->remoteDone) {
        status = kchannelAdmitVaRetireChecked(ref->pClient, gpu, NULL);
        if (status != NV_OK) return status;
        NV_RM_RPC_FREE(gpu, ref->pClient->hClient, ref->pParentRef->hResource,
                       ref->hResource, status);
        if (status != NV_OK)
            return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
        record->remoteDone = NV_TRUE;
        pma->sunosFbRemoteState = NV_PMA_SUNOS_FB_REMOTE_RELEASED;
        record->provenance = NV_PMA_SUNOS_FB_REMOTE_RELEASED;
        memory->bRegisteredWithGsp = NV_FALSE;
        staticCast(memory, RmResource)->bRpcFree = NV_FALSE;
    }
    if (record->hadHw && !record->hwDone)
    {
        if (memory->pHwResource == NULL)
            return NV_ERR_INVALID_STATE;
        portMemSet(&zbcInfo, 0, sizeof(zbcInfo));
        portMemSet(&zbcFormat, 0, sizeof(zbcFormat));
        zbcInfo.pageFormat = &zbcFormat;
        zbcFormat.type = memory->Type;
        zbcFormat.attr = memory->pHwResource->attr;
        zbcFormat.attr2 = memory->pHwResource->attr2;
        zbcInfo.hwResId = memory->pHwResource->hwResId;
        zbcInfo.size = memory->Length;
        zbcInfo.format = memdescGetPteKind(m);
        zbcInfo.hClient = ref->pClient->hClient;
        zbcInfo.hDevice = RES_GET_HANDLE(memory->pDevice);
        status = memmgrReleaseZbcSurfaceChecked_GM107(
            gpu, GPU_GET_MEMORY_MANAGER(gpu), &zbcInfo, release);
        if (status != NV_OK)
            return status;
        if (release)
        {
            portMemFree(memory->pHwResource);
            memory->pHwResource = NULL;
            record->hwDone = NV_TRUE;
        }
    }
    if (release && !record->localDetached) {
        /* Checked metadata detach returns actual btree failure. It cannot
         * free PMA pages or drop the descriptor needed for retry here. */
        status = memDetachFbMetadataChecked(memory);
        if (status != NV_OK) return status;
        record->localDetached = NV_TRUE;
    }
    return NV_OK;
}
static void _vidmemFinishRetireChecked(VideoMemory *video)
{
    Memory *memory = staticCast(video, Memory);
    nv_priv_t *device = NV_GET_NV_PRIV(NV_GET_NV_STATE(memory->pGpu));
    NV_FB_RETIRE **link, *record;
    if (device == NULL) return;
    for (link = &device->fb_retire; *link != NULL; link = &(*link)->next)
        if ((*link)->ref == RES_GET_REF(video)) break;
    record = *link;
    if (record != NULL) {
        NV_ASSERT((record->localOnly || record->remoteDone) &&
                  (!record->hadHw || record->hwDone) &&
                  record->localDetached &&
                  ((record->localOnly &&
                    record->provenance == NV_PMA_SUNOS_FB_REMOTE_LOCAL) ||
                   (record->remoteDone &&
                    record->provenance == NV_PMA_SUNOS_FB_REMOTE_RELEASED)));
        *link = record->next; portMemFree(record);
        portAtomicDecrementU32(&nvFbRetireCount);
    }
}
#endif

void
vidmemDestruct_IMPL
(
    VideoMemory        *pVideoMemory
)
{
    Memory             *pMemory        = staticCast(pVideoMemory, Memory);
    OBJGPU             *pGpu           = pMemory->pGpu;
    MEMORY_DESCRIPTOR  *pMemDesc       = pMemory->pMemDesc;
    MEMDESC_CUSTOM_HEAP customHeap;
    KernelBus          *pKernelBus      = GPU_GET_KERNEL_BUS(pGpu);
#if defined(NV_SUNOS)
    NV_STATUS           fbRetireStatus  = NV_ERR_NOT_SUPPORTED;
#endif

    // Free any association of the memory with existing third-party p2p object
    CliUnregisterMemoryFromThirdPartyP2P(pMemory);

    memacctReleaseCharge(pMemory->pCharge);
    memDestructCommon(pMemory);

    if (kbusShouldRefcountConstruct_HAL(pGpu, pKernelBus, pMemDesc))
    {
        //
        // static BAR1: memory must be released from the static BAR1 mapping
        // to restore the static BAR1 mapping to a default state since it can
        // immediately be allocated by UVM after PMA free
        //
        (void)kbusDecreaseStaticBar1Refcount_HAL(pGpu,
                    pKernelBus, pMemDesc,
                    NULL);
    }

    // free the video memory based on how it was alloced ... a non-zero
    // heapOwner indicates it was heapAlloc-ed.
    customHeap = memdescGetCustomHeap(pMemDesc);
    if (customHeap == MEMDESC_CUSTOM_HEAP_NONE)
    {
        MemoryManager      *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
        NvHandle            hClient        = RES_GET_CLIENT_HANDLE(pVideoMemory);
        NvHandle            hParent        = RES_GET_PARENT_HANDLE(pVideoMemory);
        NvU32               heapOwner      = pMemory->HeapOwner;
        NV_STATUS           status;

        NV_PRINTF(LEVEL_INFO, "Function: FREE\n");
        NV_PRINTF(LEVEL_INFO, "   Owner: 0x%x\n", heapOwner);
        NV_PRINTF(LEVEL_INFO, " hMemory: 0x%x\n", RES_GET_HANDLE(pVideoMemory));

        //
        // memHandle (and the block's size/type) is returned, but not
        // needed ... the caller already has the correct handle to pass
        // to memDestructCommon
        //
        if (gpumgrGetBcEnabledStatus(pGpu) &&
            (memdescGetAddressSpace(memdescGetMemDescFromGpu(pMemDesc, pGpu)) == ADDR_FBMEM))
        {
            MEMORY_DESCRIPTOR *pNextMemDesc = NULL, *pSubdevMemDesc = NULL;
            pSubdevMemDesc = pMemDesc->_pNext;

            NV_ASSERT(pMemDesc->_subDeviceAllocCount > 1);
            NV_ASSERT(!IS_MIG_IN_USE(pGpu));

            SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY);
            if (pSubdevMemDesc == NULL)
            {
                NV_ASSERT(0);
                SLI_LOOP_BREAK;
            }
            // Unlink per-gpu memdesc for SLI client allocations before freeing heap
            pNextMemDesc = pSubdevMemDesc->_pNext;

            status = memmgrFree(pGpu,
                                pMemoryManager,
                                pSubdevMemDesc->pHeap,
                                hClient,
                                hParent, // device or subdevice
                                0,
                                heapOwner,
                                pSubdevMemDesc);
            NV_ASSERT(status == NV_OK);

            pSubdevMemDesc = pNextMemDesc;
            SLI_LOOP_END;

            memdescFree(pMemDesc);
            memdescDestroy(pMemDesc);
        }
        else
        {
            Heap *pHeap = pMemDesc->pHeap;

            NV_ASSERT(pMemDesc->_subDeviceAllocCount == 1);
            status = memmgrFree(pGpu,
                                pMemoryManager,
                                pHeap,
                                hClient,
                                hParent, // device or subdevice
                                0,
                                heapOwner,
                                pMemDesc);
            NV_ASSERT(status == NV_OK);
#if defined(NV_SUNOS)
            fbRetireStatus = status;
#endif

        }
    }
    else if (customHeap == MEMDESC_CUSTOM_HEAP_SCANOUT_CARVEOUT)
    {
        MemoryManager      *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
        memmgrFreeFromScanoutCarveoutRegion(pGpu, pMemoryManager, pMemDesc);
    }
#if defined(NV_SUNOS)
    if (fbRetireStatus == NV_OK)
        _vidmemFinishRetireChecked(pVideoMemory);
#endif
}

NV_STATUS
vidmemAllocResources
(
    OBJGPU                      *pGpu,
    MemoryManager               *pMemoryManager,
    MEMORY_ALLOCATION_REQUEST   *pAllocRequest,
    FB_ALLOC_INFO               *pFbAllocInfo,
    Heap                        *pHeap
)
{
    NV_STATUS                    status               = NV_OK;
    KernelMemorySystem          *pKernelMemorySystem  = GPU_GET_KERNEL_MEMORY_SYSTEM(pGpu);
    NV_MEMORY_ALLOCATION_PARAMS *pVidHeapAlloc        = pAllocRequest->pUserParams;
    NvU64                        requestedSize        = pVidHeapAlloc->size;
    HWRESOURCE_INFO             *pHwResource          = NULL;
    MEMORY_DESCRIPTOR           *pMemDesc             = NULL;
    NvBool                       bAllocedMemDesc      = NV_FALSE;
    NvBool                       bAllocedMemory       = NV_FALSE;
    NvBool                       bNoncontigAllowed    = NV_FALSE;
    NvBool                       bNoncontigAllocation = NV_FALSE;
    NvHandle                     hVASpace             = pVidHeapAlloc->hVASpace;
    NvBool                       bIsPmaOwned          = NV_FALSE;
    NvU32                        subdeviceInst        = gpumgrGetSubDeviceInstanceFromGpu(pGpu);
    NvBool                       bContig              = NV_TRUE;

    const MEMORY_SYSTEM_STATIC_CONFIG *pMemorySystemConfig =
        kmemsysGetStaticConfig(pGpu, pKernelMemorySystem);

    // Most vidmem allocations external to RM get routed to PMA.
    bIsPmaOwned = (pAllocRequest->pPmaAllocInfo[subdeviceInst] != NULL);

    // check if pMemorySystemConfig is not yet initialized on Offload client.
    if (pMemorySystemConfig == NULL)
    {
        status = NV_ERR_INVALID_STATE;
        NV_ASSERT(0);
        goto failed;
    }

    if (pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_VIRTUAL_ONLY)
    {
        NV_PRINTF(LEVEL_WARNING,
                  "Virtual-only flag used with physical allocation\n");
        status = NV_ERR_INVALID_ARGUMENT;
        goto failed;
    }
    //
    // In NUMA systems, the memory allocation comes from kernel
    // and kernel doesn't support fixed address allocation.
    //
    if ((pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE) &&
        bIsPmaOwned &&
        osNumaOnliningEnabled(pGpu->pOsGpuInfo))
    {
        NV_PRINTF(LEVEL_WARNING,
                  "NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE for PMA cannot be "
                  "accommodated for NUMA systems\n");
        status = NV_ERR_INVALID_ARGUMENT;
        goto failed;
    }
    if (FLD_TEST_DRF(OS32, _ATTR2, _32BIT_POINTER, _ENABLE, pVidHeapAlloc->attr2))
    {
        NV_PRINTF(LEVEL_WARNING,
                  "Virtual-only 32-bit pointer attr used with physical allocation\n");
        status = NV_ERR_INVALID_ARGUMENT;
        goto failed;
    }
    if (hVASpace != 0)
    {
        NV_PRINTF(LEVEL_WARNING,
                  "VA space handle used with physical allocation\n");
        status = NV_ERR_INVALID_ARGUMENT;
        goto failed;
    }

    if (pGpu->getProperty(pGpu, PDB_PROP_GPU_IS_SOC_SDM))
    {
        if (FLD_TEST_DRF(OS32, _ATTR2, _USE_SCANOUT_CARVEOUT, _TRUE, pVidHeapAlloc->attr2))
        {
            NvU32 heapFlag  = NVOS32_ALLOC_FLAGS_FORCE_MEM_GROWS_DOWN;

            status = memmgrAllocFromScanoutCarveoutRegion(pGpu,
                    pMemoryManager,
                    pFbAllocInfo->hClient,
                    pVidHeapAlloc,
                    &heapFlag,
                    &pAllocRequest->pMemDesc);

            if (status == NV_OK)
            {
                pMemDesc = pAllocRequest->pMemDesc;
                pMemDesc->pHeap = (Heap *)pMemoryManager->pScanoutHeap;
                memdescSetCustomHeap(pMemDesc, MEMDESC_CUSTOM_HEAP_SCANOUT_CARVEOUT);
                // Force the format to whatever is required by client.
                memdescSetPteKind(pMemDesc, pFbAllocInfo->format);
                NV_PRINTF(LEVEL_INFO, "Allocated surface in scanout region\n");
            }
            else
            {
                NV_PRINTF(LEVEL_WARNING,
                        "Failed to allocate surface in scanout region\n");
                goto failed;
            }

            goto pre_alloc_done;
        }
    }

    // Prior to this change, heap was silently ignoring non-contig Vidmem allocation requests.
    // With this change to allow non-contig vidmem allocation, I was getting a DVS Extended Sanity failures & regression on Windows.
    // It seems Windows is making some allocations with non-contig flag, but was expecting contig allocation.
    // So enable the non-contig path only for verif platforms.
    //
    bContig = FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _DEFAULT, pVidHeapAlloc->attr) ?
        !pHeap->getProperty(pHeap, PDB_PROP_HEAP_NONCONTIG_ALLOC_BY_DEFAULT) :
        !FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS, pVidHeapAlloc->attr);

    NV_CHECK_OK_OR_GOTO(status, LEVEL_WARNING, memUtilsAllocMemDesc(pGpu, pAllocRequest, pFbAllocInfo, &pMemDesc, pHeap,
                                                                  ADDR_FBMEM, bContig, &bAllocedMemDesc), failed);

#ifndef NV_DISABLE_NONCONTIG_ALLOC
    bNoncontigAllowed =
        (!bContig || FLD_TEST_DRF(OS32, _ATTR, _PHYSICALITY, _ALLOW_NONCONTIGUOUS, pVidHeapAlloc->attr)) &&
        pMemoryManager->bAllowNoncontiguousAllocation &&
        !FLD_TEST_DRF(OS32, _ATTR, _FORMAT, _SWIZZLED, pVidHeapAlloc->attr);
#endif

    if (bIsPmaOwned)
    {
        pFbAllocInfo->offset = pMemDesc->_pteArray[0];

        if (SYS_GET_INSTANCE()->bEnableDynamicGranularityPageArrays == NV_TRUE && !memdescGetContiguity(pMemDesc, AT_CPU))
        {
            //
            // set pagearray granularity if dynamic memdesc pagesize is enabled
            // this ensures consistency in calculation of page count
            //
            pMemDesc->pageArrayGranularity = pAllocRequest->pPmaAllocInfo[subdeviceInst]->pageSize;
        }

        if (bContig)
        {
                NV_PRINTF(LEVEL_INFO, "---> PMA Path taken contiguous\n");
                pVidHeapAlloc->attr = FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY,
                                                  _CONTIGUOUS,
                                                  pVidHeapAlloc->attr);

                memdescDescribe(pAllocRequest->pMemDesc, ADDR_FBMEM,
                                pAllocRequest->pPmaAllocInfo[subdeviceInst]->pageArray[0],
                                pFbAllocInfo->adjustedSize);
        }
        else
        {
            NV_PRINTF(LEVEL_INFO, "---> PMA Path taken discontiguous\n");
            NV_ASSERT(!bContig && bNoncontigAllowed);
            pVidHeapAlloc->attr = FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY,
                                          _NONCONTIGUOUS,
                                          pVidHeapAlloc->attr);
            memdescFillPages(pAllocRequest->pMemDesc, 0,
                         pAllocRequest->pPmaAllocInfo[subdeviceInst]->pageArray,
                         pAllocRequest->pPmaAllocInfo[subdeviceInst]->pageCount,
                         pAllocRequest->pPmaAllocInfo[subdeviceInst]->pageSize);
        }
        if (!FLD_TEST_DRF(OS32, _ATTR2, _ENABLE_LOCALIZED_MEMORY, _DEFAULT, pVidHeapAlloc->attr2))
        {
            if (pMemoryManager->bLocalizedMemorySupported &&
                !IS_MIG_ENABLED(pGpu))
            {
                memdescSetFlag(pAllocRequest->pMemDesc, MEMDESC_FLAGS_ALLOC_AS_LOCALIZED, NV_TRUE);
                pAllocRequest->pMemDesc->localizedMask = pMemoryManager->localizedMask;
            }
            else
            {
                NV_PRINTF(LEVEL_ERROR, "Localized memory requested when localized memory not enabled\n");
                status = NV_ERR_INVALID_ARGUMENT;
                goto failed;
            }
        }
    }
    else
    {
        OBJHEAP_ALLOC_DATA allocData = { 0 };

        bNoncontigAllocation = !bContig;

        allocData.alignment = pVidHeapAlloc->alignment;
        allocData.allocSize = pFbAllocInfo->size + pFbAllocInfo->pad;

        status = heapAlloc(pGpu,
                           pFbAllocInfo->hClient,
                           pHeap,
                           pAllocRequest,
                           pAllocRequest->hMemory,
                           &allocData,
                           pFbAllocInfo,
                           &pHwResource,
                           &bNoncontigAllocation,
                           bNoncontigAllowed,
                           bAllocedMemDesc);

        // heapAlloc might create a new memdesc for compbit/discontig case
        pMemDesc = pAllocRequest->pMemDesc;

        if (status != NV_OK)
        {
            goto failed;
        }

        bAllocedMemory = NV_TRUE;

        if (pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM)
        {
            memdescSetFlag(pMemDesc, MEMDESC_FLAGS_PRESERVE_CONTENT_ON_SUSPEND, NV_TRUE);
        }
    }

    if (!bIsPmaOwned && (pVidHeapAlloc->type != NVOS32_TYPE_PMA))
    {
        NvU64 size, numBlocks;
        NvU32 i;

        //
        // Pre-fill cache to prevent FB read accesses if in cache only mode and not doing one time pre-fill
        // Also, only need to fill the *requested* size and not the actual allocation size
        // These might not work with noncontig allocation since they assume
        // physically contig memory
        //
        if (!bNoncontigAllocation &&
            gpuIsCacheOnlyModeEnabled(pGpu) &&
            !pMemorySystemConfig->bL2PreFill)
        {
            NV_STATUS preFillStatus;

            requestedSize = (requestedSize == 0) ? pVidHeapAlloc->size : requestedSize;
            preFillStatus = kmemsysPreFillCacheOnlyMemory_HAL(pGpu, pKernelMemorySystem,
                    pFbAllocInfo->offset, requestedSize);
            NV_ASSERT(preFillStatus == NV_OK);
        }

        if (memdescGetContiguity(pMemDesc, AT_GPU))
        {
            size = pFbAllocInfo->adjustedSize;
            numBlocks = 1; // One contiguous page
        }
        else
        {
            // Only 4k-sized noncontig pages supported currently
            size = RM_PAGE_SIZE;
            numBlocks = pMemDesc->PageCount;
        }

        for (i = 0; i < numBlocks; i++)
        {
            // Ensures memory is fully initialized
            memmgrScrubMemory_HAL(pGpu, pMemoryManager, memdescGetPte(pMemDesc, AT_GPU, i), size);
        }
    }

    // get possibly updated surface attributes
    pVidHeapAlloc->attr = pFbAllocInfo->retAttr;
    pVidHeapAlloc->attr2 = pFbAllocInfo->retAttr2;

    // update contiguity attribute to reflect memdesc
    if (memdescGetContiguity(pAllocRequest->pMemDesc, AT_GPU))
    {
        pVidHeapAlloc->attr = FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY,
                                          _CONTIGUOUS,
                                          pVidHeapAlloc->attr);
    }
    else
    {
        pVidHeapAlloc->attr = FLD_SET_DRF(OS32, _ATTR, _PHYSICALITY,
                                          _NONCONTIGUOUS,
                                          pVidHeapAlloc->attr);
    }

    // TODO remove once we don't have hwResource in MEM_BLOCK
    if (pHwResource != NULL)
    {
        pHwResource->attr       = pFbAllocInfo->retAttr;
        pHwResource->attr2      = pFbAllocInfo->retAttr2;
        pHwResource->hwResId    = pFbAllocInfo->hwResId;
        pHwResource->comprCovg  = pFbAllocInfo->comprCovg;
        pHwResource->ctagOffset = pFbAllocInfo->ctagOffset;
    }

pre_alloc_done:

    pVidHeapAlloc->offset = pFbAllocInfo->offset;

    if (pAllocRequest->pHwResource != NULL)
    {
        pAllocRequest->pHwResource->attr       = pFbAllocInfo->retAttr;
        pAllocRequest->pHwResource->attr2      = pFbAllocInfo->retAttr2;
        pAllocRequest->pHwResource->hwResId    = pFbAllocInfo->hwResId;
        pAllocRequest->pHwResource->comprCovg  = pFbAllocInfo->comprCovg;
        pAllocRequest->pHwResource->ctagOffset = pFbAllocInfo->ctagOffset;
        pAllocRequest->pHwResource->hwResId    = pFbAllocInfo->hwResId;
    }

    return NV_OK;

failed:
    if (bAllocedMemory)
    {
        memmgrFree(pGpu, pMemoryManager, pHeap,
                   pFbAllocInfo->hClient, pFbAllocInfo->hDevice, 0,
                   pVidHeapAlloc->owner,
                   pMemDesc);
    }
    else
    {
        memmgrFreeHwResources(pGpu, pMemoryManager, pFbAllocInfo);
    }

    if (bAllocedMemDesc)
    {
        memdescDestroy(pAllocRequest->pMemDesc);
        pAllocRequest->pMemDesc = NULL;
    }

    return status;
}

NV_STATUS
vidmemCheckCopyPermissions_IMPL
(
    VideoMemory        *pVideoMemory,
    OBJGPU             *pDstGpu,
    Device             *pDstDevice
)
{
    Memory           *pMemory               = staticCast(pVideoMemory, Memory);
    OBJGPU           *pSrcGpu               = pMemory->pGpu;
    RsClient         *pSrcClient            = RES_GET_CLIENT(pVideoMemory);
    RsClient         *pDstClient            = RES_GET_CLIENT(pDstDevice);
    KernelMIGManager *pSrcKernelMIGManager  = GPU_GET_KERNEL_MIG_MANAGER(pSrcGpu);
    KernelMIGManager *pDstKernelMIGManager  = GPU_GET_KERNEL_MIG_MANAGER(pDstGpu);
    NvBool            bSrcClientKernel      =
        (rmclientGetCachedPrivilege(dynamicCast(pSrcClient, RmClient)) >=
         RS_PRIV_LEVEL_KERNEL);
    NvBool            bDstClientKernel      =
        (rmclientGetCachedPrivilege(dynamicCast(pDstClient, RmClient)) >=
         RS_PRIV_LEVEL_KERNEL);

    //
    // XXX: In case of MIG memory, duping across GPU instances is not allowed
    // Bug 2815350 - Due to this bug, allow kernel clients to bypass this check
    //
    if (!bDstClientKernel && (IS_MIG_IN_USE(pSrcGpu) || IS_MIG_IN_USE(pDstGpu)))
    {
        //
        // Due to Bug 2815350 we have to take an exception for kernel clients,
        // hence we can't use a direct instanceRef check.
        // Rather than defaulting to heap based checks, keeping the
        // instanceRef check in else as that's what we should only have
        // when Bug 2815350 is fixed.
        // Both clients are kernel - Force subscription check. No exception needed.
        // Only SrcClientKernel - Enforce subscription check in dstClient
        //      DstClientKernel - Ignore any enforcement as kernel clients are
        //                        allowed to dup without any enforcement
        //

        if (bSrcClientKernel)
        {
            // Get memory partition heap from both clients and compare
            Heap *pDstClientHeap = NULL;
            NV_CHECK_OK_OR_RETURN(LEVEL_WARNING,
                                  kmigmgrGetMemoryPartitionHeapFromDevice(pDstGpu, pDstKernelMIGManager,
                                                                          pDstDevice, &pDstClientHeap));

            // Make sure memory is coming from same heaps
            if (pDstClientHeap != pMemory->pHeap)
            {
                 NV_PRINTF(LEVEL_WARNING,
                          "Duping outside of GPU instance not allowed with MIG\n");
                return NV_ERR_NOT_SUPPORTED;
            }
        }
        else
        {
            //
            // Due to Bug 2815350 we have to take an exception for kernel clients,
            // hence we can't use a direct instanceRef check
            //
            MIG_INSTANCE_REF srcInstRef;
            MIG_INSTANCE_REF dstInstRef;
            RsResourceRef *pSrcDeviceRef;
            Device *pSrcDevice;

            NV_ASSERT_OK_OR_RETURN(
                refFindAncestorOfType(RES_GET_REF(pMemory), classId(Device), &pSrcDeviceRef));

            pSrcDevice = dynamicCast(pSrcDeviceRef->pResource, Device);

            // Check instance subscription of source and destination clients
            NV_CHECK_OK_OR_RETURN(LEVEL_WARNING,
                                  kmigmgrGetInstanceRefFromDevice(pSrcGpu, pSrcKernelMIGManager,
                                                                  pSrcDevice, &srcInstRef));
            NV_CHECK_OK_OR_RETURN(LEVEL_WARNING,
                                  kmigmgrGetInstanceRefFromDevice(pDstGpu, pDstKernelMIGManager,
                                                                  pDstDevice, &dstInstRef));

            //
            // Memory duping is allowed accross compute instances. so ignore
            // compute instance differences
            //
            srcInstRef = kmigmgrMakeGIReference(srcInstRef.pKernelMIGGpuInstance);
            dstInstRef = kmigmgrMakeGIReference(dstInstRef.pKernelMIGGpuInstance);
            if (!kmigmgrAreMIGReferencesSame(&srcInstRef, &dstInstRef))
            {
                NV_PRINTF(LEVEL_WARNING,
                          "GPU instance subscription differ between Source and Destination clients\n");
                return NV_ERR_NOT_SUPPORTED;
            }
        }
    }

    return NV_OK;
}
