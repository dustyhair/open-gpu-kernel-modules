/*
 * SPDX-FileCopyrightText: Copyright (c) 2020-2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

#include "mem_mgr/virtual_mem.h"
#if defined(NV_SUNOS)
#include "nv.h"
#include "nv-priv.h"
#include "mem_mgr/video_mem.h"
#include "gpu/fifo/kernel_channel.h"
#include "mem_mgr/io_vaspace.h"
#endif
#include "mem_mgr/vaspace.h"
#include "gpu/mem_mgr/virt_mem_allocator.h"
#include "virtualization/hypervisor/hypervisor.h"
#include "vgpu/rpc.h"
#include "gpu/mem_mgr/mem_desc.h"
#include "mem_mgr/mem.h"
#include "gpu/mem_mgr/mem_mgr.h"
#include "core/locks.h"
#include "kernel/gpu/rc/kernel_rc.h"
#include "gpu/device/device.h"
#include "gpu/mem_mgr/vaspace_api.h"
#include "gpu/mem_mgr/mem_utils.h"
#include "gpu/bus/kern_bus.h"
#include "gpu/bus/p2p_api.h"
#include "mem_mgr/gpu_vaspace.h"
#include "platform/sli/sli.h"
#include "kernel/rmapi/mapping_list.h"
#if defined(NV_SUNOS)
NvBool os_umem_map_allowed(void *, NvU32);
#endif

#include "class/cl0070.h" // NV01_MEMORY_VIRTUAL
#include "class/cl0040.h" // NV01_MEMORY_LOCAL_USER
#include "class/cl0080.h" // NV01_DEVICE_0
#include "class/cl003e.h" // NV01_MEMORY_SYSTEM
#include "class/cl50a0.h" // NV50_MEMORY_VIRTUAL

static void _virtmemFreeKernelMapping(OBJGPU *, CLI_DMA_MAPPING_INFO *);

/*!
 * _virtmemQueryVirtAllocParams
 *
 * @brief
 *     Queries for the actual size of VA allocation, alignment
 *     and mask of page sizes (needed for page table allocation)
 *
 * @param[in]  pGpu                OBJGPU pointer
 * @param[in]  hClient             Client handle
 * @param[in]  hDevice             Device handle
 * @param[in]  pAllocData          Pointer to VIDHEAP_ALLOC_DATA
 * @param[out] pAlign              Alignment
 * @param[out] pSize               Size of allocation
 * @param[out] ppVAS               Virtual address space for request
 * @param[out] pPageSizeLockMask   Mask of page sizes locked during VA reservation
 *
 * @returns
 *      NV_OK
 */
static NV_STATUS
_virtmemQueryVirtAllocParams
(
    OBJGPU                     *pGpu,
    NvHandle                    hClient,
    NvHandle                    hDevice,
    NV_MEMORY_ALLOCATION_PARAMS *pAllocData,
    NvU64                       *pAlign,
    NvU64                       *pSize,
    OBJVASPACE                 **ppVAS,
    NvU64                       *pPageSizeLockMask
)
{
    MemoryManager          *pMemoryManager     = GPU_GET_MEMORY_MANAGER(pGpu);
    RsClient               *pClient;
    FB_ALLOC_INFO          *pFbAllocInfo       = NULL;
    FB_ALLOC_PAGE_FORMAT   *pFbAllocPageFormat = NULL;
    NV_STATUS               status             = NV_OK;
    NvBool                  bReleaseGpuLock    = NV_FALSE;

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

    pFbAllocInfo->pageFormat->attr  = pAllocData->attr;
    pFbAllocInfo->pageFormat->attr2 = pAllocData->attr2;
    pFbAllocInfo->pageFormat->flags = pAllocData->flags;
    *pSize                          = pAllocData->size;
    *pAlign                         = pAllocData->alignment;

    // LOCK: acquire device lock
    if (!rmDeviceGpuLockIsOwner(gpuGetInstance(pGpu)))
    {
        NV_ASSERT_OK_OR_GOTO(status, rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE,
                                                             RM_LOCK_MODULES_MEM_PMA), done);
        bReleaseGpuLock = NV_TRUE;
    }

    *pPageSizeLockMask = stdmemQueryPageSize(pMemoryManager, hClient,
                                             pAllocData);
    if (*pPageSizeLockMask == 0)
    {
        status = NV_ERR_INVALID_STATE;
        goto done;
    }

    NV_ASSERT_OK_OR_GOTO(status,
        serverGetClientUnderLock(&g_resServ, hClient, &pClient),
        done);

    NV_ASSERT_OK_OR_GOTO(status,
        vaspaceGetByHandleOrDeviceDefault(pClient, hDevice, pAllocData->hVASpace, ppVAS),
        done);

    NV_ASSERT_OK_OR_GOTO(status,
        vaspaceApplyDefaultAlignment(*ppVAS, pFbAllocInfo, pAlign, pSize, pPageSizeLockMask),
        done);

done:
    if (bReleaseGpuLock)
    {
        // UNLOCK: release device lock
        rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
    }

    portMemFree(pFbAllocPageFormat);
    portMemFree(pFbAllocInfo);

    return status;
}

/*!
 * @brief Handle copy construction for VirtualMemory object
 */
static NV_STATUS
_virtmemCopyConstruct
(
    VirtualMemory *pDstVirtualMemory,
    CALL_CONTEXT *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL *pParams
)
{
    RsClient      *pDstClient = pCallContext->pClient;
    RsClient      *pSrcClient = pParams->pSrcClient;
    RsResourceRef *pSrcRef    = pParams->pSrcRef;
    VirtualMemory *pSrcVirtualMemory = dynamicCast(pSrcRef->pResource, VirtualMemory);
    Memory        *pDstMemory = staticCast(pDstVirtualMemory, Memory);
    Memory        *pSrcMemory = staticCast(pSrcVirtualMemory, Memory);
    OBJGPU        *pSrcGpu = pSrcMemory->pGpu;
    OBJVASPACE    *pVASSrc = NULL;
    NvBool         bIncAllocRefCnt = NV_FALSE;

    // Special handling for Dup of the FLA VASpace
    if (pSrcVirtualMemory->bFlaVAS)
    {
        Device        *pDstDevice;
        RsClient      *pFlaClient;
        RM_API        *pRmApi = rmapiGetInterface(RMAPI_GPU_LOCK_INTERNAL);
        NvHandle       hImportedVASpace = NV01_NULL_OBJECT;
        RsResourceRef *pDupedVasRef;

        NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
            serverGetClientUnderLock(&g_resServ, GPU_GET_KERNEL_BUS(pSrcGpu)->flaInfo.hClient, &pFlaClient));

        NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
            vaspaceGetByHandleOrDeviceDefault(pFlaClient,
                                              RES_GET_HANDLE(pSrcMemory->pDevice),
                                              GPU_GET_KERNEL_BUS(pSrcGpu)->flaInfo.hFlaVASpace,
                                              &pVASSrc));

        //
        // FLA Memory can be duped during import stage and the importing client which might not be the
        // same as exporting client. Also the importing client might not also bind to the the exporting FLA
        // VASpace on the exporting device. In that case, we might see leaks in the exporting FLA VASpace.
        // To avoid those scenarios, we are duping the FLA VAS to the importing client under the exporting device.
        // RS-TODO: Bug 3059751 to track the duped VAS as dependant in ResServer
        //
        NV_ASSERT_OK_OR_RETURN(deviceGetByGpu(pDstClient, pSrcGpu, NV_TRUE, &pDstDevice));

        NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
            pRmApi->DupObject(pRmApi,
                              pDstClient->hClient,
                              RES_GET_HANDLE(pDstDevice),
                              &hImportedVASpace,
                              GPU_GET_KERNEL_BUS(pSrcGpu)->flaInfo.hClient,
                              GPU_GET_KERNEL_BUS(pSrcGpu)->flaInfo.hFlaVASpace,
                              0));

        if (clientGetResourceRef(pDstClient, hImportedVASpace, &pDupedVasRef) == NV_OK)
            refAddDependant(pDupedVasRef, RES_GET_REF(pDstVirtualMemory));

        pDstVirtualMemory->hVASpace = hImportedVASpace;

        // Increase refcount if locally managed
        bIncAllocRefCnt = !pSrcMemory->bRpcAlloc;
    }
    else if (pSrcVirtualMemory->hVASpace == NV_MEMORY_VIRTUAL_SYSMEM_DYNAMIC_HVASPACE)
    {
        // A legacy sysmem dynamic object does not have valid hVASpace
        pDstVirtualMemory->hVASpace = NV_MEMORY_VIRTUAL_SYSMEM_DYNAMIC_HVASPACE;

        // No VASPACE is update
        bIncAllocRefCnt = NV_FALSE;
    }
    else
    {
        OBJVASPACE *pVASDst = NULL;

        NV_CHECK_OK_OR_RETURN(LEVEL_SILENT,
            vaspaceGetByHandleOrDeviceDefault(pSrcClient,
                                              RES_GET_HANDLE(pSrcMemory->pDevice),
                                              pSrcVirtualMemory->hVASpace, &pVASSrc));
        NV_CHECK_OK_OR_RETURN(LEVEL_SILENT,
            vaspaceGetByHandleOrDeviceDefault(pDstClient,
                                              RES_GET_HANDLE(pDstMemory->pDevice),
                                              NV01_NULL_OBJECT, &pVASDst));
        if (pVASSrc != pVASDst)
        {
            return NV_ERR_INVALID_DEVICE;
        }

        pDstVirtualMemory->hVASpace = NV01_NULL_OBJECT;

        // Increase refcount for locally managed NV50_MEMORY_VIRTUAL
        bIncAllocRefCnt = pSrcVirtualMemory->bReserveVaOnAlloc && !pSrcMemory->bRpcAlloc;
    }

    pDstVirtualMemory->bAllowUnicastMapping = pSrcVirtualMemory->bAllowUnicastMapping;
    pDstVirtualMemory->bReserveVaOnAlloc = pSrcVirtualMemory->bReserveVaOnAlloc;
    pDstVirtualMemory->bFlaVAS = pSrcVirtualMemory->bFlaVAS;

    // Mappings do not follow virtual memory object
    pDstVirtualMemory->pDmaMappingList = NULL;

    if (bIncAllocRefCnt)
    {
        NvU64 vaddr;
        NvU64 size;

        virtmemGetAddressAndSize(pSrcVirtualMemory, &vaddr, &size);
        NV_CHECK_OK_OR_RETURN(LEVEL_ERROR,
            vaspaceIncAllocRefCnt(pVASSrc, vaddr));
    }

    return NV_OK;
}

/*!
 * virtmemConstruct
 *
 * @brief
 *     This routine provides common allocation services used by the
 *     following heap allocation functions:
 *       NVOS32_FUNCTION_ALLOC_SIZE
 *       NVOS32_FUNCTION_ALLOC_SIZE_RANGE
 *       NVOS32_FUNCTION_ALLOC_TILED_PITCH_HEIGHT
 *
 * @param[in]  pVirtualMemory    Pointer to VirtualMemory object
 * @param[in]  pCallContext      Pointer to the current CALL_CONTEXT.
 * @param[in]  pParams           Pointer to the alloc params
 *
 * @return 'NV_OK'
 *     Operation completed successfully.
 * @return 'NV_ERR_NO_MEMORY'
 *     There is not enough available memory to satisfy allocation request.
 * @return 'NV_ERR_INSUFFICIENT_RESOURCES'
 *     Not enough available resources to satisfy allocation request.
 */
NV_STATUS
virtmemConstruct_IMPL
(
    VirtualMemory                *pVirtualMemory,
    CALL_CONTEXT                 *pCallContext,
    RS_RES_ALLOC_PARAMS_INTERNAL *pParams
)
{
    Memory                      *pMemory               = staticCast(pVirtualMemory, Memory);
    NV_MEMORY_ALLOCATION_PARAMS *pAllocData            = pParams->pAllocParams;
    MEMORY_ALLOCATION_REQUEST    allocRequest          = {0};
    MEMORY_ALLOCATION_REQUEST   *pAllocRequest         = &allocRequest;
    OBJGPU                      *pGpu                  = pMemory->pGpu;
    MemoryManager               *pMemoryManager        = GPU_GET_MEMORY_MANAGER(pGpu);
    OBJVASPACE                  *pVAS                  = NULL;
    HWRESOURCE_INFO              hwResource;
    RsClient                    *pRsClient             = pCallContext->pClient;
    RmClient                    *pRmClient             = dynamicCast(pRsClient, RmClient);
    RsResourceRef               *pResourceRef          = pCallContext->pResourceRef;
    RsResourceRef               *pVASpaceRef           = NULL;
    RsResourceRef               *pDeviceRef;
    NvU32                        gpuCacheAttrib;
    NV_STATUS                    status                = NV_OK;
    NvHandle                     hClient               = pCallContext->pClient->hClient;
    NvHandle                     hParent               = pCallContext->pResourceRef->pParentRef->hResource;
    NvU64                        sizeOut;
    NvU64                        offsetOut;
    NvBool                       bLockAcquired         = NV_FALSE;
    NvU32                        attr                  = 0;
    NvU32                        attr2                 = 0;
    NvBool                       bRpcAlloc             = NV_FALSE;
    NvBool                       bResAllocated         = NV_FALSE;
    NvU32                        gpuMask               = 0;
    FB_ALLOC_INFO               *pFbAllocInfo          = NULL;
    FB_ALLOC_PAGE_FORMAT        *pFbAllocPageFormat    = NULL;

    NV_ASSERT_OR_RETURN(pRmClient != NULL, NV_ERR_INVALID_CLIENT);

    // Bulk of copy-construction is done by Memory class. Handle our members.
    if (RS_IS_COPY_CTOR(pParams))
    {
        NV_ASSERT_OK_OR_RETURN(rmGpuGroupLockAcquire(pGpu->gpuInstance,
                                                     GPU_LOCK_GRP_ALL,
                                                     GPU_LOCK_FLAGS_SAFE_LOCK_UPGRADE,
                                                     RM_LOCK_MODULES_MEM,
                                                     &gpuMask));

        status = _virtmemCopyConstruct(pVirtualMemory, pCallContext, pParams);

        rmGpuGroupLockRelease(gpuMask, GPUS_LOCK_FLAGS_NONE);

        goto done;
    }

    NV_ASSERT_OK_OR_RETURN(
        refFindAncestorOfType(pResourceRef, classId(Device), &pDeviceRef));

    pVirtualMemory->hVASpace = RM_INVALID_VASPACE_HANDLE;
    pVirtualMemory->bAllowUnicastMapping = NV_FALSE;
    pVirtualMemory->bReserveVaOnAlloc = NV_FALSE;
    pVirtualMemory->bFlaVAS = NV_FALSE;
    pVirtualMemory->pDmaMappingList = NULL;

    // NV01_MEMORY_VIRTUAL does not allocate typed memory from the heap
    if (pParams->externalClassId == NV01_MEMORY_VIRTUAL)
        return NV_OK;

    NV_CHECK_OK_OR_RETURN(LEVEL_ERROR, stdmemValidateParams(pGpu, pRmClient, pAllocData));
    NV_CHECK_OR_RETURN(LEVEL_ERROR, pAllocData->flags & NVOS32_ALLOC_FLAGS_VIRTUAL, NV_ERR_INVALID_ARGUMENT);

    stdmemDumpInputAllocParams(pAllocData, pCallContext);

    attr  = pAllocData->attr;
    attr2 = pAllocData->attr2;

    pAllocRequest->classNum = NV50_MEMORY_VIRTUAL;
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

    //
    // Reserve memory for page tables in case of non lazy page table
    // allocations.
    //
    // PageLevelMemReserve will reserve only if the PDB property for
    // client managed page tables is set.
    //
    if (memmgrIsPmaInitialized(pMemoryManager) &&
        !(pAllocData->flags & NVOS32_ALLOC_FLAGS_LAZY) &&
        !(pAllocData->flags & NVOS32_ALLOC_FLAGS_EXTERNALLY_MANAGED))
    {
        NvU64 size;
        NvU64 align;
        NvU64 pageSizeLockMask;
        Device *pDevice;

        NV_ASSERT_OK_OR_GOTO(status,
            deviceGetByHandle(pRsClient, hParent, &pDevice),
            done);

        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)

        pAllocRequest->pGpu = pGpu;
        size             = 0;
        align            = 0;
        pageSizeLockMask = 0;

        status = _virtmemQueryVirtAllocParams(pGpu, hClient, hParent,
                                              pAllocData, &align, &size,
                                              &pVAS, &pageSizeLockMask);
        if (NV_OK != status)
            SLI_LOOP_GOTO(done);

        status = vaspaceReserveMempool(pVAS, pGpu, pDevice,
                                       size, pageSizeLockMask,
                                       VASPACE_RESERVE_FLAGS_NONE);
        if (NV_OK != status)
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
            NV_ASSERT_OK_OR_GOTO(status,
                rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE,
                    RM_LOCK_MODULES_MEM),
                done);

            bLockAcquired = NV_TRUE;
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
            status = NV_ERR_INSUFFICIENT_RESOURCES;
            goto done;
        }
    }

    // Validate virtual address space
    NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
        vaspaceGetByHandleOrDeviceDefault(pRsClient, hParent, pAllocData->hVASpace, &pVAS),
        done);

    pVirtualMemory->bFlaVAS = !!(vaspaceGetFlags(pVAS) & VASPACE_FLAGS_FLA);
    pVirtualMemory->bOptimizePageTableMempoolUsage =
        !!(vaspaceGetFlags(pVAS) & VASPACE_FLAGS_OPTIMIZE_PTETABLE_MEMPOOL_USAGE);

    if (IS_VIRTUAL(pGpu) || IS_GSP_CLIENT(pGpu))
    {
        NvBool bSriovFull = IS_VIRTUAL_WITH_SRIOV(pGpu) &&
                            !gpuIsWarBug200577889SriovHeavyEnabled(pGpu);
        NvBool bBar1VAS   = !!(vaspaceGetFlags(pVAS) & VASPACE_FLAGS_BAR_BAR1);

        //
        // Skip RPC to the Host RM when local RM is managing page tables.  Special case
        // for early SR-IOV that only manages BAR1 and FLA page tables in the guest.
        //
        bRpcAlloc = !(gpuIsSplitVasManagementServerClientRmEnabled(pGpu) ||
                        (bSriovFull && (bBar1VAS || pVirtualMemory->bFlaVAS)));
    }

    if (bRpcAlloc)
    {
        NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
            memdescCreate(&pAllocRequest->pMemDesc, pGpu,
                          pAllocRequest->pUserParams->size, 0, NV_TRUE,
                          ADDR_VIRTUAL,
                          NV_MEMORY_UNCACHED,
                          MEMDESC_FLAGS_SKIP_RESOURCE_COMPUTE),
            done);
    }
    else
    {
        pFbAllocInfo = portMemAllocNonPaged(sizeof(FB_ALLOC_INFO));
        NV_ASSERT_TRUE_OR_GOTO(status, pFbAllocInfo != NULL, NV_ERR_NO_MEMORY, done);

        pFbAllocPageFormat = portMemAllocNonPaged(sizeof(FB_ALLOC_PAGE_FORMAT));
        NV_ASSERT_TRUE_OR_GOTO(status, pFbAllocPageFormat != NULL, NV_ERR_NO_MEMORY, done);

        portMemSet(pFbAllocInfo, 0, sizeof(FB_ALLOC_INFO));
        portMemSet(pFbAllocPageFormat, 0, sizeof(FB_ALLOC_PAGE_FORMAT));
        pFbAllocInfo->pageFormat = pFbAllocPageFormat;

        memUtilsInitFBAllocInfo(pAllocRequest->pUserParams, pFbAllocInfo, hClient, pDeviceRef->hResource);

        // Call memmgr to get memory.
        NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
            memmgrAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo),
            done);

        NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
            virtmemAllocResources(pGpu, pMemoryManager, pAllocRequest, pFbAllocInfo, pRmClient),
            done);

        bResAllocated = NV_TRUE;
    }

    NV_ASSERT(pAllocRequest->pMemDesc != NULL);

    // Copy final heap size/offset back to client struct
    //
    // What should we return ?. System or the Device physical address.
    // Return the Device physical address for now.
    // May change with the heap refactoring !.
    //
    // System and Device physical address can be got using the nv0041CtrlCmdGetSurfacePhysAttr ctrl call
    offsetOut = memdescGetPhysAddr(pAllocRequest->pMemDesc, AT_GPU, 0);
    sizeOut   = pAllocRequest->pMemDesc->Size;
    pAllocData->limit = sizeOut - 1;

    // To handle < nv50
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

    //
    // Issue RPC if page tables are managed in the Host/GSP RM.  This depends on
    // the type object we have and the VGPU/GSP mode.  We issue this prior to
    // as memConstructCommon as RPC fills in pAllocData->offset.
    //
    if (bRpcAlloc)
    {
        NV_RM_RPC_ALLOC_VIRTMEM(pGpu,
                                hClient,
                                hParent,
                                pAllocData->hVASpace,
                                pAllocRequest->hMemory,
                                &pAllocData->offset,
                                pAllocRequest->pMemDesc->Size,
                                attr,
                                attr2,
                                pAllocData->type,
                                pAllocData->flags,
                                pAllocData->height,
                                pAllocData->width,
                                pAllocData->format,
                                pAllocData->comprCovg,
                                pAllocData->zcullCovg,
                                pAllocData->rangeLo,
                                pAllocData->rangeHi,
                                pAllocData->alignment,
                                status);
        NV_CHECK_OK_OR_GOTO(status, LEVEL_ERROR, status, done);

        // Update memory descriptor with results of the RPC
        memdescDescribe(pAllocRequest->pMemDesc,
                        memdescGetAddressSpace(pAllocRequest->pMemDesc),
                        pAllocData->offset,
                        pAllocRequest->pMemDesc->Size);

        // Assign offset back to caller
        offsetOut = memdescGetPhysAddr(pAllocRequest->pMemDesc, AT_GPU, 0);
    }

    //
    // The idea is to allocate virtual address space and record it (lo, limit) in this mem
    // object. Later call MapMemoryDma(hThisMem, hSomePhysMem) to back it.
    //
    NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
        memConstructCommon(pMemory, pAllocRequest->classNum, pAllocData->flags,
                           pAllocRequest->pMemDesc, pAllocData->owner, NULL, pAllocData->attr,
                           pAllocData->attr2, 0, pAllocData->type, NVOS32_MEM_TAG_NONE, NULL),
        done);
    pMemory->bRpcAlloc = bRpcAlloc;

    pVirtualMemory->hVASpace = pAllocData->hVASpace;
    pVirtualMemory->bReserveVaOnAlloc = NV_TRUE;

    if (pAllocData->hVASpace != NV01_NULL_OBJECT)
    {
        NV_CHECK_OK_OR_GOTO(status, LEVEL_SILENT,
            clientGetResourceRef(pRsClient, pAllocData->hVASpace, &pVASpaceRef),
            done);
        if (pVASpaceRef != NULL)
            refAddDependant(pVASpaceRef, pResourceRef);
    }

    NV_ASSERT(pMemory->pMemDesc);
    NV_ASSERT(memdescGetAddressSpace(pMemory->pMemDesc) == ADDR_VIRTUAL);
    memdescSetGpuCacheAttrib(pMemory->pMemDesc, gpuCacheAttrib);

    pAllocData->size = sizeOut;
    pAllocData->offset = offsetOut;

    stdmemDumpOutputAllocParams(pAllocData);

done:
    if (status != NV_OK)
    {
        if (pAllocRequest->pMemDesc != NULL)
        {
            if (pMemory->pMemDesc != NULL)
            {
                memDestructCommon(pMemory);
                pMemory->pMemDesc = NULL;
            }

            if (bResAllocated)
            {
                memmgrFree(pGpu, pMemoryManager, NULL,
                           hClient, hParent, pAllocData->hVASpace,
                           pAllocData->owner,
                           pAllocRequest->pMemDesc);
            }

            if (bRpcAlloc)
            {
                memdescDestroy(pAllocRequest->pMemDesc);
            }
        }
        // vaspaceReserveMempool allocations are clean up is managed independently
    }

    portMemFree(pFbAllocPageFormat);
    portMemFree(pFbAllocInfo);

    if (bLockAcquired)
    {
        // UNLOCK: release GPUs lock
        rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
    }

    return status;
}

/*!
 * @brief Handle destruction of VirtualMemory specific fields
 */
void
virtmemDestruct_IMPL
(
    VirtualMemory *pVirtualMemory
)
{
    Memory             *pMemory         = staticCast(pVirtualMemory, Memory);
    OBJGPU             *pGpu            = pMemory->pGpu;
    MemoryManager      *pMemoryManager  = GPU_GET_MEMORY_MANAGER(pGpu);
    NvHandle            hClient;
    NvHandle            hParent;
    NvHandle            hVASpace;
    MEMORY_DESCRIPTOR  *pMemDesc;
    NvU32               heapOwner;
    NV_STATUS           status = NV_OK;

    // Save needed state from memory object before common destruction
    hClient = RES_GET_CLIENT_HANDLE(pVirtualMemory);
    hParent = RES_GET_PARENT_HANDLE(pVirtualMemory);
    hVASpace = pVirtualMemory->hVASpace;
    pMemDesc = pMemory->pMemDesc;
    heapOwner = pMemory->HeapOwner;

    if (!pMemory->bConstructed)
        return;

    NV_ASSERT(pMemDesc);

    memDestructCommon(pMemory);

    //
    // NV50_MEMORY_VIRTUAL may have underlying heap allocation associated with the object
    // to free depending on which RM/VGPU context we are in. This is tracked at object
    // creation time.
    //
    // If we RPCed a NV50_MEMORY_VIRTUAL or we have a NV01_MEMORY_VIRTUAL than just destroy
    // the memdesc and RPC the free if required.
    //
    if (pMemory->bRpcAlloc || pMemory->categoryClassId == NV01_MEMORY_VIRTUAL)
    {
        NV_ASSERT(pMemDesc->Allocated == 0);
        memdescDestroy(pMemDesc);
    }
    else
    {
        NV_ASSERT(heapOwner != 0);

        // Get the relevant information from the client memory info and free it
        status = memmgrFree(pGpu,
                            pMemoryManager,
                            NULL,
                            hClient,
                            hParent,
                            hVASpace,
                            heapOwner,
                            pMemDesc);
        if (status != NV_OK)
        {
            NV_PRINTF(LEVEL_ERROR,
                      "VirtualMemory memmgrFree failed, client: %x, hVASpace: %x, gpu: %x\n",
                      RES_GET_CLIENT_HANDLE(pVirtualMemory),
                      hVASpace,
                      pGpu->gpuInstance);
        }
    }
}

NV_STATUS
virtmemAllocResources
(
    OBJGPU                      *pGpu,
    MemoryManager               *pMemoryManager,
    MEMORY_ALLOCATION_REQUEST   *pAllocRequest,
    FB_ALLOC_INFO               *pFbAllocInfo,
    RmClient                    *pFbAllocInfoClient
)
{
    NV_STATUS                    status          = NV_OK;
    MEMORY_DESCRIPTOR           *pMemDesc        = NULL;
    RsClient                    *pRsClient       = NULL;
    NV_MEMORY_ALLOCATION_PARAMS *pVidHeapAlloc   = pAllocRequest->pUserParams;
    NvHandle                     hVASpace        = pVidHeapAlloc->hVASpace;
    NvBool                       bAllocedMemDesc = NV_FALSE;
    NvBool                       bBar1VA         = NV_FALSE;
    NvBool                       bFlaVA          = NV_FALSE;

    NV_ASSERT(!(pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_WPR1) && !(pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_WPR2));
    NV_ASSERT_OR_RETURN(pFbAllocInfoClient != NULL, NV_ERR_INVALID_CLIENT);

    NV_CHECK_OK_OR_GOTO(status, LEVEL_ERROR, memUtilsAllocMemDesc(pGpu, pAllocRequest, pFbAllocInfo, &pMemDesc, NULL,
                                                                  ADDR_VIRTUAL, NV_TRUE, &bAllocedMemDesc), failed);

    // Allocate a virtual surface
    if (pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE)
        pFbAllocInfo->offset = pVidHeapAlloc->offset - pFbAllocInfo->alignPad;

    //
    // pFbAllocInfo->hClient=0 is sometimes passed and not always needed,
    // do not immediately fail if this call, only if the client needs to be used.
    //
    pRsClient = staticCast(pFbAllocInfoClient, RsClient);

    //
    // vGPU:
    //
    // Since vGPU does all real hardware management in the
    // host, if we are in guest OS (where IS_VIRTUAL(pGpu) is true),
    // do an RPC to the host to do the hardware update.
    // In case of SR-IOV, the VAS is managed by the guest. So, no need
    // to communicate with the host for VA allocation.
    //
    if (IS_VIRTUAL_WITH_SRIOV(pGpu))
    {
        OBJVASPACE *pVAS = NULL;

        // Only try this if GetClient succeeded, else pass through the status from its fail.
        if (pRsClient != NULL)
            status = vaspaceGetByHandleOrDeviceDefault(pRsClient, pFbAllocInfo->hDevice, hVASpace, &pVAS);
        if (NV_OK != status)
            goto failed;

        bBar1VA = !!(vaspaceGetFlags(pVAS) & VASPACE_FLAGS_BAR_BAR1);
        bFlaVA = !!(vaspaceGetFlags(pVAS) & VASPACE_FLAGS_FLA);
    }

    // For Virtual FLA allocations, we don't have to RPC
    if ((!IS_VIRTUAL(pGpu) && !IS_GSP_CLIENT(pGpu)) ||
        bBar1VA || bFlaVA ||
        gpuIsSplitVasManagementServerClientRmEnabled(pGpu))
    {
        OBJVASPACE     *pVAS  = NULL;
        OBJGVASPACE    *pGVAS = NULL;
        NvU64           align = pFbAllocInfo->align + 1;
        VAS_ALLOC_FLAGS flags = {0};
        NvU64           pageSizeLockMask = 0;
        pFbAllocInfo->internalflags = pAllocRequest->internalflags;

        // Only try this if GetClient succeeded, else pass through the status from its fail.
        if (pRsClient != NULL)
            status = vaspaceGetByHandleOrDeviceDefault(pRsClient, pFbAllocInfo->hDevice, hVASpace, &pVAS);
        if (NV_OK != status)
            goto failed;

        //
        // Feature requested for RM unlinked SLI:
        // Clients can pass an allocation flag to the device or VA space constructor
        // so that mappings and allocations will fail without an explicit address.
        //
        pGVAS = dynamicCast(pVAS, OBJGVASPACE);
        if (pGVAS != NULL)
        {
            if ((pGVAS->flags & VASPACE_FLAGS_REQUIRE_FIXED_OFFSET) &&
                !(pVidHeapAlloc->flags & NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE))
            {
                status = NV_ERR_INVALID_ARGUMENT;
                NV_PRINTF(LEVEL_ERROR, "The VA space requires all allocations to specify a fixed address\n");
                goto failed;
            }
        }

        status = vaspaceFillAllocParams(pVAS, pFbAllocInfo,
                                        &pFbAllocInfo->size, &align,
                                        &pVidHeapAlloc->rangeLo, &pVidHeapAlloc->rangeHi,
                                        &pageSizeLockMask, &flags);
        if (NV_OK != status)
        {
            NV_PRINTF(LEVEL_ERROR, "FillAllocParams failed.\n");
            DBG_BREAKPOINT();
        }
        else
        {
            NvU64 largestSupportedPageSize       = 0;
            NvU64 largestSupportedPageSizeBitIdx = 0;

            status = vaspaceAlloc(pVAS, pFbAllocInfo->size, align,
                                  pVidHeapAlloc->rangeLo, pVidHeapAlloc->rangeHi,
                                  pageSizeLockMask, flags, &pFbAllocInfo->offset);
            if (NV_OK != status)
            {
                NV_PRINTF(LEVEL_ERROR,
                          "VA Space alloc failed! Status Code: 0x%x Size: 0x%llx RangeLo: 0x%llx,"
                          " RangeHi: 0x%llx, pageSzLockMask: 0x%llx\n",
                          status, pFbAllocInfo->size,
                          pVidHeapAlloc->rangeLo, pVidHeapAlloc->rangeHi,
                          pageSizeLockMask);
                status = NV_ERR_INSUFFICIENT_RESOURCES;
                goto failed;
            }

            largestSupportedPageSizeBitIdx = pageSizeLockMask;
            HIGHESTBITIDX_64(largestSupportedPageSizeBitIdx);
            largestSupportedPageSize = NVBIT64(largestSupportedPageSizeBitIdx);
            memdescSetPageSize(pMemDesc, AT_GPU_VA, largestSupportedPageSize);

            memdescDescribe(pMemDesc, ADDR_VIRTUAL,
                            pFbAllocInfo->offset,
                            pFbAllocInfo->size);

            // Return alignment info.
            pFbAllocInfo->align        = align - 1;
            pVidHeapAlloc->alignment   = align;
        }
    }
    else
    {
        // Possibly dead code: IS_VIRTUAL and bSplitVAs are only enabled on legacy vGPU.
        memdescDescribe(pMemDesc, ADDR_VIRTUAL, memdescGetPte(pMemDesc, AT_GPU, 0),
            pMemDesc->Size);
    }

    //
    // Report default (any) page size for virtual allocations with no page size restriction.
    // Actual page size will be determined at map time.
    //
    if (FLD_TEST_DRF(OS32, _ATTR, _PAGE_SIZE, _DEFAULT, pFbAllocInfo->pageFormat->attr))
    {
        pFbAllocInfo->retAttr = FLD_SET_DRF(OS32, _ATTR, _PAGE_SIZE, _DEFAULT, pFbAllocInfo->retAttr);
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
    memmgrFreeHwResources(pGpu, pMemoryManager, pFbAllocInfo);

    if (bAllocedMemDesc)
    {
        memdescDestroy(pAllocRequest->pMemDesc);
        pAllocRequest->pMemDesc = NULL;
    }

    return status;
}

/*
 * @brief Interface to vaspaceReserveMempool to reserve PMA memory for page tables
 */
NV_STATUS virtmemReserveMempool_IMPL
(
    VirtualMemory *pVirtualMemory,
    OBJGPU        *pGpu,
    Device        *pDevice,
    NvU64          size,
    NvU64          pageSizeMask
)
{
    RsClient   *pClient = RES_GET_CLIENT(pVirtualMemory);
    OBJVASPACE *pVAS    = NULL;
    NvU32       mempoolFlags = VASPACE_RESERVE_FLAGS_NONE;

    //
    // Reject mappings for a legacy NV01_MEMORY_SYSTEM_DYNAMIC
    // object silently.
    //
    if (pVirtualMemory->hVASpace == NV_MEMORY_VIRTUAL_SYSMEM_DYNAMIC_HVASPACE)
    {
        return NV_ERR_INVALID_OBJECT;
    }

    if (pVirtualMemory->bOptimizePageTableMempoolUsage)
    {
        mempoolFlags = VASPACE_RESERVE_FLAGS_ALLOC_UPTO_TARGET_LEVEL_ONLY;
    }

    NV_ASSERT_OK_OR_RETURN(
        vaspaceGetByHandleOrDeviceDefault(pClient, RES_GET_HANDLE(pDevice),
                                          pVirtualMemory->hVASpace, &pVAS));

    return vaspaceReserveMempool(pVAS, pGpu, pDevice,
                                 size, pageSizeMask, mempoolFlags);
}

/*!
 * @brief Does this VirtualMemory object use the specified hVASpace?
 */
NvBool
virtmemMatchesVASpace_IMPL
(
    VirtualMemory *pVirtualMemory,
    NvHandle hClient,
    NvHandle hVASpace
)
{
    return (RES_GET_CLIENT_HANDLE(pVirtualMemory) == hClient) && (pVirtualMemory->hVASpace == hVASpace);
}

/*!
 * @brief Helper to look up a VirtualMemory object
 */
NV_STATUS
virtmemGetByHandleAndDevice_IMPL
(
    RsClient          *pClient,
    NvHandle           hMemory,
    NvHandle           hDevice,
    VirtualMemory    **ppVirtualMemory
)
{
    Memory *pMemory;

    NV_CHECK_OK_OR_RETURN(LEVEL_SILENT,
        memGetByHandleAndDevice(pClient, hMemory, hDevice, &pMemory));

    *ppVirtualMemory = dynamicCast(pMemory, VirtualMemory);

    return (*ppVirtualMemory != NULL) ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
}

/*!
 * @brief Create a CPU mapping in addition to the DMA mapping
 */
static NV_STATUS
_virtmemAllocKernelMapping
(
    OBJGPU               *pGpu,
    OBJVASPACE           *pVAS,
    CLI_DMA_MAPPING_INFO *pDmaMappingInfo,
    NvU64                 offset,
    NvU64                 size,
    Memory               *pMemoryInfo
)
{
    NV_STATUS  status              = NV_OK;
    NvBool     bCoherentCpuMapping = pGpu->getProperty(pGpu, PDB_PROP_GPU_COHERENT_CPU_MAPPING);
    NvU32      gpuSubDevInst;
    RmPhysAddr bar1PhysAddr;

    SLI_LOOP_START(SLI_LOOP_FLAGS_NONE)

    gpuSubDevInst = gpumgrGetSubDeviceInstanceFromGpu(pGpu);
    if (bCoherentCpuMapping)
    {
        // Use a temp pointer to prevent overwriting the previous pointer by accident
        MEMORY_DESCRIPTOR *pMemDesc      = memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu);
        KernelBus         *pKernelBus    = GPU_GET_KERNEL_BUS(pGpu);

        NV_PRINTF(LEVEL_INFO,
                  "Allocating coherent link mapping. length=%lld, memDesc->size=%lld\n",
                  size, pDmaMappingInfo->pMemDesc->Size);

        NV_ASSERT(pGpu->getProperty(pGpu, PDB_PROP_GPU_ATS_SUPPORTED));

        status = kbusMapCoherentCpuMapping_HAL(pGpu, pKernelBus, pMemDesc, offset, size,
                                               NV_PROTECT_READ_WRITE,
                                               &pDmaMappingInfo->KernelVAddr[gpuSubDevInst],
                                               &pDmaMappingInfo->KernelPriv);
    }
    else
    {
        //
        // Allocate GPU virtual address space for the video memory region
        // for those GPUs that support it.
        //
        pDmaMappingInfo->FbApertureLen[gpuSubDevInst] = pDmaMappingInfo->pMemDesc->Size;
        if (RMCFG_FEATURE_PLATFORM_GSP)
        {
            status = osMapSystemMemory(pMemoryInfo->pMemDesc,
                                       offset,
                                       pDmaMappingInfo->pMemDesc->Size,
                                       NV_TRUE /*Kernel*/,
                                       NV_PROTECT_READ_WRITE,
                                       (NvP64 *) &pDmaMappingInfo->KernelVAddr[gpuSubDevInst],
                                       (NvP64 *) &pDmaMappingInfo->KernelPriv);

            if (status != NV_OK)
            {
                pDmaMappingInfo->FbApertureLen[gpuSubDevInst] = 0;
                pDmaMappingInfo->FbAperture[gpuSubDevInst]    = 0;
                pDmaMappingInfo->KernelPriv                   = 0;
                SLI_LOOP_BREAK;
            }
        }
        else
        {
            KernelBus *pKernelBus = GPU_GET_KERNEL_BUS(pGpu);
            Device *pDevice = NULL;
            CALL_CONTEXT *pCallContext = resservGetTlsCallContext();
            if ((pCallContext != NULL) && (pCallContext->pClient != NULL))
            {
                RsResourceRef *pDeviceRef = NULL;

                status = refFindAncestorOfType(pCallContext->pResourceRef,
                                               classId(Device), &pDeviceRef);
                if (status == NV_OK)
                {
                    pDevice = dynamicCast(pDeviceRef->pResource, Device);
                }
            }

            status = kbusMapFbApertureSingle(pGpu, pKernelBus,
                                             pMemoryInfo->pMemDesc, offset,
                                             &pDmaMappingInfo->FbAperture[gpuSubDevInst],
                                             &pDmaMappingInfo->FbApertureLen[gpuSubDevInst],
                                             BUS_MAP_FB_FLAGS_MAP_UNICAST, pDevice);

            if (status != NV_OK)
            {
                pDmaMappingInfo->FbApertureLen[gpuSubDevInst] = 0;
                pDmaMappingInfo->FbAperture[gpuSubDevInst]    = 0;
                SLI_LOOP_BREAK;
            }

            bar1PhysAddr = gpumgrGetGpuPhysFbAddr(pGpu) + pDmaMappingInfo->FbAperture[gpuSubDevInst];
            status = osMapPciMemoryKernelOld(pGpu, bar1PhysAddr,
                                             pDmaMappingInfo->pMemDesc->Size,
                                             NV_PROTECT_READ_WRITE,
                                             &pDmaMappingInfo->KernelVAddr[gpuSubDevInst],
                                             NV_MEMORY_WRITECOMBINED);
        }
    }

    if (status != NV_OK)
    {
        SLI_LOOP_BREAK;
    }

    SLI_LOOP_END

    if (status != NV_OK)
    {
        _virtmemFreeKernelMapping(pGpu, pDmaMappingInfo);
    }

    return status;
}
/*!
 * @brief Free CPU mapping
 */
static void
_virtmemFreeKernelMapping
(
    OBJGPU               *pGpu,
    CLI_DMA_MAPPING_INFO *pDmaMappingInfo
)
{
    NvU32    gpuSubDevInst;
    NvBool   bCoherentCpuMapping = pGpu->getProperty(pGpu, PDB_PROP_GPU_COHERENT_CPU_MAPPING);

    SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)

    gpuSubDevInst = gpumgrGetSubDeviceInstanceFromGpu(pGpu);

    // Unmap a kernel CPU mapping if one exists
    if (pDmaMappingInfo->KernelVAddr[gpuSubDevInst] != NULL)
    {
        if (bCoherentCpuMapping)
        {
            KernelBus         *pKernelBus = GPU_GET_KERNEL_BUS(pGpu);
            MEMORY_DESCRIPTOR *pMemDesc   = memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu);
            kbusUnmapCoherentCpuMapping_HAL(pGpu, pKernelBus, pMemDesc, pDmaMappingInfo->KernelVAddr[gpuSubDevInst],
                                            pDmaMappingInfo->KernelPriv);
        }
        else
        {
            osUnmapPciMemoryKernelOld(pGpu, pDmaMappingInfo->KernelVAddr[gpuSubDevInst]);
        }

        pDmaMappingInfo->KernelVAddr[gpuSubDevInst] = NULL;
    }

    // Unmap the FB aperture mapping if one exists
    if ((pDmaMappingInfo->FbApertureLen[gpuSubDevInst]) && (!bCoherentCpuMapping))
    {
        if (RMCFG_FEATURE_PLATFORM_GSP)
        {
            // This is a no-op in GSP, but document it here as code in case it changes.
            osUnmapSystemMemory(pDmaMappingInfo->pMemDesc,
                                NV_TRUE /*Kernel*/,
                                (NvP64)pDmaMappingInfo->FbAperture[gpuSubDevInst],
                                NV_PTR_TO_NvP64(pDmaMappingInfo->KernelPriv));
        }
        else
        {
            KernelBus *pKernelBus = GPU_GET_KERNEL_BUS(pGpu);
            kbusUnmapFbApertureSingle(pGpu,
                                      pKernelBus,
                                      pDmaMappingInfo->pMemDesc,
                                      pDmaMappingInfo->FbAperture[gpuSubDevInst],
                                      pDmaMappingInfo->FbApertureLen[gpuSubDevInst],
                                      BUS_MAP_FB_FLAGS_MAP_UNICAST);
        }
        pDmaMappingInfo->FbAperture[gpuSubDevInst] = 0;
        pDmaMappingInfo->FbApertureLen[gpuSubDevInst] = 0;
        pDmaMappingInfo->KernelPriv = 0;
    }

    SLI_LOOP_END
}

/*!
 * @brief Map an object into a VirtualMemory object
 */
/* SPDX-License-Identifier: MIT */
#if defined(NV_SUNOS)
static volatile NvU32 vmmCheckedMappings;
NvBool virtmemCheckedMappingsPending(void)
{
    return portAtomicOrU32(&vmmCheckedMappings, 0) != 0;
}
NvBool virtmemSelectedMapperChecked(RsResourceRef *ref)
{
    Memory *memory;
    if (ref == NULL || dynamicCast(ref->pResource, VirtualMemory) == NULL) return NV_FALSE;
    memory = dynamicCast(ref->pResource, Memory);
    return memory != NULL && memory->pGpu != NULL && IsTU102(memory->pGpu);
}
enum {
    ILLUMOS_WATCHDOG_DEVICE = 0x31415903,
    ILLUMOS_WATCHDOG_MEMORY = 0x3141590e,
    ILLUMOS_WATCHDOG_VIRTUAL = 0x3141590f
};
#define ILLUMOS_WATCHDOG_PENDING_KEY 0x7000000000000000ULL

NvBool
virtmemMap40ExperimentalInterMap
(
    RsResourceRef *mapper,
    RsResourceRef *mappable,
    RsResourceRef *context,
    NvU64 offset,
    NvU64 length,
    NvU32 flags,
    NvU32 flags2
)
{
    VirtualMemory *vm;
    Memory *vmMemory;
    Memory *srcMemory;
    OBJGPU *gpu;
    NvBool map40Shape;
    NvBool map50a0Shape;

    if (mapper == NULL || mappable == NULL || context == NULL ||
        context->externalClassId != NV01_DEVICE_0 ||
        mapper->pParentRef != context || mappable->pParentRef != context ||
        offset != 0 || flags2 != 0)
        return NV_FALSE;

    map40Shape = mapper->externalClassId == NV01_MEMORY_VIRTUAL &&
        mappable->externalClassId == NV01_MEMORY_LOCAL_USER &&
        length == 0x10000 && flags == 0;
    /* These are the complete class-50a0 requests observed between the first
     * real GL context and its failed FBO allocation.  Keep this an exact
     * experiment rather than accepting arbitrary sizes or map flags. */
    map50a0Shape = mapper->externalClassId == NV50_MEMORY_VIRTUAL &&
        ((mappable->externalClassId == NV01_MEMORY_SYSTEM &&
          flags == 0 &&
          (length == 0x1000 || length == 0x20000 || length == 0x80000)) ||
         (mappable->externalClassId == NV01_MEMORY_SYSTEM &&
          flags == 0x110 && length == 0x3000) ||
         (mappable->externalClassId == NV01_MEMORY_LOCAL_USER &&
          flags == 0 && (length == 0x10000 || length == 0x80000)));
    if (!map40Shape && !map50a0Shape)
        return NV_FALSE;

    vm = dynamicCast(mapper->pResource, VirtualMemory);
    vmMemory = dynamicCast(mapper->pResource, Memory);
    srcMemory = dynamicCast(mappable->pResource, Memory);
    if (vm == NULL || vmMemory == NULL || srcMemory == NULL ||
        (gpu = vmMemory->pGpu) == NULL || srcMemory->pGpu != gpu ||
        !IsTU102(gpu) || IS_VIRTUAL(gpu) || !IS_GSP_CLIENT(gpu) ||
        IS_MIG_IN_USE(gpu) || gpuIsCCFeatureEnabled(gpu) ||
        IsSLIEnabled(gpu) || gpu->pGpuArch->bGpuArchIsZeroFb ||
        !gpuIsSplitVasManagementServerClientRmEnabled(gpu) ||
        vmMemory->pMemDesc == NULL ||
        vmMemory->pMemDesc->_addressSpace != ADDR_VIRTUAL ||
        srcMemory->pMemDesc == NULL ||
        srcMemory->pMemDesc->Size < length)
        return NV_FALSE;

    if (map40Shape)
        return vmMemory->bRpcAlloc &&
            srcMemory->pMemDesc->_addressSpace == ADDR_FBMEM;

    if (vmMemory->bRpcAlloc || vmMemory->pMemDesc->Allocated != 0 ||
        vmMemory->pMemDesc->RefCount != 1 || srcMemory->bRpcAlloc ||
        !srcMemory->bConstructed || srcMemory->RefCount != 1 ||
        srcMemory->pHwResource != NULL ||
        srcMemory->KernelVAddr != NvP64_NULL)
        return NV_FALSE;

    if (mappable->externalClassId == NV01_MEMORY_SYSTEM)
        return srcMemory->pMemDesc->_addressSpace == ADDR_SYSMEM;

    return srcMemory->pMemDesc->_addressSpace == ADDR_FBMEM;
}

static NvBool
_virtmemWatchdogHybridMapperChecked(RsResourceRef *ref, NvU64 offset,
                                    NvU32 flags)
{
    Memory *memory;
    OBJGPU *gpu;

    if (ref == NULL || ref->hResource != ILLUMOS_WATCHDOG_VIRTUAL ||
        ref->externalClassId != NV01_MEMORY_VIRTUAL || offset != 0 ||
        flags != DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE))
        return NV_FALSE;
    memory = dynamicCast(ref->pResource, Memory);
    if (memory == NULL || (gpu = memory->pGpu) == NULL ||
        !IsTU102(gpu) || !IS_GSP_CLIENT(gpu) || IS_VIRTUAL(gpu) ||
        IS_MIG_IN_USE(gpu) || gpuIsCCFeatureEnabled(gpu) ||
        IsSLIEnabled(gpu) || gpu->pGpuArch->bGpuArchIsZeroFb ||
        !gpuIsSplitVasManagementServerClientRmEnabled(gpu) ||
        !memory->bRpcAlloc || memory->pMemDesc == NULL ||
        memory->pMemDesc->_addressSpace != ADDR_VIRTUAL ||
        memory->pMemDesc->Size == 0 ||
        memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0) != 0)
        return NV_FALSE;
    return NV_TRUE;
}
NV_STATUS virtmemCheckedMapKey(RsResourceRef *ref, NvU64 offset, NvU32 flags,
                               NvU64 *key)
{
    VirtualMemory *vm;
    Memory *memory;
    NvU64 base;
    if (key == NULL || !virtmemSelectedMapperChecked(ref))
        return NV_ERR_NOT_SUPPORTED;
    if (FLD_TEST_DRF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE, flags)) {
        *key = offset;
        return NV_OK;
    }
    vm = dynamicCast(ref->pResource, VirtualMemory);
    memory = dynamicCast(ref->pResource, Memory);
    if (vm == NULL || memory == NULL ||
        memory->pMemDesc == NULL ||
        memory->pMemDesc->_addressSpace != ADDR_VIRTUAL ||
        !gpuIsSplitVasManagementServerClientRmEnabled(memory->pGpu))
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_INTERMAP_DIAG K00 client=0x%x mapper=0x%x class=0x%x offset=0x%llx flags=0x%x fixed=0 vm=%u memory=%u rpc=%u memdesc=%u as=%u split=%u\n",
            ref->pClient != NULL ? ref->pClient->hClient : 0,
            ref->hResource, ref->externalClassId, offset, flags,
            vm != NULL, memory != NULL,
            memory != NULL ? memory->bRpcAlloc : 0,
            memory != NULL && memory->pMemDesc != NULL,
            memory != NULL && memory->pMemDesc != NULL ?
                memory->pMemDesc->_addressSpace : 0,
            memory != NULL && memory->pGpu != NULL ?
                gpuIsSplitVasManagementServerClientRmEnabled(memory->pGpu) : 0);
        return NV_ERR_NOT_SUPPORTED;
    }
    if (memory->bRpcAlloc &&
        !_virtmemWatchdogHybridMapperChecked(ref, offset, flags))
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_MAP40_DIAG G01 client=0x%x mapper=0x%x class=0x%x parent=0x%x hvas=0x%x rpc=%u addrspace=%u size=0x%llx split=%u gsp=%u offset=0x%llx flags=0x%x fixed=%u\n",
            ref->pClient != NULL ? ref->pClient->hClient : 0,
            ref->hResource, ref->externalClassId,
            ref->pParentRef != NULL ? ref->pParentRef->hResource : 0,
            vm->hVASpace, memory->bRpcAlloc,
            memory->pMemDesc->_addressSpace,
            memory->pMemDesc->Size,
            gpuIsSplitVasManagementServerClientRmEnabled(memory->pGpu),
            IS_GSP_CLIENT(memory->pGpu), offset, flags,
            FLD_TEST_DRF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE, flags));
        return NV_ERR_NOT_SUPPORTED;
    }
    if (memory->bRpcAlloc)
    {
        *key = ILLUMOS_WATCHDOG_PENDING_KEY;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_WATCHDOG_HYBRID W00 mapper=0x%x pending=0x%llx owner-before-map=1\n",
            ref->hResource, *key);
        return NV_OK;
    }
    base = memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0);
    if (offset > NV_U64_MAX - base)
        return NV_ERR_INVALID_OFFSET;
    *key = base + offset;
    return NV_OK;
}
NV_STATUS virtmemCheckedMapFinalKey(RsResourceRef *ref, NvU64 *key,
                                    void *token)
{
    VirtualMemory *vm;
    CLI_DMA_MAPPING_INFO *map;
    CLI_DMA_MAPPING_INFO *owned = NULL;
    PNODE node;

    if (ref == NULL || key == NULL || token == NULL ||
        (vm = dynamicCast(ref->pResource, VirtualMemory)) == NULL ||
        vm->pDmaMappingList == NULL)
        return NV_ERR_OBJECT_NOT_FOUND;
    btreeEnumStart(0, &node, vm->pDmaMappingList);
    while (node != NULL)
    {
        map = node->Data;
        while (map != NULL)
        {
            if (map->checkedOwnerToken == token)
            {
                if (owned != NULL)
                    return NV_ERR_INVALID_STATE;
                owned = map;
            }
            map = map->pNext;
        }
        btreeEnumNext(&node, vm->pDmaMappingList);
    }
    if (owned == NULL)
        return NV_ERR_OBJECT_NOT_FOUND;
    if (owned->checkedHybrid)
    {
        *key = owned->checkedKey;
        return NV_OK;
    }
    if (!owned->map40Experimental || !owned->map40PendingFinalize)
        return NV_ERR_OBJECT_NOT_FOUND;
    /* Keep the CLI record at the pending key until Resource Server has moved
     * its matching record.  Finalization moves the CLI record only after the
     * RS move succeeds, so either side can be rolled back without orphaning
     * the other. */
    *key = owned->checkedPhase == VMM_PHASE_MAPPED ?
           owned->DmaOffset : owned->checkedKey;
    return NV_OK;
}

static CLI_DMA_MAPPING_INFO *_virtmemMap40ByFinalOffset(
    VirtualMemory *vm, NvU64 key, NvU32 mask)
{
    CLI_DMA_MAPPING_INFO *map;
    CLI_DMA_MAPPING_INFO *owned = NULL;
    PNODE node;

    if (vm == NULL || vm->pDmaMappingList == NULL)
        return NULL;

    /* An address may also appear as the selected VA of a failed transaction
     * that is still registered at the pending key.  The mapping registered at
     * the requested key is the authoritative owner; only search selected VAs
     * when no exact CLI registration exists. */
    map = intermapGetDmaMappingExact(vm, key, mask);
    if (map != NULL)
        return map;

    btreeEnumStart(0, &node, vm->pDmaMappingList);
    while (node != NULL)
    {
        map = node->Data;
        while (map != NULL)
        {
            if (map->map40Experimental && map->DmaOffset == key &&
                map->gpuMask == mask)
            {
                if (owned != NULL)
                    return NULL;
                owned = map;
            }
            map = map->pNext;
        }
        btreeEnumNext(&node, vm->pDmaMappingList);
    }
    return owned;
}
NV_STATUS virtmemCheckUseChecked(RsResourceRef *ref)
{
    VirtualMemory *vm;
    CLI_DMA_MAPPING_INFO *map;
    PNODE node;
    if (!virtmemSelectedMapperChecked(ref)) return NV_OK;
    vm = dynamicCast(ref->pResource, VirtualMemory);
    if (vm->pDmaMappingList == NULL) return NV_OK;
    btreeEnumStart(0, &node, vm->pDmaMappingList);
    while (node != NULL)
    {
        map = node->Data;
        while (map != NULL)
        {
            /* A finalized checked mapping is usable only while every checked
             * owner remains fully mapped.  UNMAP_SENT deliberately stays
             * reachable to teardown, but cannot be admitted to consumers. */
            if ((map->checkedPhase != 0 &&
                 map->checkedPhase != VMM_PHASE_MAPPED) ||
                (map->checkedGenericTeardown &&
                 map->checkedDmaRetireRequired))
                return NV_ERR_STATE_IN_USE;
            map = map->pNext;
        }
        btreeEnumNext(&node, vm->pDmaMappingList);
    }
    return NV_OK;
}
static NV_STATUS _vmmGpuContract(OBJGPU *gpu, Memory *memory)
{
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG G00 write=%u gpu_lock=%u device_lock=%u priv=%u tu102=%u virtual=%u gsp=%u cc=%u zerofb=%u sli=%u rpcalloc=%u split=%u\n",
        rmapiLockIsWriteOwner(), rmGpuLockIsOwner(),
        rmDeviceGpuLockIsOwner(gpu->gpuInstance),
        NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu)) != NULL, IsTU102(gpu),
        IS_VIRTUAL(gpu), IS_GSP_CLIENT(gpu), gpuIsCCFeatureEnabled(gpu),
        gpu->pGpuArch->bGpuArchIsZeroFb, IsSLIEnabled(gpu), memory->bRpcAlloc,
        gpuIsSplitVasManagementServerClientRmEnabled(gpu));
    if (!rmapiLockIsWriteOwner() || (!rmGpuLockIsOwner() &&
        !rmDeviceGpuLockIsOwner(gpu->gpuInstance))) return NV_ERR_INVALID_LOCK_STATE;
    if (NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu)) == NULL) return NV_ERR_INVALID_STATE;
    if (!IsTU102(gpu) || IS_VIRTUAL(gpu) || !IS_GSP_CLIENT(gpu) ||
        gpuIsCCFeatureEnabled(gpu) || gpu->pGpuArch->bGpuArchIsZeroFb ||
        IsSLIEnabled(gpu) || !memory->bRpcAlloc ||
        gpuIsSplitVasManagementServerClientRmEnabled(gpu)) return NV_ERR_NOT_SUPPORTED;
    return NV_OK;
}
/* Diagnostic-only admission for the normal TU102 split-VAS FB-alias request.
 * It deliberately stops before ownership publication or any PTE/RPC update. */
static NV_STATUS _vmmFbShapeObserveContract(OBJGPU *gpu, Memory *memory)
{
    if (!rmapiLockIsWriteOwner() || (!rmGpuLockIsOwner() &&
        !rmDeviceGpuLockIsOwner(gpu->gpuInstance))) return NV_ERR_INVALID_LOCK_STATE;
    if (NV_GET_NV_PRIV(NV_GET_NV_STATE(gpu)) == NULL) return NV_ERR_INVALID_STATE;
    if (!IsTU102(gpu) || IS_VIRTUAL(gpu) || !IS_GSP_CLIENT(gpu) ||
        gpuIsCCFeatureEnabled(gpu) || gpu->pGpuArch->bGpuArchIsZeroFb ||
        IsSLIEnabled(gpu) ||
        !gpuIsSplitVasManagementServerClientRmEnabled(gpu))
        return NV_ERR_NOT_SUPPORTED;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG G01 shape-observe rpcalloc=%u split=1\n",
        memory->bRpcAlloc);
    return NV_OK;
}
/* A selected view has one root allocation owner plus this one subdescriptor.
 * Its IOVA submapping borrows the existing root binding. Releasing this view
 * must NOT unbind that root or invoke a fallible backing/cache destructor. */
static NV_STATUS _vmmViewCheck(MEMORY_DESCRIPTOR *m)
{
    MEMORY_DESCRIPTOR *root;
    PIOVAMAPPING sub, parent;
    if (m == NULL || (root = m->_pParentDescriptor) == NULL ||
        m->RefCount != 1 || m->Allocated != 0 || m->childDescriptorCnt != 0 ||
        m->_addressSpace != ADDR_SYSMEM || m->subMemOffset != 0 ||
        m->Size != root->Size || memdescGetMemData(m) != NULL ||
        m->_pMemDataReleaseCallback != NULL || memdescGetDestroyCallbackList(m) != NULL ||
        m->_pInternalMapping != NULL || m->_pStandbyBuffer != NULL || m->bDeferredFree ||
        memdescHasSubDeviceMemDescs(m) || root->_pParentDescriptor != NULL ||
        root->RefCount != 2 || root->Allocated != 1 || root->childDescriptorCnt != 1 ||
        root->_pMemDataReleaseCallback != NULL || memdescGetDestroyCallbackList(root) != NULL ||
        root->_pInternalMapping != NULL || root->_pStandbyBuffer != NULL || root->bDeferredFree)
        return NV_ERR_NOT_SUPPORTED;
    sub = m->_pIommuMappings; parent = root->_pIommuMappings;
    if (sub == NULL || parent == NULL || sub->refcount != 1 ||
        sub->link.pParent != parent || parent->refcount != 2 ||
        parent->link.pChildren != sub || sub->pNext != NULL || parent->pNext != NULL ||
        sub->pPhysMemDesc != m || parent->pPhysMemDesc != root ||
        sub->iovaspaceId != parent->iovaspaceId || iovaspaceFromMapping(sub) == NULL)
        return NV_ERR_NOT_SUPPORTED;
    return NV_OK;
}
static NV_STATUS _vmmReleaseViewChecked(MEMORY_DESCRIPTOR **owner)
{
    MEMORY_DESCRIPTOR *m = *owner;
    NV_STATUS status = _vmmViewCheck(m);
    if (status != NV_OK) return status;
    status = iovaspaceReleaseExclusiveSubmappingChecked(iovaspaceFromMapping(m->_pIommuMappings),
                                                       m->_pIommuMappings);
    if (status != NV_OK) return status;
    /* memdescDestroy now has no IOVA/callback/backing owner to release. Its
     * parent reference drops 2->1, so the real Memory still owns the backing. */
    memdescDestroy(m); *owner = NULL;
    return NV_OK;
}
/* SPDX-License-Identifier: MIT */
#if defined(NV_SUNOS)
/* This selected descriptor borrows the GPU's fixed FB aperture.  It owns no
 * PMA allocation, heap extent, OS backing, IOMMU mapping, or release callback.
 * The Memory resource and its hardware-resource owner keep the aperture alive. */
static NV_STATUS _vmmFbRootCheck(MEMORY_DESCRIPTOR *root, OBJGPU *gpu, NvU32 refs)
{
    if (root == NULL || root->pGpu != gpu || root->_addressSpace != ADDR_FBMEM ||
        root->Allocated != 0 || root->RefCount != refs || root->DupCount != 1 ||
        root->_pParentDescriptor != NULL || root->childDescriptorCnt != refs - 1 ||
        root->_pIommuMappings != NULL || root->pPmaAllocInfo != NULL ||
        root->pHeap != NULL || root->Size == 0 ||
        memdescGetMemData(root) != NULL || root->_pMemDataReleaseCallback != NULL ||
        memdescGetDestroyCallbackList(root) != NULL || root->_pInternalMapping != NULL ||
        root->_pStandbyBuffer != NULL || root->bDeferredFree ||
        memdescHasSubDeviceMemDescs(root) || memdescIsEgm(root) ||
        memdescGetGpuCacheAttrib(root) != NV_MEMORY_CACHED ||
        memdescGetGpuP2PCacheAttrib(root) != NV_MEMORY_UNCACHED)
        return NV_ERR_NOT_SUPPORTED;
    return NV_OK;
}
static NV_STATUS _vmmFbViewCheck(MEMORY_DESCRIPTOR *view)
{
    if (view == NULL || view->_pParentDescriptor == NULL ||
        view->_addressSpace != ADDR_FBMEM || view->Allocated != 0 ||
        view->RefCount != 1 || view->childDescriptorCnt != 0 ||
        view->_pIommuMappings != NULL || view->pPmaAllocInfo != NULL ||
        view->subMemOffset != 0 || view->Size != view->_pParentDescriptor->Size ||
        memdescGetMemData(view) != NULL || view->_pMemDataReleaseCallback != NULL ||
        memdescGetDestroyCallbackList(view) != NULL || view->_pInternalMapping != NULL ||
        view->_pStandbyBuffer != NULL || view->bDeferredFree ||
        memdescHasSubDeviceMemDescs(view)) return NV_ERR_NOT_SUPPORTED;
    return _vmmFbRootCheck(view->_pParentDescriptor, view->pGpu, 2);
}
static NV_STATUS _vmmReleaseFbViewChecked(MEMORY_DESCRIPTOR **owner)
{
    NV_STATUS status = _vmmFbViewCheck(*owner);
    if (status != NV_OK) return status;
    /* Unallocated, no IOVA/callback/OS owner. This drops only the borrowed
     * metadata view and parent ref 2->1. The hardware-resource descriptor is
     * still Memory-owned. */
    memdescDestroy(*owner); *owner = NULL;
    return NV_OK;
}
#endif

/* Cache57 preserves the requested CPU policy for these internal buffers.
 * The original push-buffer and notifier path admits only cached or uncached
 * roots.  The cleanup40 path separately admits the one observed full-range
 * write-combined root.  Every selected root remains GPU-uncached and
 * P2P-uncached.  The Memory resource owns the allocation and MemData; this
 * path owns only one range subdescriptor and the local GPU VA mapping. */
#define VMM_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL

/* The WC46 LX EGL setup submits one four-page write-combined buffer with
 * exactly the kernel-map and explicit-4K flags (0x120).  It does not set the
 * cache-snoop bit. Keep its descriptor admission in one exact predicate
 * shared by map and unmap so teardown cannot silently accept a wider shape. */
static NvBool
_vmmLocalSysFourPageWcShape(NvU32 flags, NvU32 flags2, NvU64 length,
                            NvU64 rootSize, NvU64 viewSize,
                            NvU32 cpuCache)
{
    NvU32 kernelFlags = DRF_DEF(OS46, _FLAGS, _KERNEL_MAPPING, _ENABLE);
    NvU32 page4kFlags = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB);

    return flags == (kernelFlags | page4kFlags) &&
        flags2 == 0 &&
        length == VMM_LOCAL_SYS_FOUR_PAGE_WC_LENGTH &&
        length == 4 * RM_PAGE_SIZE &&
        (length & (RM_PAGE_SIZE - 1)) == 0 &&
        rootSize == length && viewSize == length &&
        cpuCache == NV_MEMORY_WRITECOMBINED;
}

static NvBool
_vmmLocalSysFourPageWcRequestShape(NvU32 flags, NvU32 flags2,
                                   NvU64 offset, NvU64 dmaOffset,
                                   NvU64 length, NvU64 rootSize,
                                   NvU64 viewSize, NvU32 cpuCache)
{
    return offset == 0 && dmaOffset == 0 &&
        _vmmLocalSysFourPageWcShape(flags, flags2, length, rootSize,
                                    viewSize, cpuCache);
}

static NvBool
_vmmLocalSysExactLeafRange(NvU64 base, NvU64 length, NvU64 pageSize)
{
    return pageSize != 0 && (pageSize & (pageSize - 1)) == 0 &&
        length != 0 &&
        (base & (pageSize - 1)) == 0 &&
        (length & (pageSize - 1)) == 0 &&
        base <= NV_U64_MAX - length;
}

static NvBool
_vmmLocalSysLeafSpan(NvU64 base, NvU64 length, NvU64 pageSize,
                     NvU64 *mappedLength)
{
    NvU64 rounded;

    if (mappedLength == NULL || pageSize == 0 ||
        (pageSize & (pageSize - 1)) != 0 || length == 0 ||
        (base & (pageSize - 1)) != 0 ||
        length > NV_U64_MAX - (pageSize - 1))
        return NV_FALSE;
    rounded = (length + pageSize - 1) & ~(pageSize - 1);
    if (rounded == 0 || base > NV_U64_MAX - rounded)
        return NV_FALSE;
    *mappedLength = rounded;
    return NV_TRUE;
}

static NvBool
_vmmLocalSysPageRangeValid(NvU64 base, NvU64 length)
{
    return _vmmLocalSysExactLeafRange(base, length, RM_PAGE_SIZE);
}

/* A checked PTE mapping must acquire its consumer barrier before any
 * dmaFreeMap attempt, including rollback after a kernel CPU-map failure.
 * Leave the flag clear on admission failure so an identical retry repeats
 * the barrier instead of entering leaf teardown with an unproved channel
 * state. */
static NV_STATUS
_vmmLocalSysAdmitTeardownChecked(RsClient *client, OBJGPU *gpu,
                                 OBJVASPACE *scope,
                                 CLI_DMA_MAPPING_INFO *map,
                                 NvBool checkedPteMapping)
{
    NV_STATUS status;

    if (checkedPteMapping && !client->bDisabled)
        status = kchannelAdmitActiveVaUnmapChecked(client, gpu, scope);
    else
        status = kchannelAdmitVaRetireChecked(client, gpu, scope);
    if (status == NV_OK && checkedPteMapping)
        map->checkedPteTeardown = NV_TRUE;
    return status;
}

static NvBool _vmmLocalSysCacheCheckPolicy(MEMORY_DESCRIPTOR *desc,
                                           NvBool writeCombined)
{
    NvU32 cpu;

    if (desc == NULL)
        return NV_FALSE;
    cpu = memdescGetCpuCacheAttrib(desc);
    return (writeCombined ? cpu == NV_MEMORY_WRITECOMBINED :
            (cpu == NV_MEMORY_CACHED || cpu == NV_MEMORY_UNCACHED)) &&
        memdescGetGpuCacheAttrib(desc) == NV_MEMORY_UNCACHED &&
        memdescGetGpuP2PCacheAttrib(desc) == NV_MEMORY_UNCACHED;
}
static NV_STATUS _vmmLocalSysRootCheckPolicy(MEMORY_DESCRIPTOR *root,
                                              OBJGPU *gpu, NvU32 refs,
                                              NvBool writeCombined)
{
    if (root == NULL || root->pGpu != gpu ||
        root->_addressSpace != ADDR_SYSMEM || root->Allocated != 1 ||
        root->RefCount != refs || root->DupCount != 1 ||
        root->_pParentDescriptor != NULL ||
        root->childDescriptorCnt != refs - 1 ||
        root->_pIommuMappings != NULL || root->pPmaAllocInfo != NULL ||
        root->pHeap != NULL || root->Size == 0 ||
        memdescGetMemData(root) == NULL ||
        root->_pMemDataReleaseCallback != NULL ||
        memdescGetDestroyCallbackList(root) != NULL ||
        root->_pInternalMapping != NULL || root->_pStandbyBuffer != NULL ||
        root->bDeferredFree || memdescHasSubDeviceMemDescs(root) ||
        memdescIsEgm(root) ||
        memdescGetFlag(root, MEMDESC_FLAGS_CPU_ONLY) ||
        memdescGetFlag(root, MEMDESC_FLAGS_MAP_SYSCOH_OVER_BAR1) ||
        memdescGetFlag(root, MEMDESC_FLAGS_SKIP_IOMMU_MAPPING) ||
        !_vmmLocalSysCacheCheckPolicy(root, writeCombined))
        return NV_ERR_NOT_SUPPORTED;
    return NV_OK;
}
static NV_STATUS _vmmLocalSysRootCheck(MEMORY_DESCRIPTOR *root, OBJGPU *gpu,
                                       NvU32 refs)
{
    return _vmmLocalSysRootCheckPolicy(root, gpu, refs, NV_FALSE);
}
static NV_STATUS _vmmLocalSysViewCheckPolicy(MEMORY_DESCRIPTOR *view,
                                              NvBool writeCombined)
{
    MEMORY_DESCRIPTOR *root;
    NvU32 rootRefs = 2;
    if (view == NULL || (root = view->_pParentDescriptor) == NULL ||
        view->pGpu == NULL || view->_addressSpace != ADDR_SYSMEM ||
        view->Allocated != 0 || view->RefCount != 1 ||
        view->childDescriptorCnt != 0 || view->_pIommuMappings != NULL ||
        view->pPmaAllocInfo != NULL || view->pHeap != NULL ||
        view->subMemOffset != 0 || view->Size == 0 ||
        view->Size > root->Size || memdescGetMemData(view) != NULL ||
        view->_pMemDataReleaseCallback != NULL ||
        memdescGetDestroyCallbackList(view) != NULL ||
        view->_pInternalMapping != NULL || view->_pStandbyBuffer != NULL ||
        view->bDeferredFree || memdescHasSubDeviceMemDescs(view) ||
        !_vmmLocalSysCacheCheckPolicy(view, writeCombined))
        return NV_ERR_NOT_SUPPORTED;

    /* The observed cached 4 KiB kernel mapping has a second live child of
     * the same root.  Releasing this fully retired view changes the parent
     * from refs/children 3/2 to 2/1; it cannot release the root or the other
     * child.  Keep this admission exact.  Other cache modes, sizes, and
     * larger child sets remain unsupported. */
    if (!writeCombined && view->Size == RM_PAGE_SIZE &&
        view->Size == root->Size &&
        memdescGetCpuCacheAttrib(view) == NV_MEMORY_CACHED &&
        root->RefCount == 3 && root->childDescriptorCnt == 2)
        rootRefs = 3;

    return _vmmLocalSysRootCheckPolicy(root, view->pGpu, rootRefs,
                                       writeCombined);
}
static NV_STATUS _vmmLocalSysViewCheck(MEMORY_DESCRIPTOR *view)
{
    return _vmmLocalSysViewCheckPolicy(view, NV_FALSE);
}
static NV_STATUS
_vmmReleaseLocalSysViewCheckedPolicy(MEMORY_DESCRIPTOR **owner,
                                      NvBool writeCombined)
{
    NV_STATUS status = _vmmLocalSysViewCheckPolicy(*owner, writeCombined);
    if (status != NV_OK) return status;
    /* The checked local PTE/TLB operation and optional CPU unmap already
     * completed. Destroying this unallocated view only drops parent 2->1. */
    memdescDestroy(*owner);
    *owner = NULL;
    return NV_OK;
}

/* Observation only.  The 256 KiB write-combined allocations are submitted by
 * the client with cache flags zero.  Record the installed first and last PTE
 * without changing either the requested flags or the mapping. */
static void
_vmmLocalSysPteDiag56(OBJGPU *gpu, OBJVASPACE *scope,
                      CLI_DMA_MAPPING_INFO *map)
{
    NvU64 offsets[2];
    NvU32 endpoint;

    if (gpu == NULL || scope == NULL || map == NULL ||
        map->pMemDesc == NULL || map->Flags != 0 || map->Flags2 != 0 ||
        map->checkedLength != 0x40000 || map->pMemDesc->Size != 0x40000 ||
        memdescGetCpuCacheAttrib(map->pMemDesc) !=
            NV_MEMORY_WRITECOMBINED)
        return;

    offsets[0] = 0;
    offsets[1] = map->checkedLength - RM_PAGE_SIZE;
    for (endpoint = 0; endpoint < 2; endpoint++) {
        NV0080_CTRL_DMA_GET_PTE_INFO_PARAMS params = {0};
        RmPhysAddr actual = 0;
        RmPhysAddr expected;
        NV_STATUS status;
        NvU32 block;
        NvU32 blocks = 0;

        params.gpuAddr = map->DmaOffset + offsets[endpoint];
        params.skipVASpaceInit = NV_TRUE;
        expected = memdescGetPhysAddr(map->pMemDesc,
            VAS_ADDRESS_TRANSLATION(scope), offsets[endpoint]);
        status = vaspaceGetPteInfo(scope, gpu, &params, &actual);
        for (block = 0; block < NV0080_CTRL_DMA_GET_PTE_INFO_PTE_BLOCKS;
             block++) {
            NV0080_CTRL_DMA_PTE_INFO_PTE_BLOCK *pte =
                &params.pteBlocks[block];
            if (pte->pageSize == 0)
                continue;
            blocks++;
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE56 V00 endpoint=%u block=%u status=0x%x "
                "va=0x%llx expected=0x%llx actual=0x%llx "
                "page=0x%llx entry=0x%llx kind=0x%x flags=0x%x "
                "cpu_snoop=%u gpu_snoop=%u\n",
                endpoint, block, status, params.gpuAddr, expected, actual,
                pte->pageSize, pte->pteEntrySize, pte->kind,
                pte->pteFlags,
                memdescGetCpuCacheSnoop(map->pMemDesc),
                memdescGetGpuCacheSnoop(map->pMemDesc));
        }
        if (status != NV_OK || blocks == 0)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE56 V01 endpoint=%u status=0x%x va=0x%llx "
                "expected=0x%llx actual=0x%llx blocks=%u\n",
                endpoint, status, params.gpuAddr, expected, actual, blocks);
    }
}

static NV_STATUS _virtmemFbMapChecked(VirtualMemory *vm, RS_RES_MAP_TO_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    MEMORY_DESCRIPTOR *root = p->pSrcMemDesc;
    CLI_DMA_MAPPING_INFO *map = NULL;
    Memory *source = dynamicCast(p->pMemoryRef->pResource, Memory);
    NV_STATUS status = _vmmFbShapeObserveContract(p->pGpu, memory);
    NvU64 base, requestedPageSize;
    NvU32 fixedFlags = DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE);
    NvU32 pageSizeFlag = DRF_VAL(OS46, _FLAGS, _PAGE_SIZE, p->flags);
    NV_STATUS rootStatus;
    OBJVASPACE *scope = NULL;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F00 flags=0x%x flags2=0x%x page=%u offset=0x%llx length=0x%llx dma=0x%llx\n",
        p->flags, p->flags2, pageSizeFlag, p->offset, p->length, *p->pDmaOffset);
    if (status != NV_OK) return status;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F01 source=%u video=%u memeq=%u registered=%u rpcalloc=%u constructed=%u ref=%u hw=%u kva=%u\n",
        source != NULL, source != NULL && dynamicCast(source, VideoMemory) != NULL,
        source != NULL && source->pMemDesc == root,
        source != NULL && source->bRegisteredWithGsp,
        source != NULL && source->bRpcAlloc,
        source != NULL && source->bConstructed,
        source != NULL ? source->RefCount : 0,
        source != NULL && source->pHwResource != NULL,
        source != NULL && source->KernelVAddr != NvP64_NULL);
    /* The first real TU102 split-VAS FB alias is a plain Memory object with
     * a hardware-resource owner.  Admit only that exact observed shape for
     * further diagnostics; the unconditional stop below still forbids map. */
    if (source == NULL || dynamicCast(source, VideoMemory) != NULL ||
        source->pMemDesc != root || source->bRegisteredWithGsp ||
        source->bRpcAlloc || !source->bConstructed || source->RefCount != 1 ||
        source->pHwResource == NULL || source->KernelVAddr != NvP64_NULL) {
        return NV_ERR_NOT_SUPPORTED;
    }
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F01A plain-memory-shape-accepted local-experiment=1\n");
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F02A vmdesc=%u addrspace=%u allocated=%u ref=%u size=0x%llx base=0x%llx\n",
        memory->pMemDesc != NULL,
        memory->pMemDesc != NULL ? memory->pMemDesc->_addressSpace : 0,
        memory->pMemDesc != NULL ? memory->pMemDesc->Allocated : 0,
        memory->pMemDesc != NULL ? memory->pMemDesc->RefCount : 0,
        memory->pMemDesc != NULL ? memory->pMemDesc->Size : 0,
        memory->pMemDesc != NULL ? memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0) : 0);
    if (memory->pMemDesc == NULL || memory->pMemDesc->_addressSpace != ADDR_VIRTUAL) {
        NV_PRINTF(LEVEL_ERROR, "RTX615_FBMAP_DIAG F02 vmdesc=%u addrspace=%u\n",
            memory->pMemDesc != NULL,
            memory->pMemDesc != NULL ? memory->pMemDesc->_addressSpace : 0);
        return NV_ERR_NOT_SUPPORTED;
    }
    switch (pageSizeFlag) {
        case NVOS46_FLAGS_PAGE_SIZE_4KB:
            requestedPageSize = RM_PAGE_SIZE;
            break;
        case NVOS46_FLAGS_PAGE_SIZE_BIG:
            requestedPageSize = memdescGetPageSize(root, AT_GPU);
            if (requestedPageSize != RM_PAGE_SIZE_64K &&
                requestedPageSize != RM_PAGE_SIZE_128K)
                return NV_ERR_NOT_SUPPORTED;
            break;
        case NVOS46_FLAGS_PAGE_SIZE_HUGE:
            requestedPageSize = RM_PAGE_SIZE_HUGE;
            break;
        case NVOS46_FLAGS_PAGE_SIZE_512M:
            requestedPageSize = RM_PAGE_SIZE_512M;
            break;
        default:
            NV_PRINTF(LEVEL_ERROR, "RTX615_FBMAP_DIAG F03 unsupported-page=%u\n", pageSizeFlag);
            return NV_ERR_NOT_SUPPORTED;
    }
    fixedFlags |= DRF_NUM(OS46, _FLAGS, _PAGE_SIZE, pageSizeFlag);
    base = memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0);
    rootStatus = _vmmFbRootCheck(root, p->pGpu, 1);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F03A root=%u as=%u alloc=%u ref=%u dup=%u child=%u parent=%u iommu=%u pma=%u heap=%u memdata=%u releasecb=%u destroycb=%u internal=%u standby=%u deferred=%u subdev=%u egm=%u cache=%u p2pcache=%u status=0x%x\n",
        root != NULL,
        root != NULL ? root->_addressSpace : 0,
        root != NULL ? root->Allocated : 0,
        root != NULL ? root->RefCount : 0,
        root != NULL ? root->DupCount : 0,
        root != NULL ? root->childDescriptorCnt : 0,
        root != NULL && root->_pParentDescriptor != NULL,
        root != NULL && root->_pIommuMappings != NULL,
        root != NULL && root->pPmaAllocInfo != NULL,
        root != NULL && root->pHeap != NULL,
        root != NULL && memdescGetMemData(root) != NULL,
        root != NULL && root->_pMemDataReleaseCallback != NULL,
        root != NULL && memdescGetDestroyCallbackList(root) != NULL,
        root != NULL && root->_pInternalMapping != NULL,
        root != NULL && root->_pStandbyBuffer != NULL,
        root != NULL && root->bDeferredFree,
        root != NULL && memdescHasSubDeviceMemDescs(root),
        root != NULL && memdescIsEgm(root),
        root != NULL ? memdescGetGpuCacheAttrib(root) : 0,
        root != NULL ? memdescGetGpuP2PCacheAttrib(root) : 0,
        rootStatus);
    if (p->pSrcGpu != p->pGpu || p->bSubdeviceHandleProvided || p->bFlaMapping ||
        p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        p->flags != fixedFlags || p->flags2 != 0 ||
        rootStatus != NV_OK || p->offset != 0 ||
        p->length != root->Size ||
        p->length == 0 || *p->pDmaOffset > NV_U64_MAX - p->length ||
        (*p->pDmaOffset & (requestedPageSize - 1)) != 0 ||
        (p->length & (requestedPageSize - 1)) != 0 ||
        vm->pDmaMappingList != NULL || *p->pDmaOffset < base ||
        p->length > memory->pMemDesc->Size ||
        *p->pDmaOffset - base > memory->pMemDesc->Size - p->length) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_FBMAP_DIAG F04 srcsame=%u subdev=%u fla=%u mask=0x%x expected=0x%x flags=0x%x fixed=0x%x flags2=0x%x root=0x%x off=0x%llx len=0x%llx rootsize=0x%llx reqpage=0x%llx list=%u dma=0x%llx base=0x%llx vmsize=0x%llx\n",
            p->pSrcGpu == p->pGpu, p->bSubdeviceHandleProvided, p->bFlaMapping,
            p->gpuMask, NVBIT(gpuGetInstance(p->pGpu)), p->flags, fixedFlags,
            p->flags2, rootStatus, p->offset, p->length, root->Size,
            requestedPageSize, vm->pDmaMappingList != NULL, *p->pDmaOffset,
            base, memory->pMemDesc->Size);
        return NV_ERR_NOT_SUPPORTED;
    }
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05 local-map-begin rpcalloc=%u split=1 dma=0x%llx len=0x%llx\n",
        memory->bRpcAlloc, *p->pDmaOffset, p->length);
    status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
        p->hBroadcastDevice, vm->hVASpace, &scope);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05A vaspace status=0x%x scope=%u\n",
        status, scope != NULL);
    if (status != NV_OK) return status;
    status = intermapCreateDmaMapping(RES_GET_CLIENT(vm), vm, &map, p->flags, p->flags2);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05B owner-create status=0x%x map=%u\n",
        status, map != NULL);
    if (status != NV_OK) return status;
    /* Build and validate the borrowed view before publishing ownership. */
    map->DmaOffset = *p->pDmaOffset; map->checkedLength = p->length;
    map->checkedMappedLength = p->length;
    map->checkedKey = map->DmaOffset;
    map->checkedMemory = p->pMemoryRef->hResource;
    map->checkedOwnerToken = p->ppMemDesc;
    map->checkedPhase = VMM_PHASE_PREPARED;
    map->checkedAddressSpace = ADDR_FBMEM;
    status = memdescCreateSubMem(&map->pMemDesc, root, p->pGpu, 0, p->length);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05C view-create status=0x%x view=%u\n",
        status, map->pMemDesc != NULL);
    if (status != NV_OK) { intermapFreeDmaMapping(map); return status; }
    status = _vmmFbViewCheck(map->pMemDesc);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05D view-check status=0x%x\n", status);
    if (status != NV_OK) {
        memdescDestroy(map->pMemDesc); map->pMemDesc = NULL;
        intermapFreeDmaMapping(map); return status;
    }
    /* Publish the complete owner before the first fallible PTE operation.
     * A failed or uncertain local map therefore remains reachable and pins
     * client/device teardown rather than freeing backing behind GPU state. */
    status = intermapRegisterDmaMapping(RES_GET_CLIENT(vm), vm, map, map->DmaOffset, p->gpuMask);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05E owner-register status=0x%x\n", status);
    if (status != NV_OK) {
        memdescDestroy(map->pMemDesc); map->pMemDesc = NULL;
        intermapFreeDmaMapping(map); return status;
    }
    portAtomicIncrementU32(&vmmCheckedMappings);
    ++((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    map->checkedPhase = VMM_PHASE_MAP_SENT;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05F dma-map-call scope=%u map=%u view=%u dma=0x%llx len=0x%llx phase=%u\n",
        scope != NULL, map != NULL, map->pMemDesc != NULL, map->DmaOffset,
        map->checkedLength, map->checkedPhase);
    status = dmaAllocMap(p->pGpu, GPU_GET_DMA(p->pGpu), scope, vm, source, map);
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F05G dma-map-return status=0x%x dma=0x%llx\n",
        status, map->DmaOffset);
    if (status != NV_OK)
    {
        if (!map->checkedDmaRetireRequired)
            map->checkedPhase = VMM_PHASE_PREPARED;
        return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
    }
    if (map->DmaOffset != *p->pDmaOffset) {
        map->checkedPhase = VMM_PHASE_ADDRESS_UNKNOWN;
        return NV_ERR_INVALID_STATE;
    }
    map->checkedPhase = VMM_PHASE_MAPPED;
    *p->pDmaOffset = map->DmaOffset;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_FBMAP_DIAG F06 local-map-complete dma=0x%llx len=0x%llx\n",
        map->DmaOffset, map->checkedLength);
    return NV_OK;
}

static NV_STATUS _virtmemFbUnmapChecked(VirtualMemory *vm, RS_RES_UNMAP_FROM_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    CLI_DMA_MAPPING_INFO *map;
    NV_STATUS status = _vmmFbShapeObserveContract(p->pGpu, memory);
    NvU32 phase;
    OBJVASPACE *scope = NULL;
    if (status != NV_OK || memory->bRpcAlloc) return NV_ERR_NOT_SUPPORTED;
    map = intermapGetDmaMapping(vm, p->dmaOffset, p->gpuMask);
    if (map == NULL) return NV_ERR_OBJECT_NOT_FOUND;
    if (p->bSubdeviceHandleProvided || p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        map->pNext != NULL || map->bP2P || map->KernelPriv != NULL ||
        map->checkedPhase == 0 || map->checkedPhase == VMM_PHASE_INVALID_VIEW ||
        map->checkedPhase == VMM_PHASE_ADDRESS_UNKNOWN ||
        map->checkedAddressSpace != ADDR_FBMEM ||
        map->checkedMemory != p->hMemory || p->hMemory == NV01_NULL_OBJECT ||
        p->dmaOffset != map->DmaOffset || p->size != map->checkedLength ||
        p->size == 0 || p->dmaOffset > NV_U64_MAX - p->size || p->flags != 0)
        return NV_ERR_NOT_SUPPORTED;
    phase = map->checkedPhase;
    if (phase == VMM_PHASE_PREPARED) {
        status = _vmmReleaseFbViewChecked(&map->pMemDesc);
        if (status != NV_OK) return status;
        map->checkedPhase = phase = VMM_PHASE_VIEW_RELEASED;
    }
    if (phase != VMM_PHASE_VIEW_RELEASED) {
        status = _vmmFbViewCheck(map->pMemDesc);
        if (status != NV_OK) return status;
    }
    if (phase == VMM_PHASE_MAP_SENT &&
        !map->checkedDmaRetireRequired)
        return NV_ERR_INVALID_STATE;
    if (phase == VMM_PHASE_MAP_SENT || phase == VMM_PHASE_MAPPED ||
        phase == VMM_PHASE_UNMAP_SENT) {
        status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
            p->hBroadcastDevice, vm->hVASpace, &scope);
        if (status != NV_OK) return status;
        status = kchannelAdmitVaRetireChecked(RES_GET_CLIENT(vm), p->pGpu, scope);
        if (status != NV_OK) return status;
        /* The local checked channel retirement is the consumer barrier for
         * this exact VAS. dmaFreeMap performs the real PTE removal and
         * synchronous nondeferred TLB invalidation. */
        map->checkedPhase = VMM_PHASE_UNMAP_SENT;
        status = dmaFreeMap(p->pGpu, GPU_GET_DMA(p->pGpu), scope, vm, map,
            DRF_DEF(OS47, _FLAGS, _DEFER_TLB_INVALIDATION, _FALSE));
        if (status != NV_OK)
            return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
        /* The enum name is historical. For this selected borrowed-FB path,
         * REMOTE_UNMAPPED means the checked local PTE/TLB operation finished. */
        map->checkedPhase = VMM_PHASE_REMOTE_UNMAPPED;
        map->checkedDmaRetireRequired = NV_FALSE;
    }
    if (map->checkedPhase == VMM_PHASE_REMOTE_UNMAPPED) {
        status = _vmmReleaseFbViewChecked(&map->pMemDesc);
        if (status != NV_OK) return status;
        map->checkedPhase = VMM_PHASE_VIEW_RELEASED;
    }
    status = intermapDelDmaMapping(RES_GET_CLIENT(vm), vm, p->dmaOffset, p->gpuMask);
    if (status != NV_OK) return status;
    portAtomicDecrementU32(&vmmCheckedMappings);
    --((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    return NV_OK;
}
static NV_STATUS _virtmemLocalSysMapChecked(VirtualMemory *vm,
                                             RS_RES_MAP_TO_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    Memory *source = dynamicCast(p->pMemoryRef->pResource, Memory);
    MEMORY_DESCRIPTOR *root = p->pSrcMemDesc;
    CLI_DMA_MAPPING_INFO *map = NULL;
    OBJVASPACE *scope = NULL;
    NV_STATUS status = _vmmFbShapeObserveContract(p->pGpu, memory);
    NvU64 base, expected, leafPageSize, mappedLength;
    NvU32 cacheFlags = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE);
    NvU32 kernelFlags = DRF_DEF(OS46, _FLAGS, _KERNEL_MAPPING, _ENABLE);
    NvU32 page4kFlags = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB);
    NvU32 subdevInst;
    NvBool needKernel = FLD_TEST_DRF(OS46, _FLAGS, _KERNEL_MAPPING,
                                    _ENABLE, p->flags);
    RsResourceRef *vmRef = RES_GET_REF(vm);
    NvBool wcRequest = vmRef != NULL && p->pMemoryRef != NULL &&
        vm->bReserveVaOnAlloc &&
        vmRef->externalClassId == NV50_MEMORY_VIRTUAL &&
        p->pMemoryRef->externalClassId == NV01_MEMORY_SYSTEM &&
        p->flags == 0 && p->flags2 == 0 && p->offset == 0 &&
        *p->pDmaOffset == 0 && p->length == 0x40000 &&
        root != NULL && root->Size == p->length &&
        memory->pMemDesc != NULL && memory->pMemDesc->Size == p->length &&
        memdescGetCpuCacheAttrib(root) == NV_MEMORY_WRITECOMBINED;
    /*
     * The native GL client requests one full 4K cached system page with GPU
     * snooping and a kernel mapping.  The selected local path already owns
     * the real PTE and kernel-map rollback, but its flag admission omitted
     * the explicit 4K selector.  Admit only the exact observed one-page
     * allocation; do not weaken the general flags check or change caching.
     */
    NvBool page4kKernelRequest = vmRef != NULL && p->pMemoryRef != NULL &&
        vm->bReserveVaOnAlloc &&
        vmRef->externalClassId == NV50_MEMORY_VIRTUAL &&
        p->pMemoryRef->externalClassId == NV01_MEMORY_SYSTEM &&
        p->flags == (cacheFlags | kernelFlags | page4kFlags) &&
        p->flags2 == 0 && p->offset == 0 && *p->pDmaOffset == 0 &&
        p->length == RM_PAGE_SIZE && root != NULL &&
        root->Size == RM_PAGE_SIZE && memory->pMemDesc != NULL &&
        memory->pMemDesc->Size == RM_PAGE_SIZE &&
        memdescGetCpuCacheAttrib(root) == NV_MEMORY_CACHED;
    NvBool fourPageWcKernelRequest =
        vmRef != NULL && p->pMemoryRef != NULL &&
        vm->bReserveVaOnAlloc &&
        vmRef->externalClassId == NV50_MEMORY_VIRTUAL &&
        p->pMemoryRef->externalClassId == NV01_MEMORY_SYSTEM &&
        root != NULL && memory->pMemDesc != NULL &&
        _vmmLocalSysFourPageWcRequestShape(
            p->flags, p->flags2, p->offset, *p->pDmaOffset, p->length,
            root->Size,
            memory->pMemDesc->Size, memdescGetCpuCacheAttrib(root));
    NvBool writeCombinedRequest = wcRequest || fourPageWcKernelRequest;
    NV_STATUS rootStatus = _vmmLocalSysRootCheckPolicy(root, p->pGpu, 1,
                                                       writeCombinedRequest);

    if (status != NV_OK) return status;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_SYSMEM_MAP L01 dest_rpc=%u dest_desc=%u dest_as=%u dest_alloc=%u dest_ref=%u dest_parent=%u dest_size=0x%llx src=%u src_same=%u src_reg=%u src_rpc=%u src_ctor=%u src_ref=%u src_hw=%u src_kva=%u root_gpu_same=%u root_size=0x%llx root_cpu=%u root_gpu=%u root_p2p=%u root_status=0x%x flags=0x%x flags2=0x%x off=0x%llx len=0x%llx dma=0x%llx list=%u wc=%u p4k=%u p4kwc=%u\n",
        memory->bRpcAlloc, memory->pMemDesc != NULL,
        memory->pMemDesc != NULL ? memory->pMemDesc->_addressSpace : 0,
        memory->pMemDesc != NULL ? memory->pMemDesc->Allocated : 0,
        memory->pMemDesc != NULL ? memory->pMemDesc->RefCount : 0,
        memory->pMemDesc != NULL && memory->pMemDesc->_pParentDescriptor != NULL,
        memory->pMemDesc != NULL ? memory->pMemDesc->Size : 0,
        source != NULL, source != NULL && source->pMemDesc == root,
        source != NULL && source->bRegisteredWithGsp,
        source != NULL && source->bRpcAlloc,
        source != NULL && source->bConstructed,
        source != NULL ? source->RefCount : 0,
        source != NULL && source->pHwResource != NULL,
        source != NULL && source->KernelVAddr != NvP64_NULL,
        root != NULL && root->pGpu == p->pGpu,
        root != NULL ? root->Size : 0,
        root != NULL ? memdescGetCpuCacheAttrib(root) : 0,
        root != NULL ? memdescGetGpuCacheAttrib(root) : 0,
        root != NULL ? memdescGetGpuP2PCacheAttrib(root) : 0,
        rootStatus, p->flags, p->flags2,
        p->offset, p->length, *p->pDmaOffset,
        vm->pDmaMappingList != NULL, wcRequest, page4kKernelRequest,
        fourPageWcKernelRequest);
    if (memory->bRpcAlloc || memory->pMemDesc == NULL ||
        memory->pMemDesc->_addressSpace != ADDR_VIRTUAL ||
        memory->pMemDesc->Allocated != 0 ||
        memory->pMemDesc->RefCount != 1 ||
        memory->pMemDesc->_pParentDescriptor != NULL ||
        memory->pMemDesc->Size == 0 || source == NULL ||
        source->pMemDesc != root || source->bRegisteredWithGsp ||
        source->bRpcAlloc || !source->bConstructed || source->RefCount != 1 ||
        source->pHwResource != NULL || source->KernelVAddr != NvP64_NULL ||
        p->pSrcGpu != p->pGpu || p->bSubdeviceHandleProvided ||
        p->bFlaMapping || p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        (!wcRequest && !page4kKernelRequest && !fourPageWcKernelRequest &&
         p->flags != cacheFlags &&
         p->flags != (cacheFlags | kernelFlags)) ||
        p->flags2 != 0 || p->offset != 0 || *p->pDmaOffset != 0 ||
        p->length == 0 || vm->pDmaMappingList != NULL ||
        rootStatus != NV_OK ||
        p->length > root->Size || p->length > memory->pMemDesc->Size)
        return NV_ERR_NOT_SUPPORTED;

    base = memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0);
    if (base > NV_U64_MAX - p->length)
        return NV_ERR_INVALID_OFFSET;
    leafPageSize = (page4kKernelRequest || fourPageWcKernelRequest) ?
                   RM_PAGE_SIZE : memdescGetPageSize(root, AT_GPU);
    /* Resource Server owns the client's logical byte range.  The GPU page
     * tables own complete leaves.  Keep those lengths separate so ordinary
     * notifier/error buffers can publish and retire their final partial page
     * without weakening exact RS ownership or checked leaf teardown. */
    if (!_vmmLocalSysLeafSpan(base, p->length, leafPageSize, &mappedLength) ||
        mappedLength > root->Size || mappedLength > memory->pMemDesc->Size)
        return NV_ERR_NOT_SUPPORTED;
    if (fourPageWcKernelRequest &&
        !_vmmLocalSysPageRangeValid(base, p->length))
        return NV_ERR_INVALID_OFFSET;
    expected = base;
    status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
        p->hBroadcastDevice, vm->hVASpace, &scope);
    if (status != NV_OK) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=scope status=0x%x base=0x%llx\n",
            status, expected);
        return status;
    }
    if (vaspaceGetFlags(scope) & VASPACE_FLAGS_SPARSIFIED)
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=sparse status=0x%x base=0x%llx\n",
            NV_ERR_NOT_SUPPORTED, expected);
        return NV_ERR_NOT_SUPPORTED;
    }
    {
        OBJGVASPACE *gvas = dynamicCast(scope, OBJGVASPACE);

        if (gvas == NULL)
            return NV_ERR_NOT_SUPPORTED;
        status = gvaspaceAdmitLeafChecked(gvas, p->pGpu, expected,
                                          expected + mappedLength - 1,
                                          leafPageSize);
        if (status != NV_OK) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_MAP L02 stage=leaf-admission status=0x%x "
                "base=0x%llx\n", status, expected);
            return status;
        }
    }
    status = intermapCreateDmaMapping(RES_GET_CLIENT(vm), vm, &map,
                                      p->flags, p->flags2);
    if (status != NV_OK) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=create status=0x%x base=0x%llx\n",
            status, expected);
        return status;
    }
    map->DmaOffset = *p->pDmaOffset;
    map->checkedLength = p->length;
    map->checkedMappedLength = mappedLength;
    map->checkedMemory = p->pMemoryRef->hResource;
    map->checkedOwnerToken = p->ppMemDesc;
    map->checkedPhase = VMM_PHASE_PREPARED;
    map->checkedAddressSpace = ADDR_SYSMEM;
    status = memdescCreateSubMem(&map->pMemDesc, root, p->pGpu, 0,
                                 mappedLength);
    if (status != NV_OK) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=submem status=0x%x base=0x%llx\n",
            status, expected);
        intermapFreeDmaMapping(map);
        return status;
    }
    status = _vmmLocalSysViewCheckPolicy(map->pMemDesc,
                                          writeCombinedRequest);
    if (status != NV_OK) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=view status=0x%x base=0x%llx\n",
            status, expected);
        memdescDestroy(map->pMemDesc);
        map->pMemDesc = NULL;
        intermapFreeDmaMapping(map);
        return status;
    }
    /* Publish both CLI and RS ownership at the final absolute key before the
     * first PTE write. DmaOffset remains the client's relative input until
     * dmaAllocMap returns the actual VA. */
    status = intermapRegisterDmaMapping(RES_GET_CLIENT(vm), vm, map,
                                        expected, p->gpuMask);
    if (status != NV_OK) {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=register status=0x%x base=0x%llx\n",
            status, expected);
        memdescDestroy(map->pMemDesc);
        map->pMemDesc = NULL;
        intermapFreeDmaMapping(map);
        return status;
    }
    map->checkedKey = expected;
    portAtomicIncrementU32(&vmmCheckedMappings);
    ++((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    map->checkedPhase = VMM_PHASE_MAP_SENT;
    status = dmaAllocMap(p->pGpu, GPU_GET_DMA(p->pGpu), scope, vm, source, map);
    if (status != NV_OK) {
        NV_STATUS failedStatus = status;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=dma-map status=0x%x base=0x%llx dma=0x%llx\n",
            status, expected, map->DmaOffset);
        if (!map->checkedDmaRetireRequired) {
            MEMORY_DESCRIPTOR *view = map->pMemDesc;
            NV_STATUS cleanupStatus = intermapDelDmaMapping(
                RES_GET_CLIENT(vm), vm, expected, p->gpuMask);

            if (cleanupStatus != NV_OK)
                return cleanupStatus;
            memdescDestroy(view);
            portAtomicDecrementU32(&vmmCheckedMappings);
            --((nv_priv_t *)NV_GET_NV_PRIV(
                NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
        }
        return failedStatus == NV_ERR_GPU_IN_FULLCHIP_RESET ?
               NV_ERR_INVALID_STATE : failedStatus;
    }
    if (map->DmaOffset != expected) {
        map->checkedPhase = VMM_PHASE_ADDRESS_UNKNOWN;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_SYSMEM_MAP L02 stage=address status=0x%x base=0x%llx dma=0x%llx\n",
            NV_ERR_INVALID_STATE, expected, map->DmaOffset);
        return NV_ERR_INVALID_STATE;
    }
    if (wcRequest)
        _vmmLocalSysPteDiag56(p->pGpu, scope, map);
    *p->pDmaOffset = expected;
    if (needKernel) {
        map->checkedPhase = VMM_PHASE_LOCAL_MAPPED_NO_KERNEL;
        subdevInst = gpumgrGetSubDeviceInstanceFromGpu(
            gpumgrGetParentGPU(p->pGpu));
        if (subdevInst >= NV_MAX_SUBDEVICES) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_MAP L02 stage=subdevice status=0x%x base=0x%llx subdev=%u\n",
                NV_ERR_INVALID_STATE, expected, subdevInst);
            return NV_ERR_INVALID_STATE;
        }
        status = memdescMapOld(map->pMemDesc, 0, map->pMemDesc->Size,
            NV_TRUE, NV_PROTECT_READ_WRITE,
            &map->KernelVAddr[subdevInst], &map->KernelPriv);
        if (status != NV_OK) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_MAP L02 stage=cpu-map status=0x%x base=0x%llx subdev=%u\n",
                status, expected, subdevInst);
            return status;
        }
        if (map->KernelVAddr[subdevInst] == NULL) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_SYSMEM_MAP L02 stage=cpu-map-result status=0x%x base=0x%llx subdev=%u kva=%u priv=%u\n",
                NV_ERR_INVALID_STATE, expected, subdevInst,
                map->KernelVAddr[subdevInst] != NULL, map->KernelPriv != NULL);
            return NV_ERR_INVALID_STATE;
        }
    }
    map->checkedPhase = VMM_PHASE_MAPPED;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_SYSMEM_MAP L00 mapped dma=0x%llx len=0x%llx span=0x%llx kernel=%u\n",
        map->DmaOffset, map->checkedLength, map->checkedMappedLength,
        needKernel);
    return NV_OK;
}

/* The watchdog's class-70 object was RPC-allocated before split VAS became
 * active.  The normal path therefore performs both a local page-table map and
 * a GSP MAP RPC.  Own both operations before either can change state. */
static NV_STATUS
_virtmemWatchdogHybridMapChecked(VirtualMemory *vm, RS_RES_MAP_TO_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    Memory *source = dynamicCast(p->pMemoryRef->pResource, Memory);
    MEMORY_DESCRIPTOR *root = p->pSrcMemDesc;
    CLI_DMA_MAPPING_INFO *map = NULL;
    OBJVASPACE *scope = NULL;
    NVOS46_PARAMETERS rpc = {0};
    NvU64 actual;
    NV_STATUS status;
    NvU32 cacheFlags = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE);

    if (RES_GET_HANDLE(vm) != ILLUMOS_WATCHDOG_VIRTUAL ||
        p->hBroadcastDevice != ILLUMOS_WATCHDOG_DEVICE ||
        p->pMemoryRef == NULL ||
        p->pMemoryRef->hResource != ILLUMOS_WATCHDOG_MEMORY ||
        p->pMemoryRef->externalClassId != NV01_MEMORY_SYSTEM ||
        memory->pGpu != p->pGpu || !memory->bRpcAlloc ||
        memory->pMemDesc == NULL ||
        memory->pMemDesc->_addressSpace != ADDR_VIRTUAL ||
        memory->pMemDesc->Size == 0 ||
        memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0) != 0 ||
        source == NULL ||
        source->pMemDesc != root || source->bRegisteredWithGsp ||
        source->bRpcAlloc || !source->bConstructed || source->RefCount != 1 ||
        source->pHwResource != NULL || source->KernelVAddr != NvP64_NULL ||
        p->pMemoryRef->pClient != RES_GET_CLIENT(vm) ||
        listCount(&p->pMemoryRef->cpuMappings) != 1 ||
        listCount(&p->pMemoryRef->backRefs) != 0 ||
        mapCount(&p->pMemoryRef->interMappingContextMap) != 0 ||
        listCount(&p->pMemoryRef->interBackRefsMappable) != 1 ||
        listCount(&p->pMemoryRef->interBackRefsContext) != 0 ||
        multimapCountItems(&p->pMemoryRef->childRefMap) != 0 ||
        multimapCountItems(&p->pMemoryRef->depRefMap) != 0 ||
        multimapCountItems(&p->pMemoryRef->depBackRefMap) != 0 ||
        p->pSrcGpu != p->pGpu || p->bSubdeviceHandleProvided ||
        p->bFlaMapping || p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        p->flags != cacheFlags || p->flags2 != 0 || p->offset != 0 ||
        *p->pDmaOffset != 0 || p->length == 0 || vm->pDmaMappingList != NULL ||
        _vmmLocalSysRootCheck(root, p->pGpu, 1) != NV_OK ||
        p->length > root->Size || p->length > memory->pMemDesc->Size ||
        !IsTU102(p->pGpu) || !IS_GSP_CLIENT(p->pGpu) ||
        IS_VIRTUAL(p->pGpu) || IS_MIG_IN_USE(p->pGpu) ||
        gpuIsCCFeatureEnabled(p->pGpu) || IsSLIEnabled(p->pGpu) ||
        p->pGpu->pGpuArch->bGpuArchIsZeroFb ||
        !gpuIsSplitVasManagementServerClientRmEnabled(p->pGpu))
        return NV_ERR_NOT_SUPPORTED;

    *p->pDmaOffset = ILLUMOS_WATCHDOG_PENDING_KEY;
    status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
        p->hBroadcastDevice, vm->hVASpace, &scope);
    if (status != NV_OK)
        return status;
    status = intermapCreateDmaMapping(RES_GET_CLIENT(vm), vm, &map,
                                      p->flags, p->flags2);
    if (status != NV_OK)
        return status;
    map->DmaOffset = 0;
    map->checkedKey = ILLUMOS_WATCHDOG_PENDING_KEY;
    map->checkedRemoteOffset = ILLUMOS_WATCHDOG_PENDING_KEY;
    map->checkedLength = p->length;
    map->checkedMappedLength = p->length;
    map->checkedMemory = p->pMemoryRef->hResource;
    map->checkedOwnerToken = p->ppMemDesc;
    map->checkedAddressSpace = ADDR_SYSMEM;
    map->checkedPhase = VMM_PHASE_PREPARED;
    map->checkedHybrid = NV_TRUE;
    status = memdescCreateSubMem(&map->pMemDesc, root, p->pGpu, 0, p->length);
    if (status != NV_OK)
    {
        intermapFreeDmaMapping(map);
        return status;
    }
    status = _vmmLocalSysViewCheck(map->pMemDesc);
    if (status != NV_OK)
    {
        memdescDestroy(map->pMemDesc);
        map->pMemDesc = NULL;
        intermapFreeDmaMapping(map);
        return status;
    }
    status = intermapRegisterDmaMapping(RES_GET_CLIENT(vm), vm, map,
                                        ILLUMOS_WATCHDOG_PENDING_KEY,
                                        p->gpuMask);
    if (status != NV_OK)
    {
        memdescDestroy(map->pMemDesc);
        map->pMemDesc = NULL;
        intermapFreeDmaMapping(map);
        return status;
    }
    portAtomicIncrementU32(&vmmCheckedMappings);
    ++((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_WATCHDOG_HYBRID W01 owner-published pending=0x%llx len=0x%llx\n",
        (NvU64)ILLUMOS_WATCHDOG_PENDING_KEY, p->length);

    map->checkedLocalMapSent = NV_TRUE;
    status = dmaAllocMap(p->pGpu, GPU_GET_DMA(p->pGpu), scope, vm, source, map);
    if (status != NV_OK)
    {
        map->checkedLastStatus = status;
        return status == NV_ERR_GPU_IN_FULLCHIP_RESET ?
               NV_ERR_INVALID_STATE : status;
    }
    map->checkedLocalMapped = NV_TRUE;
    actual = map->DmaOffset;
    if (actual == 0 || actual == ILLUMOS_WATCHDOG_PENDING_KEY ||
        actual > NV_U64_MAX - p->length ||
        p->length > memory->pMemDesc->Size ||
        actual > memory->pMemDesc->Size - p->length)
    {
        map->checkedLastStatus = NV_ERR_INVALID_STATE;
        *p->pDmaOffset = ILLUMOS_WATCHDOG_PENDING_KEY;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_WATCHDOG_HYBRID W02 invalid-local-address actual=0x%llx retained=1\n",
            actual);
        return NV_ERR_INVALID_STATE;
    }
    status = intermapMoveDmaMapping(vm, ILLUMOS_WATCHDOG_PENDING_KEY,
                                    actual, p->gpuMask, map);
    if (status != NV_OK)
    {
        map->checkedLastStatus = status;
        *p->pDmaOffset = ILLUMOS_WATCHDOG_PENDING_KEY;
        return status;
    }
    map->checkedKey = actual;
    *p->pDmaOffset = actual;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_WATCHDOG_HYBRID W02 local-mapped actual=0x%llx owner-rekeyed=1\n",
        actual);

    rpc.hClient = RES_GET_CLIENT_HANDLE(vm);
    rpc.hDevice = p->hBroadcastDevice;
    rpc.hDma = RES_GET_HANDLE(vm);
    rpc.hMemory = map->checkedMemory;
    rpc.offset = p->offset;
    rpc.length = p->length;
    rpc.flags = p->flags;
    rpc.dmaOffset = actual;
    map->checkedRemoteMapSent = NV_TRUE;
    NV_RM_RPC_MAP_MEMORY_DMA(p->pGpu, &rpc, status);
    map->checkedRemoteOffset = rpc.dmaOffset;
    if (status != NV_OK)
    {
        map->checkedLastStatus = status;
        *p->pDmaOffset = actual;
        return status == NV_ERR_GPU_IN_FULLCHIP_RESET ?
               NV_ERR_INVALID_STATE : status;
    }
    map->checkedRemoteMapped = NV_TRUE;
    if (rpc.dmaOffset != actual)
    {
        map->checkedLastStatus = NV_ERR_INVALID_STATE;
        *p->pDmaOffset = actual;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_WATCHDOG_HYBRID W03 remote-address-mismatch expected=0x%llx actual=0x%llx retained=1\n",
            actual, rpc.dmaOffset);
        return NV_ERR_INVALID_STATE;
    }
    map->checkedPhase = VMM_PHASE_MAPPED;
    map->checkedLastStatus = NV_OK;
    *p->pDmaOffset = actual;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_WATCHDOG_HYBRID W04 mapped key=0x%llx local=1 remote=1\n",
        actual);
    return NV_OK;
}

static NV_STATUS
_virtmemWatchdogHybridUnmapChecked(VirtualMemory *vm,
                                    RS_RES_UNMAP_FROM_PARAMS *p)
{
    CLI_DMA_MAPPING_INFO *map = intermapGetDmaMapping(vm, p->dmaOffset,
                                                       p->gpuMask);

    if (map == NULL || !map->checkedHybrid ||
        RES_GET_HANDLE(vm) != ILLUMOS_WATCHDOG_VIRTUAL ||
        p->hBroadcastDevice != ILLUMOS_WATCHDOG_DEVICE ||
        p->hMemory != ILLUMOS_WATCHDOG_MEMORY ||
        p->bSubdeviceHandleProvided ||
        p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) || map->pNext != NULL ||
        map->bP2P || map->checkedAddressSpace != ADDR_SYSMEM ||
        map->checkedMemory != p->hMemory || map->checkedKey != p->dmaOffset ||
        map->checkedLength != p->size || p->size == 0 || p->flags != 0)
        return NV_ERR_NOT_SUPPORTED;
    /* dmaFreeMapping_GM107 discards the fallible vaspaceFree status.  Until a
     * checked local PTE/TLB/VA-release companion exists, keep both the local
     * and remote mapping owners intact and pin unload.  The bounded hardware
     * experiment cleans this state only by reboot. */
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_WATCHDOG_HYBRID W05 destroy-refused=1 retained=1 cleanup=reboot-only key=0x%llx\n",
        map->checkedKey);
    return NV_ERR_GENERIC;
}

static NV_STATUS _virtmemMapChecked(VirtualMemory *vm, RS_RES_MAP_TO_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    MEMORY_DESCRIPTOR *root = p->pSrcMemDesc;
    CLI_DMA_MAPPING_INFO *map = NULL;
    NVOS46_PARAMETERS rpc = {0};
    NvBool localSplit = !memory->bRpcAlloc &&
        gpuIsSplitVasManagementServerClientRmEnabled(p->pGpu);
    NV_STATUS status;
    NvU64 base, alignment;
    if (localSplit)
        return _virtmemLocalSysMapChecked(vm, p);
    status = _vmmGpuContract(p->pGpu, memory);
    if (status != NV_OK) return status;
    if (memory->pMemDesc == NULL || memory->pMemDesc->_addressSpace != ADDR_VIRTUAL) return NV_ERR_NOT_SUPPORTED;
    base = memdescGetPhysAddr(memory->pMemDesc, AT_GPU_VA, 0);
    if (p->pSrcGpu != p->pGpu || p->bSubdeviceHandleProvided || p->bFlaMapping ||
        p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        p->flags != DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE) || p->flags2 != 0 ||
        root == NULL || root->pGpu != p->pGpu || root->_addressSpace != ADDR_SYSMEM ||
        root->_pParentDescriptor != NULL || root->RefCount != 1 || root->Allocated != 1 ||
        root->childDescriptorCnt != 0 || memdescHasSubDeviceMemDescs(root) ||
        memdescIsEgm(root) ||
        memdescGetFlag(root, MEMDESC_FLAGS_CPU_ONLY) ||
        memdescGetFlag(root, MEMDESC_FLAGS_MAP_SYSCOH_OVER_BAR1) ||
        memdescGetFlag(root, MEMDESC_FLAGS_SKIP_IOMMU_MAPPING) ||
        root->_pIommuMappings == NULL ||
        root->_pIommuMappings->refcount != 1 ||
        root->_pIommuMappings->pPhysMemDesc != root ||
        root->_pIommuMappings->iovaspaceId != p->pGpu->busInfo.iovaspaceId || root->_pIommuMappings->link.pChildren != NULL ||
        root->_pIommuMappings->pNext != NULL || p->offset != 0 || p->length != root->Size ||
        p->length == 0 || *p->pDmaOffset > NV_U64_MAX - p->length ||
        vm->pDmaMappingList != NULL || *p->pDmaOffset < base ||
        p->length > memory->pMemDesc->Size ||
        *p->pDmaOffset - base > memory->pMemDesc->Size - p->length ||
        memdescGetGpuCacheAttrib(root) != NV_MEMORY_UNCACHED ||
        memdescGetGpuP2PCacheAttrib(root) != NV_MEMORY_UNCACHED)
        return NV_ERR_NOT_SUPPORTED;
    status = intermapCreateDmaMapping(RES_GET_CLIENT(vm), vm, &map, p->flags, p->flags2);
    if (status != NV_OK) return status;
    alignment = memdescGetPageSize(root, map->addressTranslation);
    if (alignment == 0) alignment = 1; /* exact tracking fallback */
    if ((alignment & (alignment - 1)) != 0 ||
        (*p->pDmaOffset & (alignment - 1)) != 0 ||
        (p->length & (alignment - 1)) != 0) {
        intermapFreeDmaMapping(map); return NV_ERR_NOT_SUPPORTED;
    }
    /* Aligned start/length and the earlier checked sum also make the
     * tracking btree's RM_ALIGN_UP(end, alignment) representable. */
    /* Reserve CLI ownership before creating a borrowed view or sending RPC.
     * The temporary root pointer is not owned and is cleared after insertion. */
    map->pMemDesc = root;
    map->DmaOffset = *p->pDmaOffset; map->checkedLength = p->length;
    map->checkedMappedLength = p->length;
    map->checkedKey = map->DmaOffset;
    map->checkedMemory = p->pMemoryRef->hResource;
    map->checkedOwnerToken = p->ppMemDesc;
    map->checkedPhase = VMM_PHASE_PREPARED;
    map->checkedAddressSpace = ADDR_SYSMEM;
    status = intermapRegisterDmaMapping(RES_GET_CLIENT(vm), vm, map, map->DmaOffset, p->gpuMask);
    if (status != NV_OK) { map->pMemDesc = NULL; intermapFreeDmaMapping(map); return status; }
    map->pMemDesc = NULL;
    portAtomicIncrementU32(&vmmCheckedMappings);
    ++((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    status = memdescCreateSubMem(&map->pMemDesc, root, p->pGpu, 0, p->length);
    if (status != NV_OK) return status;
    status = _vmmViewCheck(map->pMemDesc);
    if (status != NV_OK) { map->checkedPhase = VMM_PHASE_INVALID_VIEW; return status; }
    rpc.hClient = RES_GET_CLIENT_HANDLE(vm); rpc.hDevice = p->hBroadcastDevice;
    rpc.hDma = RES_GET_HANDLE(vm); rpc.hMemory = map->checkedMemory;
    rpc.offset = 0; rpc.length = p->length; rpc.flags = p->flags;
    rpc.dmaOffset = map->DmaOffset;
    map->checkedPhase = VMM_PHASE_MAP_SENT;
    NV_RM_RPC_MAP_MEMORY_DMA(p->pGpu, &rpc, status);
    if (status == NV_OK) {
        if (rpc.dmaOffset != map->DmaOffset) {
            map->checkedPhase = VMM_PHASE_ADDRESS_UNKNOWN; return NV_ERR_INVALID_STATE;
        }
        map->checkedPhase = VMM_PHASE_MAPPED;
    }
    return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
}
static NV_STATUS _virtmemUnmapChecked(VirtualMemory *vm, RS_RES_UNMAP_FROM_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    CLI_DMA_MAPPING_INFO *map;
    NVOS47_PARAMETERS rpc = {0};
    NV_STATUS status = _vmmGpuContract(p->pGpu, memory);
    NvU32 phase;
    if (status != NV_OK) return status;
    map = intermapGetDmaMapping(vm, p->dmaOffset, p->gpuMask);
    if (map == NULL) return NV_ERR_OBJECT_NOT_FOUND;
    if (p->bSubdeviceHandleProvided || p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        map->pNext != NULL || map->bP2P || map->KernelPriv != NULL ||
        map->checkedPhase == 0 || map->checkedPhase == VMM_PHASE_INVALID_VIEW ||
        map->checkedPhase == VMM_PHASE_ADDRESS_UNKNOWN ||
        map->checkedMemory != p->hMemory || p->hMemory == NV01_NULL_OBJECT ||
        p->dmaOffset != map->DmaOffset || p->size != map->checkedLength ||
        p->size == 0 || p->dmaOffset > NV_U64_MAX - p->size || p->flags != 0)
        return NV_ERR_NOT_SUPPORTED;
    phase = map->checkedPhase;
    if (phase == VMM_PHASE_PREPARED && map->pMemDesc == NULL)
        map->checkedPhase = phase = VMM_PHASE_VIEW_RELEASED;
    if (phase != VMM_PHASE_VIEW_RELEASED) {
        status = _vmmViewCheck(map->pMemDesc);
        if (status != NV_OK) return status;
    }
    if (phase < VMM_PHASE_REMOTE_UNMAPPED) {
        rpc.hClient = RES_GET_CLIENT_HANDLE(vm); rpc.hDevice = p->hBroadcastDevice;
        rpc.hDma = RES_GET_HANDLE(vm); rpc.hMemory = p->hMemory;
        rpc.dmaOffset = p->dmaOffset; rpc.size = 0; rpc.flags = 0;
        /* Actual synchronous RPC response, with deferred invalidation FALSE.
         * This is mapping-specific firmware retirement, not GPU work idle.
         * The caller must already synchronize consumers of this VA. */
        map->checkedPhase = VMM_PHASE_UNMAP_SENT;
        NV_RM_RPC_UNMAP_MEMORY_DMA(p->pGpu, &rpc, status);
        if (status != NV_OK)
            return status == NV_ERR_GPU_IN_FULLCHIP_RESET ? NV_ERR_INVALID_STATE : status;
        map->checkedPhase = VMM_PHASE_REMOTE_UNMAPPED;
    }
    if (map->checkedPhase == VMM_PHASE_REMOTE_UNMAPPED) {
        status = _vmmReleaseViewChecked(&map->pMemDesc);
        if (status != NV_OK) return status;
        map->checkedPhase = VMM_PHASE_VIEW_RELEASED;
    }
    status = intermapDelDmaMapping(RES_GET_CLIENT(vm), vm, p->dmaOffset, p->gpuMask);
    if (status != NV_OK) return status;
    portAtomicDecrementU32(&vmmCheckedMappings);
    --((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    return NV_OK;
}
static NV_STATUS _virtmemLocalSysUnmapChecked(VirtualMemory *vm,
                                               RS_RES_UNMAP_FROM_PARAMS *p)
{
    Memory *memory = staticCast(vm, Memory);
    CLI_DMA_MAPPING_INFO *map;
    OBJVASPACE *scope = NULL;
    NV_STATUS status = _vmmFbShapeObserveContract(p->pGpu, memory);
    NvU32 cacheFlags = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE);
    NvU32 kernelFlags = DRF_DEF(OS46, _FLAGS, _KERNEL_MAPPING, _ENABLE);
    NvU32 page4kFlags = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB);
    NvU32 subdevInst;
    NvBool needKernel;
    NvBool wcMapping;
    NvBool page4kMapping;
    NvBool fourPageWcMapping;
    NvBool writeCombinedMapping;
    NvBool checkedPteMapping;

    if (status != NV_OK || memory->bRpcAlloc)
        return status != NV_OK ? status : NV_ERR_NOT_SUPPORTED;
    map = intermapGetDmaMapping(vm, p->dmaOffset, p->gpuMask);
    if (map == NULL) return NV_ERR_OBJECT_NOT_FOUND;
    wcMapping = map->Flags == 0 && map->Flags2 == 0 &&
        vm->bReserveVaOnAlloc &&
        map->checkedLength == 0x40000 &&
        (map->pMemDesc == NULL ||
         memdescGetCpuCacheAttrib(map->pMemDesc) ==
            NV_MEMORY_WRITECOMBINED);
    page4kMapping =
        map->Flags == (cacheFlags | kernelFlags | page4kFlags) &&
        map->Flags2 == 0 && vm->bReserveVaOnAlloc &&
        map->checkedLength == RM_PAGE_SIZE &&
        ((map->pMemDesc == NULL &&
          map->checkedPhase == VMM_PHASE_VIEW_RELEASED) ||
         (map->pMemDesc != NULL &&
          map->pMemDesc->Size == RM_PAGE_SIZE &&
          map->pMemDesc->_pParentDescriptor != NULL &&
          map->pMemDesc->_pParentDescriptor->Size == RM_PAGE_SIZE &&
          memdescGetCpuCacheAttrib(map->pMemDesc) == NV_MEMORY_CACHED));
    fourPageWcMapping = vm->bReserveVaOnAlloc &&
        ((map->pMemDesc == NULL &&
          map->checkedPhase == VMM_PHASE_VIEW_RELEASED &&
          map->Flags == (kernelFlags | page4kFlags) &&
          map->Flags2 == 0 &&
          map->checkedLength == VMM_LOCAL_SYS_FOUR_PAGE_WC_LENGTH) ||
         (map->pMemDesc != NULL &&
          map->pMemDesc->_pParentDescriptor != NULL &&
          _vmmLocalSysFourPageWcShape(
              map->Flags, map->Flags2, map->checkedLength,
              map->pMemDesc->_pParentDescriptor->Size,
              map->pMemDesc->Size,
              memdescGetCpuCacheAttrib(map->pMemDesc))));
    writeCombinedMapping = wcMapping || fourPageWcMapping;
    checkedPteMapping = map->checkedPteTeardown;
    NV_PRINTF(LEVEL_ERROR,
        "RTX615_CACHE48 H00 client=0x%x mapper=0x%x hmem=0x%x "
        "sub=%u mask=0x%x expected=0x%x next=%u p2p=%u as=%u "
        "memmatch=%u dma=0x%llx mapdma=0x%llx size=0x%llx "
        "checked=0x%llx flags=0x%x mapflags=0x%x flags2=0x%x "
        "phase=%u wc=%u p4k=%u p4kwc=%u view=%u parent=%u disabled=%u\n",
        RES_GET_CLIENT(vm)->hClient, RES_GET_REF(vm)->hResource,
        p->hMemory, p->bSubdeviceHandleProvided, p->gpuMask,
        NVBIT(gpuGetInstance(p->pGpu)), map->pNext != NULL, map->bP2P,
        map->checkedAddressSpace, map->checkedMemory == p->hMemory,
        p->dmaOffset, map->DmaOffset, p->size, map->checkedLength,
        p->flags, map->Flags, map->Flags2, map->checkedPhase,
        wcMapping, page4kMapping, fourPageWcMapping,
        map->pMemDesc != NULL,
        map->pMemDesc != NULL &&
            map->pMemDesc->_pParentDescriptor != NULL,
        RES_GET_CLIENT(vm)->bDisabled);
    needKernel = FLD_TEST_DRF(OS46, _FLAGS, _KERNEL_MAPPING,
                              _ENABLE, map->Flags);
    if (p->bSubdeviceHandleProvided ||
        p->gpuMask != NVBIT(gpuGetInstance(p->pGpu)) ||
        map->pNext != NULL || map->bP2P ||
        map->checkedAddressSpace != ADDR_SYSMEM ||
        map->checkedMemory != p->hMemory || p->hMemory == NV01_NULL_OBJECT ||
        p->dmaOffset != map->DmaOffset || p->size != map->checkedLength ||
        p->size == 0 || p->dmaOffset > NV_U64_MAX - p->size || p->flags != 0 ||
        (fourPageWcMapping &&
         !_vmmLocalSysPageRangeValid(p->dmaOffset, p->size)) ||
        map->Flags2 != 0 ||
        (wcMapping ?
         (map->Flags != 0 || map->checkedLength != 0x40000 ||
          (map->pMemDesc == NULL ?
           map->checkedPhase != VMM_PHASE_VIEW_RELEASED :
           (map->pMemDesc->Size != map->checkedLength ||
            map->pMemDesc->_pParentDescriptor == NULL ||
            map->pMemDesc->_pParentDescriptor->Size !=
                map->checkedLength))) :
         (!page4kMapping && !fourPageWcMapping &&
          map->Flags != cacheFlags &&
          map->Flags != (cacheFlags | kernelFlags))) ||
        (map->checkedPhase != VMM_PHASE_MAPPED &&
         map->checkedPhase != VMM_PHASE_MAP_SENT &&
         map->checkedPhase != VMM_PHASE_LOCAL_MAPPED_NO_KERNEL &&
         map->checkedPhase != VMM_PHASE_UNMAP_SENT &&
         map->checkedPhase != VMM_PHASE_REMOTE_UNMAPPED &&
         map->checkedPhase != VMM_PHASE_VIEW_RELEASED))
    {
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CACHE48 H01 stage=shape status=0x%x\n",
            NV_ERR_NOT_SUPPORTED);
        return NV_ERR_NOT_SUPPORTED;
    }
    if (map->checkedPhase == VMM_PHASE_UNMAP_SENT &&
        (!checkedPteMapping || !map->checkedPteTeardown))
        return NV_ERR_STATE_IN_USE;
    if (map->checkedPhase != VMM_PHASE_VIEW_RELEASED) {
        status = _vmmLocalSysViewCheckPolicy(map->pMemDesc,
                                              writeCombinedMapping);
        if (status != NV_OK) {
            MEMORY_DESCRIPTOR *view = map->pMemDesc;
            MEMORY_DESCRIPTOR *root = view == NULL ? NULL :
                view->_pParentDescriptor;
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE48 H01 stage=view status=0x%x\n", status);
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE49 J00 view=%u root=%u "
                "vas=%u alloc=%u ref=%u child=%u iommu=%u pma=%u heap=%u "
                "off=0x%llx size=0x%llx memdata=%u releasecb=%u destroycb=%u "
                "internal=%u standby=%u deferred=%u subdev=%u cpu=%u gpu=%u p2p=%u\n",
                view != NULL, root != NULL,
                view != NULL && view->_addressSpace == ADDR_SYSMEM,
                view != NULL ? view->Allocated : 0,
                view != NULL ? view->RefCount : 0,
                view != NULL ? view->childDescriptorCnt : 0,
                view != NULL && view->_pIommuMappings != NULL,
                view != NULL && view->pPmaAllocInfo != NULL,
                view != NULL && view->pHeap != NULL,
                view != NULL ? view->subMemOffset : 0,
                view != NULL ? view->Size : 0,
                view != NULL && memdescGetMemData(view) != NULL,
                view != NULL && view->_pMemDataReleaseCallback != NULL,
                view != NULL && memdescGetDestroyCallbackList(view) != NULL,
                view != NULL && view->_pInternalMapping != NULL,
                view != NULL && view->_pStandbyBuffer != NULL,
                view != NULL && view->bDeferredFree,
                view != NULL && memdescHasSubDeviceMemDescs(view),
                view != NULL ? memdescGetCpuCacheAttrib(view) : 0,
                view != NULL ? memdescGetGpuCacheAttrib(view) : 0,
                view != NULL ? memdescGetGpuP2PCacheAttrib(view) : 0);
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE49 J01 gpueq=%u vas=%u alloc=%u ref=%u dup=%u "
                "parent=%u child=%u iommu=%u pma=%u heap=%u size=0x%llx "
                "memdata=%u releasecb=%u destroycb=%u internal=%u standby=%u "
                "deferred=%u subdev=%u egm=%u cpuonly=%u bar1=%u skipiommu=%u "
                "cpu=%u gpu=%u p2p=%u\n",
                root != NULL && root->pGpu == view->pGpu,
                root != NULL && root->_addressSpace == ADDR_SYSMEM,
                root != NULL ? root->Allocated : 0,
                root != NULL ? root->RefCount : 0,
                root != NULL ? root->DupCount : 0,
                root != NULL && root->_pParentDescriptor != NULL,
                root != NULL ? root->childDescriptorCnt : 0,
                root != NULL && root->_pIommuMappings != NULL,
                root != NULL && root->pPmaAllocInfo != NULL,
                root != NULL && root->pHeap != NULL,
                root != NULL ? root->Size : 0,
                root != NULL && memdescGetMemData(root) != NULL,
                root != NULL && root->_pMemDataReleaseCallback != NULL,
                root != NULL && memdescGetDestroyCallbackList(root) != NULL,
                root != NULL && root->_pInternalMapping != NULL,
                root != NULL && root->_pStandbyBuffer != NULL,
                root != NULL && root->bDeferredFree,
                root != NULL && memdescHasSubDeviceMemDescs(root),
                root != NULL && memdescIsEgm(root),
                root != NULL && memdescGetFlag(root, MEMDESC_FLAGS_CPU_ONLY),
                root != NULL && memdescGetFlag(root,
                    MEMDESC_FLAGS_MAP_SYSCOH_OVER_BAR1),
                root != NULL && memdescGetFlag(root,
                    MEMDESC_FLAGS_SKIP_IOMMU_MAPPING),
                root != NULL ? memdescGetCpuCacheAttrib(root) : 0,
                root != NULL ? memdescGetGpuCacheAttrib(root) : 0,
                root != NULL ? memdescGetGpuP2PCacheAttrib(root) : 0);
            return status;
        }
    }
    subdevInst = gpumgrGetSubDeviceInstanceFromGpu(
        gpumgrGetParentGPU(p->pGpu));
    if (subdevInst >= NV_MAX_SUBDEVICES)
        return NV_ERR_INVALID_STATE;
    if (map->checkedPhase == VMM_PHASE_MAP_SENT) {
        if (!checkedPteMapping || !map->checkedDmaRetireRequired ||
            map->KernelPriv != NULL)
            return NV_ERR_INVALID_STATE;
        status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
            p->hBroadcastDevice, vm->hVASpace, &scope);
        if (status != NV_OK)
            return status;
        status = _vmmLocalSysAdmitTeardownChecked(
            RES_GET_CLIENT(vm), p->pGpu, scope, map, NV_TRUE);
        if (status != NV_OK)
            return status;
    } else if (map->checkedPhase == VMM_PHASE_MAPPED) {
        if (needKernel != (map->KernelVAddr[subdevInst] != NULL) ||
            (!needKernel && map->KernelPriv != NULL))
            return NV_ERR_INVALID_STATE;
        status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
            p->hBroadcastDevice, vm->hVASpace, &scope);
        if (status != NV_OK) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE48 H01 stage=scope status=0x%x\n", status);
            return status;
        }
        status = _vmmLocalSysAdmitTeardownChecked(
            RES_GET_CLIENT(vm), p->pGpu, scope, map, checkedPteMapping);
        if (status != NV_OK) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE48 H01 stage=channel status=0x%x\n", status);
            return status;
        }
    } else if (map->checkedPhase == VMM_PHASE_LOCAL_MAPPED_NO_KERNEL) {
        if (!needKernel || map->KernelPriv != NULL ||
            map->KernelVAddr[subdevInst] != NULL)
            return NV_ERR_INVALID_STATE;
        status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
            p->hBroadcastDevice, vm->hVASpace, &scope);
        if (status != NV_OK) return status;
        if (checkedPteMapping) {
            status = _vmmLocalSysAdmitTeardownChecked(
                RES_GET_CLIENT(vm), p->pGpu, scope, map, NV_TRUE);
            if (status != NV_OK) {
                NV_PRINTF(LEVEL_ERROR,
                    "RTX615_CACHE48 H01 stage=rollback-channel status=0x%x\n",
                    status);
                return status;
            }
        }
    } else if (map->checkedPhase == VMM_PHASE_UNMAP_SENT) {
        status = vaspaceGetByHandleOrDeviceDefault(RES_GET_CLIENT(vm),
            p->hBroadcastDevice, vm->hVASpace, &scope);
        if (status != NV_OK) return status;
        if (checkedPteMapping && !map->checkedPteWriteComplete) {
            status = _vmmLocalSysAdmitTeardownChecked(
                RES_GET_CLIENT(vm), p->pGpu, scope, map, NV_TRUE);
            if (status != NV_OK) {
                NV_PRINTF(LEVEL_ERROR,
                    "RTX615_CACHE48 H01 stage=retry-channel status=0x%x\n",
                    status);
                return status;
            }
        }
    }
    if (map->checkedPhase == VMM_PHASE_MAP_SENT ||
        map->checkedPhase == VMM_PHASE_MAPPED ||
        map->checkedPhase == VMM_PHASE_LOCAL_MAPPED_NO_KERNEL ||
        map->checkedPhase == VMM_PHASE_UNMAP_SENT) {
        if (map->KernelVAddr[subdevInst] != NULL) {
            memdescUnmapOld(map->pMemDesc, NV_TRUE,
                            map->KernelVAddr[subdevInst], map->KernelPriv);
            map->KernelVAddr[subdevInst] = NULL;
            map->KernelPriv = NULL;
        }
        if (map->checkedPhase != VMM_PHASE_UNMAP_SENT)
            map->checkedPhase = VMM_PHASE_UNMAP_SENT;
        status = dmaFreeMap(p->pGpu, GPU_GET_DMA(p->pGpu), scope, vm, map,
            DRF_DEF(OS47, _FLAGS, _DEFER_TLB_INVALIDATION, _FALSE));
        if (status != NV_OK)
        {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE48 H01 stage=dma status=0x%x\n", status);
            return status == NV_ERR_GPU_IN_FULLCHIP_RESET ?
                   NV_ERR_INVALID_STATE : status;
        }
        map->checkedPhase = VMM_PHASE_REMOTE_UNMAPPED;
        map->checkedDmaRetireRequired = NV_FALSE;
    }
    if (map->checkedPhase == VMM_PHASE_REMOTE_UNMAPPED) {
        status = _vmmReleaseLocalSysViewCheckedPolicy(&map->pMemDesc,
                                                       writeCombinedMapping);
        if (status != NV_OK) {
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE48 H01 stage=release status=0x%x\n", status);
            return status;
        }
        map->checkedPhase = VMM_PHASE_VIEW_RELEASED;
    }
    status = intermapDelDmaMapping(RES_GET_CLIENT(vm), vm, p->dmaOffset,
                                   p->gpuMask);
    if (status != NV_OK) return status;
    portAtomicDecrementU32(&vmmCheckedMappings);
    --((nv_priv_t *)NV_GET_NV_PRIV(NV_GET_NV_STATE(p->pGpu)))->vmm_mapping_count;
    return NV_OK;
}
static CLI_DMA_MAPPING_INFO *_virtmemOwnedInterMapChecked(
    RsResourceRef *ref, RsInterMapping *owner, NvU64 key, NvU32 mask,
    void *token)
{
    VirtualMemory *vm = dynamicCast(ref->pResource, VirtualMemory);
    CLI_DMA_MAPPING_INFO *map;
    CLI_DMA_MAPPING_INFO *owned = NULL;
    PNODE node;
    if (vm == NULL || owner == NULL || token == NULL ||
        owner->pMapperRef != ref ||
        owner->pMappableRef == NULL || owner->pContextRef == NULL ||
        owner->dmaOffset != key || owner->size == 0)
        return NULL;

    /* A map being finalized can still be stored at the pending key while the
     * RS record is already at its final key.  Enumerate by the one-use token,
     * never by range, and require a unique exact owner. */
    if (vm->pDmaMappingList == NULL)
        return NULL;
    btreeEnumStart(0, &node, vm->pDmaMappingList);
    while (node != NULL)
    {
        map = node->Data;
        while (map != NULL)
        {
            if (map->checkedOwnerToken == token)
            {
                if (owned != NULL)
                    return NULL;
                owned = map;
            }
            map = map->pNext;
        }
        btreeEnumNext(&node, vm->pDmaMappingList);
    }
    map = owned;
    if (map == NULL || map->gpuMask != mask ||
        map->checkedMemory != owner->pMappableRef->hResource ||
        map->checkedLength != owner->size || map->Flags != owner->flags ||
        map->Flags2 != owner->flags2 ||
        (map->checkedKey != key && map->DmaOffset != key))
        return NULL;
    return map;
}

NvBool virtmemKeepFailedInterMapChecked(RsResourceRef *ref,
                                        RsInterMapping *owner,
                                        NvU64 key, NvU32 mask, void *token)
{
    CLI_DMA_MAPPING_INFO *map = _virtmemOwnedInterMapChecked(
        ref, owner, key, mask, token);
    if (map == NULL ||
        (map->checkedPhase == 0 && !map->map40Experimental))
        return NV_FALSE;
    map->checkedOwnerToken = NULL;
    return NV_TRUE;
}

NV_STATUS virtmemFinishInterMapChecked(RsResourceRef *ref,
                                       RsInterMapping *owner,
                                       NvU64 key, NvU32 mask, void *token)
{
    CLI_DMA_MAPPING_INFO *map = _virtmemOwnedInterMapChecked(
        ref, owner, key, mask, token);
    if (map == NULL ||
        (map->checkedPhase == 0 && !map->map40Experimental))
        return NV_ERR_INVALID_STATE;
    if (map->map40Experimental && map->map40PendingFinalize)
    {
        if (map->checkedKey != key)
        {
            NV_STATUS status = intermapMoveDmaMapping(
                dynamicCast(ref->pResource, VirtualMemory),
                map->checkedKey, key, mask, map);
            if (status != NV_OK)
                return status;
            map->checkedKey = key;
        }
        map->map40PendingFinalize = NV_FALSE;
        map->map40Counted = NV_TRUE;
        portAtomicIncrementU32(&vmmCheckedMappings);
    }
    map->checkedOwnerToken = NULL;
    return NV_OK;
}

static NV_STATUS _virtmemMap40PublishPending(RsClient *client,
                                              VirtualMemory *vm,
                                              CLI_DMA_MAPPING_INFO *map,
                                              NvU32 mask)
{
    NV_STATUS status = intermapRegisterDmaMapping(client, vm, map,
                                                   VMM_MAP40_PENDING_KEY,
                                                   mask);
    if (status == NV_OK)
        map->checkedPhase = VMM_PHASE_MAP_SENT;
    return status;
}

static NV_STATUS _virtmemMap40PublishFinal(VirtualMemory *vm,
                                            CLI_DMA_MAPPING_INFO *map,
                                            NvU32 mask)
{
    CLI_DMA_MAPPING_INFO *owned;

    /* Validate that the pending reservation is still this transaction, but
     * leave it in place until RS has moved its own record. */
    owned = intermapGetDmaMapping(vm, VMM_MAP40_PENDING_KEY, mask);
    if (owned != map || map->DmaOffset == VMM_MAP40_PENDING_KEY)
        return NV_ERR_INVALID_STATE;
    map->checkedPhase = VMM_PHASE_MAPPED;
    return NV_OK;
}

static NV_STATUS _virtmemRollbackMap40KernelFailure(
    OBJGPU *gpu, VirtMemAllocator *dma, OBJVASPACE *vas,
    VirtualMemory *vm, CLI_DMA_MAPPING_INFO *map, NV_STATUS mapStatus)
{
    NV_STATUS rollbackStatus;

    if (map == NULL || !map->map40Experimental ||
        map->checkedPhase != VMM_PHASE_MAPPED)
        return NV_ERR_INVALID_STATE;
    map->checkedPhase = VMM_PHASE_UNMAP_SENT;
    rollbackStatus = dmaFreeMap(gpu, dma, vas, vm, map,
        DRF_DEF(OS47, _FLAGS, _DEFER_TLB_INVALIDATION, _FALSE));
    if (rollbackStatus != NV_OK)
        return rollbackStatus;
    map->checkedDmaRetireRequired = NV_FALSE;
    map->checkedPhase = VMM_PHASE_REMOTE_UNMAPPED;
    return mapStatus;
}

static NvBool _virtmemRejectCheckedPartialUnmap(
    CLI_DMA_MAPPING_INFO *map, NvBool partial)
{
    return partial && map != NULL &&
        (map->checkedPteTeardown || map->checkedPhase != 0 ||
         map->checkedGenericTeardown);
}

static NV_STATUS _virtmemMap40DetachOwned(RsClient *client,
                                           VirtualMemory *vm,
                                           CLI_DMA_MAPPING_INFO *map,
                                           NvU32 mask,
                                           MEMORY_DESCRIPTOR **descriptor,
                                           NvBool *counted)
{
    NV_STATUS status;
    MEMORY_DESCRIPTOR *savedDescriptor;
    NvBool savedCounted;

    if (map == NULL || descriptor == NULL || counted == NULL ||
        map->pMemDesc == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    savedDescriptor = map->pMemDesc;
    savedCounted = map->map40Counted;
    *descriptor = NULL;
    *counted = NV_FALSE;
    status = intermapDelDmaMapping(client, vm, map->checkedKey, mask);
    if (status != NV_OK)
        return status;
    *descriptor = savedDescriptor;
    *counted = savedCounted;
    return NV_OK;
}
#endif

NV_STATUS
virtmemMapTo_IMPL
(
    VirtualMemory *pVirtualMemory,
    RS_RES_MAP_TO_PARAMS *pParams
)
{
#if defined(NV_SUNOS)
    NvBool bMap40Experimental = virtmemMap40ExperimentalInterMap(
        RES_GET_REF(pVirtualMemory), pParams->pMemoryRef,
        pParams->pMemoryRef != NULL ? pParams->pMemoryRef->pParentRef : NULL,
        pParams->offset, pParams->length, pParams->flags, pParams->flags2);
    if (pParams->pGpu != NULL && IsTU102(pParams->pGpu))
    {
        if (RES_GET_HANDLE(pVirtualMemory) == ILLUMOS_WATCHDOG_VIRTUAL &&
            staticCast(pVirtualMemory, Memory)->bRpcAlloc &&
            gpuIsSplitVasManagementServerClientRmEnabled(pParams->pGpu))
            return _virtmemWatchdogHybridMapChecked(pVirtualMemory, pParams);
        if (!bMap40Experimental && pParams->pSrcMemDesc != NULL &&
            pParams->pSrcMemDesc->_addressSpace == ADDR_FBMEM)
            return _virtmemFbMapChecked(pVirtualMemory, pParams);
        if (!bMap40Experimental)
            return _virtmemMapChecked(pVirtualMemory, pParams);
    }
#endif
    NV_STATUS   status                = NV_ERR_NOT_SUPPORTED;
    Memory         *pMemory           = staticCast(pVirtualMemory, Memory);
    OBJGPU         *pGpu              = pParams->pGpu;
    OBJGPU         *pSrcGpu           = pParams->pSrcGpu;
    RsClient       *pClient           = RES_GET_CLIENT(pVirtualMemory);
    MemoryManager  *pMemoryManager    = GPU_GET_MEMORY_MANAGER(pGpu);
    RsResourceRef  *pMemoryRef        = pParams->pMemoryRef;
    NvHandle        hClient           = pClient->hClient;
    NvHandle        hBroadcastDevice  = pParams->hBroadcastDevice;
    NvHandle        hVirtualMem       = RES_GET_HANDLE(pVirtualMemory);
    NvHandle        hMemoryDevice     = pParams->hMemoryDevice;
    NvU32           gpuMask           = pParams->gpuMask;
    NvU64           offset            = pParams->offset;    // offset into pMemoryRef to map
    NvU64           length            = pParams->length;
    NvU32           flags             = pParams->flags;
    NvU32           flags2            = pParams->flags2;
    NvU32           p2p               = DRF_VAL(OS46, _FLAGS, _P2P_ENABLE, pParams->flags);

    VirtMemAllocator     *pDma                  = GPU_GET_DMA(pGpu);
    MEMORY_DESCRIPTOR    *pSrcMemDesc           = pParams->pSrcMemDesc;
    NvU64                *pDmaOffset            = pParams->pDmaOffset;  // return VirtualMemory offset
    CLI_DMA_MAPPING_INFO *pDmaMappingInfo       = NULL;
    OBJVASPACE           *pVas                  = NULL;
    Memory               *pSrcMemory            = dynamicCast(pMemoryRef->pResource, Memory);

    NvU32       tgtAddressSpace   = ADDR_UNKNOWN;
    NvBool      bDmaMappingRegistered = NV_FALSE;
    NvBool      bFlaMapping           = pParams->bFlaMapping;
    NvBool      bIsIndirectPeer       = NV_FALSE;
    NvBool      bEncrypted;
    NvBool      bIsSysmem             = NV_FALSE;
    NvBool      bBar1P2P              = (p2p && kbusHasPcieBar1P2PMapping_HAL(pGpu,
                                                                              GPU_GET_KERNEL_BUS(pGpu),
                                                                              pSrcGpu,
                                                                              GPU_GET_KERNEL_BUS(pSrcGpu)));
    NvBool      bKernelMappingRequired = FLD_TEST_DRF(OS46, _FLAGS, _KERNEL_MAPPING, _ENABLE, flags);
    NvBool      bSetPteKind = NV_FALSE;
    NvU32       pteKind;

#if defined(NV_SUNOS)
    /* A raw RM DMA map has no UVM owner to revoke it at process exit. */
    if (!bMap40Experimental && !os_umem_map_allowed(pSrcMemDesc, hClient))
        return NV_ERR_NOT_SUPPORTED;
#endif

    //
    // Allow unicast on NV01_MEMORY_VIRTUAL object, but maintain the broadcast
    // requirement for NV50_MEMORY_VIRTUAL.
    //
    if (pParams->bSubdeviceHandleProvided && !pVirtualMemory->bAllowUnicastMapping)
    {
        NV_PRINTF(LEVEL_ERROR, "Unicast mappings into virtual memory object not supported.\n");
        return NV_ERR_NOT_SUPPORTED;
    }

    status = vaspaceGetByHandleOrDeviceDefault(pClient, hBroadcastDevice, pVirtualMemory->hVASpace, &pVas);
    if (status != NV_OK)
        return status;

    //
    // Use the encryption setting of the virtual allocation.
    // This makes sense, since the same physical mem descriptor could have
    // more than one mapping, each with different encryption settings.
    //
    bEncrypted = memdescGetFlag(pMemory->pMemDesc, MEMDESC_FLAGS_ENCRYPTED);

    // Validate the offset and limit passed in.
    if (offset + length > pSrcMemDesc->Size)
        return NV_ERR_INVALID_BASE;

    status = intermapCreateDmaMapping(pClient, pVirtualMemory, &pDmaMappingInfo, flags, flags2);
    if (status != NV_OK)
        return status;
#if defined(NV_SUNOS)
    if (bMap40Experimental)
    {
        pDmaMappingInfo->map40Experimental = NV_TRUE;
        pDmaMappingInfo->map40PendingFinalize = NV_TRUE;
        pDmaMappingInfo->checkedKey = VMM_MAP40_PENDING_KEY;
        pDmaMappingInfo->checkedLength = pParams->length;
        pDmaMappingInfo->checkedMappedLength = pParams->length;
        pDmaMappingInfo->checkedMemory = pParams->pMemoryRef->hResource;
        pDmaMappingInfo->checkedOwnerToken = pParams->ppMemDesc;
    }
#endif

    if (bBar1P2P)
    {
        DMA_BAR1P2P_MAPPING_PRARAMS params = {0};

        params.pVas = pVas;
        params.pPeerGpu = pSrcGpu;
        params.pPeerMemDesc = pSrcMemDesc;
        params.flags = flags;
        params.offset = offset;
        params.length = length;
        params.pDmaMappingInfo = pDmaMappingInfo;

        status = dmaAllocBar1P2PMapping_HAL(pGpu, pDma, &params);
        if (status != NV_OK)
            goto done;

        // Adjust local variables for the BAR1 P2P mappings
        pSrcMemDesc = params.pMemDescOut;
        flags = params.flagsOut;
        offset = params.offsetOut;
    }

    //
    // Determine target address space.  If we're mapping fbmem from
    // one gpu for use by another, then we need to treat that memory as
    // ADDR_SYSMEM.
    //
    tgtAddressSpace = memdescGetAddressSpace(memdescGetMemDescFromGpu(pSrcMemDesc, pGpu));
    if ((pSrcGpu != pGpu) && (tgtAddressSpace == ADDR_FBMEM))
    {
        tgtAddressSpace = ADDR_SYSMEM;

        if (gpumgrCheckIndirectPeer(pGpu, pSrcGpu))
            bIsIndirectPeer = NV_TRUE;
    }

    // Different cases for vidmem & system memory.
    bIsSysmem = (tgtAddressSpace == ADDR_SYSMEM);

    //
    // Create a MEMORY_DESCRIPTOR describing this region of the memory
    // alloc in question
    //
    status = memdescCreateSubMem(&pDmaMappingInfo->pMemDesc, pSrcMemDesc, pGpu, offset, length);
    if (status != NV_OK)
        goto done;

#if defined(NV_SUNOS)
    pDmaMappingInfo->gpuMask = gpuMask;
    /* Generic mappings are deliberately not enrolled in checked teardown.
     * The durable RS owner is prelinked only for the selected Map40/50a0
     * transaction.  Enrolling an ordinary map here could preserve a CLI node
     * after a failed GPU update without any RS record capable of retrying it. */
#endif

    SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY)
    memdescSetFlag(memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu),
               MEMDESC_FLAGS_ENCRYPTED,
               bEncrypted);
    SLI_LOOP_END

    if (FLD_TEST_DRF(OS46, _FLAGS, _ENABLE_FORCE_COMPRESSED_MAP, _TRUE, flags) &&
        pSrcMemDesc->pGpu != NULL && memmgrIsKindCompressible(pMemoryManager, memdescGetPteKind(pSrcMemDesc)))
    {
        // Only makes sense for compressed allocations
        memdescSetFlag(pSrcMemDesc, MEMDESC_FLAGS_MAP_FORCE_COMPRESSED_MAP, NV_TRUE);
    }

    if (FLD_TEST_DRF(OS46, _FLAGS, _PAGE_KIND_OVERRIDE, _YES, flags) &&
        FLD_TEST_DRF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL, flags))
    {
        NV_PRINTF(LEVEL_ERROR, "FLAGS_PAGE_KIND_VIRTUAL and FLAGS_PAGE_KIND_OVERRIDE_YES cannot both be set\n");
        status = NV_ERR_INVALID_ARGUMENT;
        goto done;
    }

    if (FLD_TEST_DRF(OS46, _FLAGS, _PAGE_KIND_OVERRIDE, _YES, flags))
    {
        if (!memmgrIsKind_HAL(pMemoryManager, FB_IS_KIND_SUPPORTED, pParams->kindOverride))
        {
            NV_PRINTF(LEVEL_ERROR, "PTE kind override of %d is not supported\n", pParams->kindOverride);
            status = NV_ERR_INVALID_ARGUMENT;
            goto done;
        }
        pteKind = pParams->kindOverride;
        bSetPteKind = NV_TRUE;
    }

    if (FLD_TEST_DRF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL, flags))
    {
        NV_ASSERT(memdescGetFlag(pMemory->pMemDesc, MEMDESC_FLAGS_SET_KIND));
        pteKind = memdescGetPteKind(pMemory->pMemDesc);
        bSetPteKind = NV_TRUE;
    }

    if (bSetPteKind)
    {
        if (memdescGetFlag(pSrcMemDesc, MEMDESC_FLAGS_MAP_FORCE_COMPRESSED_MAP) &&
            !memmgrIsKindCompressible(pMemoryManager, pteKind))
        {
            NvBool bDisablePlc = memmgrIsKind_HAL(pMemoryManager,
                                                  FB_IS_KIND_DISALLOW_PLC,
                                                  memdescGetPteKind(pSrcMemDesc));

            //
            // Use the compressed version of the requested kind that matches
            // the PLC setting of the physical allocation.
            //
            pteKind = memmgrGetCompressedKind_HAL(pMemoryManager, pteKind, bDisablePlc);
        }

        SLI_LOOP_START(SLI_LOOP_FLAGS_BC_ONLY | SLI_LOOP_FLAGS_IGNORE_REENTRANCY);
        {
            NvU32 perGpuKind = pteKind;
            NvBool downgradeToUncompressed = NV_FALSE;
            if (tgtAddressSpace == ADDR_SYSMEM && !memmgrComprSupported(pMemoryManager, ADDR_SYSMEM))
            {
                // If system memory does not support compression fallback to using
                // the uncompressed version of the same kind.
                NV_PRINTF(LEVEL_INFO,
                          "downgrading pteKind 0x%x -> uncompressed since sysmem compression is unsupported "
                          "(hClient=0x%x hDma=0x%x hMemory=0x%x tgtAS=%d)\n",
                          perGpuKind, hClient, hVirtualMem,
                          RES_GET_HANDLE(pSrcMemory),
                          tgtAddressSpace);
                downgradeToUncompressed = NV_TRUE;
            }
            else if (memmgrIsKindCompressible(pMemoryManager, perGpuKind) &&
                     !memmgrIsKindCompressible(pMemoryManager, memdescGetPteKind(pSrcMemDesc)))
            {
                //
                // Chosen or overriden pteKind is compressible, but the physical backing (pSrcMemDesc)
                // carries an uncompressed kind — meaning the physical allocation has no comptag
                // resources.  Downgrade to the uncompressed equivalent so the installed
                // PTEs match the allocation semantics.
                //
                NV_PRINTF(LEVEL_INFO,
                          "downgrading pteKind 0x%x -> uncompressed for "
                          "PAGE_KIND_VIRTUAL mapping over uncompressed physical backing "
                          "(hClient=0x%x hDma=0x%x hMemory=0x%x tgtAS=%d srcKind=0x%x)\n",
                          perGpuKind, hClient, hVirtualMem,
                          RES_GET_HANDLE(pSrcMemory),
                          tgtAddressSpace,
                          memdescGetPteKind(pSrcMemDesc));
                downgradeToUncompressed = NV_TRUE;
            }

            if (downgradeToUncompressed)
            {
                perGpuKind = memmgrGetUncompressedKind_HAL(pGpu, pMemoryManager, perGpuKind, 0);
            }
            memdescSetPteKind(memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu), perGpuKind);
        }
        SLI_LOOP_END;
    }

    if (bIsSysmem ||
        (tgtAddressSpace == ADDR_FABRIC_MC) ||
        (tgtAddressSpace == ADDR_FABRIC_V2))
    {
        // if GPUs are indirect peers, create TCE mappings
        if (bIsIndirectPeer)
        {
            //
            // TODO: Ideally memdescMapIommu should be called on FB memdesc with
            // pSrcGpu That would clearly convey that memory is owned by pSrcGpu and
            // we are trying to create IOMMU mappings for pGpu. This effort is being
            // tracked in bug 2043603
            //
            status = memdescMapIommu(pDmaMappingInfo->pMemDesc, pGpu->busInfo.iovaspaceId);
            if (status != NV_OK)
            {
                NV_PRINTF(LEVEL_ERROR, "DMA map pages failed for requested GPU!\n");
                goto done;
            }
        }

        // Monolithic CPU RM or SPLIT_VAS_MGMT
        if (!pMemory->bRpcAlloc || gpuIsSplitVasManagementServerClientRmEnabled(pGpu))
        {
            pDmaMappingInfo->DmaOffset = *pDmaOffset; // in case this is 'in'

#if defined(NV_SUNOS)
            if (bMap40Experimental)
            {
                /* Publish ownership before dmaAllocMap can touch GPU state.
                 * The existing B-tree node is moved after the allocator
                 * selects its final VA. */
                status = _virtmemMap40PublishPending(pClient, pVirtualMemory,
                                                     pDmaMappingInfo,
                                                     gpuMask);
                if (status != NV_OK)
                    goto done;
                bDmaMappingRegistered = NV_TRUE;
            }
#endif

            // allocate mapping in VirtualMemory object
            status = dmaAllocMap(pGpu, pDma, pVas, pVirtualMemory, pSrcMemory, pDmaMappingInfo);
#if defined(NV_SUNOS)
            if (pDmaMappingInfo->checkedCliRegistered)
                bDmaMappingRegistered = NV_TRUE;
#endif
            if (status != NV_OK)
            {
#if defined(NV_SUNOS)
                if (bMap40Experimental)
                    pDmaMappingInfo->checkedPhase =
                        pDmaMappingInfo->checkedDmaRetireRequired ?
                        VMM_PHASE_MAP_SENT : VMM_PHASE_PREPARED;
#endif
                goto done;
            }

#if defined(NV_SUNOS)
            if (bMap40Experimental)
            {
                status = _virtmemMap40PublishFinal(pVirtualMemory,
                                                   pDmaMappingInfo,
                                                   gpuMask);
                if (status != NV_OK)
                    goto done;
            }
            else
#endif
            {
                status = intermapRegisterDmaMapping(pClient, pVirtualMemory,
                    pDmaMappingInfo, pDmaMappingInfo->DmaOffset, gpuMask);
                if (status != NV_OK)
                {
                    NV_STATUS rollbackStatus = dmaFreeMap(pGpu, pDma, pVas,
                        pVirtualMemory, pDmaMappingInfo,
                        DRF_DEF(OS47, _FLAGS,
                            _DEFER_TLB_INVALIDATION, _FALSE));
                    if (rollbackStatus != NV_OK)
                    {
                        /* The page-table outcome is still owned by this
                         * descriptor.  Fail-stop without destroying it; a
                         * dangling live PTE is less safe than a quarantined
                         * allocation retained for host recovery. */
                        return rollbackStatus;
                    }
                    goto done;
                }
            }

            bDmaMappingRegistered = NV_TRUE;

            // If a kernel mapping has been requested, create one
            if (bKernelMappingRequired)
            {
                status = memdescMapOld(pDmaMappingInfo->pMemDesc,
                                       0,
                                       pDmaMappingInfo->pMemDesc->Size,
                                       NV_TRUE, NV_PROTECT_READ_WRITE,
                                       &pDmaMappingInfo->KernelVAddr[gpumgrGetSubDeviceInstanceFromGpu(gpumgrGetParentGPU(pGpu))],
                                       &pDmaMappingInfo->KernelPriv);

                if (status != NV_OK)
                {
#if defined(NV_SUNOS)
                    if (bMap40Experimental && bDmaMappingRegistered)
                        return _virtmemRollbackMap40KernelFailure(
                            pGpu, pDma, pVas, pVirtualMemory,
                            pDmaMappingInfo, status);
#endif
                    goto done;
                }
            }

            *pDmaOffset = pDmaMappingInfo->DmaOffset;
        } // !IS_VIRTUAL(pGpu) && !IS_GSP_CLIENT(pGpu)
    }
    else if (tgtAddressSpace == ADDR_FBMEM)
    {
        pDmaMappingInfo->DmaOffset = *pDmaOffset; // in case this is 'in'

        // Monolithic CPU RM or SPLIT_VAS_MGMT
        if (!pMemory->bRpcAlloc || gpuIsSplitVasManagementServerClientRmEnabled(pGpu))
        {
            /* Reserve the recoverable Map40/50a0 owner before the first GPU
             * update.  Ordinary mappings retain the historical order. */
#if defined(NV_SUNOS)
            if (bMap40Experimental)
            {
                status = _virtmemMap40PublishPending(pClient, pVirtualMemory,
                                                     pDmaMappingInfo,
                                                     gpuMask);
                if (status != NV_OK)
                    goto done;
                bDmaMappingRegistered = NV_TRUE;
            }
#endif

            // allocate mapping in VirtualMemory object
            status = dmaAllocMap(pGpu, pDma, pVas, pVirtualMemory, pSrcMemory, pDmaMappingInfo);
#if defined(NV_SUNOS)
            if (pDmaMappingInfo->checkedCliRegistered)
                bDmaMappingRegistered = NV_TRUE;
#endif
            if (status != NV_OK)
            {
#if defined(NV_SUNOS)
                if (bMap40Experimental)
                    pDmaMappingInfo->checkedPhase =
                        pDmaMappingInfo->checkedDmaRetireRequired ?
                        VMM_PHASE_MAP_SENT : VMM_PHASE_PREPARED;
#endif
                goto done;
            }

            *pDmaOffset = pDmaMappingInfo->DmaOffset;

#if defined(NV_SUNOS)
            if (bMap40Experimental)
            {
                status = _virtmemMap40PublishFinal(pVirtualMemory,
                                                   pDmaMappingInfo,
                                                   gpuMask);
                if (status != NV_OK)
                    goto done;
            }
            else
#endif
            {
                status = intermapRegisterDmaMapping(pClient, pVirtualMemory,
                    pDmaMappingInfo, pDmaMappingInfo->DmaOffset, gpuMask);
                if (status != NV_OK)
                {
                    NV_STATUS rollbackStatus = dmaFreeMap(pGpu, pDma, pVas,
                        pVirtualMemory, pDmaMappingInfo,
                        DRF_DEF(OS47, _FLAGS,
                            _DEFER_TLB_INVALIDATION, _FALSE));
                    if (rollbackStatus != NV_OK)
                    {
                        return rollbackStatus;
                    }
                    goto done;
                }
            }

            bDmaMappingRegistered = NV_TRUE;

            if (bKernelMappingRequired)
            {
                status = _virtmemAllocKernelMapping(pGpu, pVas, pDmaMappingInfo, offset, length, pSrcMemory);
                if (status != NV_OK)
                {
#if defined(NV_SUNOS)
                    if (bMap40Experimental && bDmaMappingRegistered)
                        return _virtmemRollbackMap40KernelFailure(
                            pGpu, pDma, pVas, pVirtualMemory,
                            pDmaMappingInfo, status);
#endif
                    goto done;
                }
            }

            *pDmaOffset = pDmaMappingInfo->DmaOffset;
        } // if (!IS_VIRTUAL(pGpu) && !IS_GSP_CLIENT(pGpu))
    }
    else
    {
        // unknown (or mixed vidmem+sysmem?) mem case
        status = NV_ERR_INVALID_OBJECT_HANDLE;
        goto done;
    }

    if (RMCFG_CLASS_NV50_P2P &&
        !bFlaMapping &&
        (bBar1P2P || DRF_VAL(OS46, _FLAGS, _P2P_ENABLE, pDmaMappingInfo->Flags) == NVOS46_FLAGS_P2P_ENABLE_NOSLI))
    {
        //
        // if we are on SLI and trying to map peer memory between two GPUs
        // on the same device, we don't rely on dynamic p2p mailbox setup.
        // SLI uses static p2p mailbox and hence will not have any
        // P2P object associated with it
        //
        if ((hBroadcastDevice == hMemoryDevice) && IsSLIEnabled(pGpu))
        {
            goto vgpu_send_rpc;
        }

        pDmaMappingInfo->bP2P = NV_TRUE;
    }

vgpu_send_rpc:

    if (pMemory->bRpcAlloc)
    {
        NVOS46_PARAMETERS params = {0};

        params.hClient = hClient;
        params.hDevice = hBroadcastDevice;
        params.hDma = hVirtualMem;
        params.hMemory = pMemoryRef->hResource;
        params.offset = offset;
        params.length = length;
        params.flags = flags;
        params.dmaOffset = *pDmaOffset;
        if (bSetPteKind)
        {
            params.kindOverride = pteKind;
        }

        NV_RM_RPC_MAP_MEMORY_DMA(pGpu, &params, status);
        if (status != NV_OK)
            goto done;

        *pDmaOffset = params.dmaOffset;

        if ((IS_VIRTUAL(pGpu) || IS_GSP_CLIENT(pGpu)) &&
            !gpuIsSplitVasManagementServerClientRmEnabled(pGpu))
        {
            //
            // vGPU doesn't understand subdevice handles.  But clients map memory
            // with subdevice handles and we don't want that to fail on vGPU.
            // Currently, we just pass down the broadcast device handle to the host
            // (which should be equivalent if SLI is disabled).  This will need to
            // be revisited if vGPU ever supports SLI.
            //
            NV_ASSERT(!IsSLIEnabled(pGpu));

            pDmaMappingInfo->DmaOffset = *pDmaOffset;

            status = intermapRegisterDmaMapping(pClient, pVirtualMemory, pDmaMappingInfo,
                                                pDmaMappingInfo->DmaOffset, gpuMask);
            if (status != NV_OK)
                goto done;

            bDmaMappingRegistered = NV_TRUE;

            if (tgtAddressSpace == ADDR_SYSMEM)
            {
                // If a kernel mapping has been requested, create one
                if (bKernelMappingRequired)
                {
                    status = memdescMapOld(pDmaMappingInfo->pMemDesc,
                                           0,
                                           pDmaMappingInfo->pMemDesc->Size,
                                           NV_TRUE, NV_PROTECT_READ_WRITE,
                                           &pDmaMappingInfo->KernelVAddr[gpumgrGetSubDeviceInstanceFromGpu(gpumgrGetParentGPU(pGpu))],
                                           &pDmaMappingInfo->KernelPriv);
                    if (status != NV_OK)
                        goto done;
                }
            }
        }
    }

done:
    if (status != NV_OK)
    {
        if (pDmaMappingInfo != NULL)
        {
#if defined(NV_SUNOS)
            if (bMap40Experimental && bDmaMappingRegistered)
            {
                /* dmaAllocMap was entered with a published owner.  Preserve
                 * the descriptor and CLI node so the prelinked RS record can
                 * drive recovery instead of orphaning a possibly live PTE. */
                return status;
            }
#endif
            if ((pDmaMappingInfo->pMemDesc != NULL) && bKernelMappingRequired)
            {
                //
                // if Kernel cookie exists and mapping is in sysmem, free sysmem mapping
                // for ADDR_FBMEM function determines whether mapping was created itself
                //
                if ((pDmaMappingInfo->KernelPriv != NULL) &&
                    (memdescGetAddressSpace(pDmaMappingInfo->pMemDesc) == ADDR_SYSMEM))
                {
                        memdescUnmapOld(pDmaMappingInfo->pMemDesc, NV_TRUE,
                                        pDmaMappingInfo->KernelVAddr[gpumgrGetSubDeviceInstanceFromGpu(gpumgrGetParentGPU(pGpu))],
                                        pDmaMappingInfo->KernelPriv);
                        pDmaMappingInfo->KernelPriv = NULL;
                }
                else if (memdescGetAddressSpace(pDmaMappingInfo->pMemDesc) == ADDR_FBMEM)
                {
                    _virtmemFreeKernelMapping(pGpu, pDmaMappingInfo);
                }
            }

            if (pDmaMappingInfo->pMemDesc != NULL && bIsIndirectPeer)
            {
                memdescUnmapIommu(pDmaMappingInfo->pMemDesc, pGpu->busInfo.iovaspaceId);
            }

            dmaFreeBar1P2PMapping_HAL(pDma, pDmaMappingInfo);

            memdescDestroy(pDmaMappingInfo->pMemDesc);
            pDmaMappingInfo->pMemDesc = NULL;

            if (bDmaMappingRegistered)
            {
                NvU64 registeredKey = pDmaMappingInfo->DmaOffset;
#if defined(NV_SUNOS)
                if (pDmaMappingInfo->map40Experimental)
                    registeredKey = pDmaMappingInfo->checkedKey;
#endif
                NV_ASSERT_OK(intermapDelDmaMapping(pClient, pVirtualMemory,
                                                   registeredKey, gpuMask));
            }
            else
            {
                // Explicitly free the DMA mapping if mapping was not yet registered
                intermapFreeDmaMapping(pDmaMappingInfo);
            }
        }
    }

    return status;
}

/*!
 * @brief Unmap object from VirtualMemory object
 */
NV_STATUS
virtmemUnmapFrom_IMPL
(
    VirtualMemory *pVirtualMemory,
    RS_RES_UNMAP_FROM_PARAMS *pParams
)
{
    OBJGPU     *pGpu              = pParams->pGpu;
    Memory     *pMemory           = staticCast(pVirtualMemory, Memory);
    RsClient   *pClient           = RES_GET_CLIENT(pVirtualMemory);
    NvHandle    hClient           = pClient->hClient;
    NvHandle    hMemory           = pParams->hMemory;
    NvHandle    hVirtualMem       = RES_GET_HANDLE(pVirtualMemory);
    NvHandle    hBroadcastDevice  = pParams->hBroadcastDevice;
    NvU32       gpuMask           = pParams->gpuMask;
    NvU64       dmaOffset         = pParams->dmaOffset;
    OBJVASPACE *pVas              = NULL;
#if defined(NV_SUNOS)
    if (pParams->pGpu != NULL && IsTU102(pParams->pGpu))
    {
        CLI_DMA_MAPPING_INFO *checked = _virtmemMap40ByFinalOffset(
            pVirtualMemory, pParams->dmaOffset, pParams->gpuMask);
        if (checked == NULL)
            checked = intermapGetDmaMapping(pVirtualMemory,
                pParams->dmaOffset, pParams->gpuMask);
        if (checked != NULL && checked->map40Experimental)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE52 T10 map40-unmap-entry client=0x%x mapper=0x%x hmem=0x%x dma=0x%llx size=0x%llx request_flags=0x%x map_flags=0x%x map_flags2=0x%x pending=%u counted=%u desc=%u desc_size=0x%llx desc_parent=%u\n",
                pClient->hClient, RES_GET_HANDLE(pVirtualMemory), hMemory,
                dmaOffset, pParams->size, pParams->flags,
                checked->Flags, checked->Flags2,
                checked->map40PendingFinalize, checked->map40Counted,
                checked->pMemDesc != NULL,
                checked->pMemDesc != NULL ? checked->pMemDesc->Size : 0,
                checked->pMemDesc != NULL &&
                    checked->pMemDesc->_pParentDescriptor != NULL);
        if (checked == NULL ||
            (!checked->map40Experimental &&
             !checked->checkedGenericTeardown))
        {
            if (checked != NULL && checked->checkedHybrid)
                return _virtmemWatchdogHybridUnmapChecked(pVirtualMemory, pParams);
            if (checked != NULL && checked->checkedAddressSpace == ADDR_FBMEM)
                return _virtmemFbUnmapChecked(pVirtualMemory, pParams);
            if (checked != NULL && checked->checkedAddressSpace == ADDR_SYSMEM &&
                !staticCast(pVirtualMemory, Memory)->bRpcAlloc)
                return _virtmemLocalSysUnmapChecked(pVirtualMemory, pParams);
            return _virtmemUnmapChecked(pVirtualMemory, pParams);
        }
    }
#endif
    NV_STATUS   status            = NV_OK;
    NvBool      bIsIndirectPeer   = NV_FALSE;
    CLI_DMA_MAPPING_INFO *pDmaMappingInfoLeft = NULL;
    NvBool                bDmaMappingInfoLeftRegistered = NV_FALSE;
    CLI_DMA_MAPPING_INFO *pDmaMappingInfoRight = NULL;
    NvBool                bDmaMappingInfoRightRegistered = NV_FALSE;
    CLI_DMA_MAPPING_INFO *pDmaMappingInfoUnmap = NULL;
    NvBool                bMap40ExperimentalUnmap = NV_FALSE;
    NvBool                bMap40PreparedOnly = NV_FALSE;
    NvBool                bMap40DmaRetired = NV_FALSE;

    CLI_DMA_MAPPING_INFO *pDmaMappingInfo   = NULL;

    if (hMemory != NV01_NULL_OBJECT)
    {
        RsResourceRef  *pSrcMemoryRef;
        Memory         *pMemorySrc;

        if (clientGetResourceRef(pClient, hMemory, &pSrcMemoryRef) != NV_OK)
            return NV_ERR_OBJECT_NOT_FOUND;

        status = rmresCheckMemInterUnmap(dynamicCast(pSrcMemoryRef->pResource, RmResource), pParams->bSubdeviceHandleProvided);

        // Exit if failed or invalid class, otherwise continue on to next part
        if (status != NV_OK)
            return status;

        pMemorySrc = dynamicCast(pSrcMemoryRef->pResource, Memory);
        if (pMemorySrc != NULL)
        {
            if (gpumgrCheckIndirectPeer(pMemorySrc->pGpu, pGpu))
                bIsIndirectPeer = NV_TRUE;
        }
    }

    if (pParams->bSubdeviceHandleProvided && !pVirtualMemory->bAllowUnicastMapping)
    {
        NV_PRINTF(LEVEL_ERROR, "Unicast DMA mappings into virtual memory object not supported.\n");
        return NV_ERR_NOT_SUPPORTED;
    }

    status = vaspaceGetByHandleOrDeviceDefault(pClient, hBroadcastDevice, pVirtualMemory->hVASpace, &pVas);
    if (status != NV_OK)
        return status;

    // Get DMA mapping info.
#if defined(NV_SUNOS)
    pDmaMappingInfo = _virtmemMap40ByFinalOffset(
        pVirtualMemory, dmaOffset, gpuMask);
    if (pDmaMappingInfo == NULL)
#endif
        pDmaMappingInfo = intermapGetDmaMapping(
            pVirtualMemory, dmaOffset, gpuMask);
    NV_ASSERT_OR_RETURN(pDmaMappingInfo != NULL, NV_ERR_INVALID_OBJECT_HANDLE);
#if defined(NV_SUNOS)
    bMap40ExperimentalUnmap = pDmaMappingInfo->map40Experimental;
    bMap40PreparedOnly = bMap40ExperimentalUnmap &&
        pDmaMappingInfo->checkedPhase == VMM_PHASE_PREPARED;
    bMap40DmaRetired = bMap40ExperimentalUnmap &&
        pDmaMappingInfo->checkedPhase == VMM_PHASE_REMOTE_UNMAPPED;
#endif
    NvBool bPartialUnmap = !bMap40ExperimentalUnmap &&
        (dmaOffset != pDmaMappingInfo->DmaOffset ||
         pParams->size != pDmaMappingInfo->pMemDesc->Size);
#if defined(NV_SUNOS)
    /* Checked records are transaction owners, not fragment templates.  A
     * split would discard their exact key, descriptor and retirement state. */
    if (_virtmemRejectCheckedPartialUnmap(pDmaMappingInfo, bPartialUnmap))
        return NV_ERR_NOT_SUPPORTED;
#endif
    NV_ASSERT_OR_RETURN(!bPartialUnmap || (gpuMask & (gpuMask - 1)) == 0, NV_ERR_INVALID_ARGUMENT);
    NV_ASSERT_OR_RETURN(!bPartialUnmap || !bIsIndirectPeer, NV_ERR_INVALID_ARGUMENT);

    if (!bMap40PreparedOnly &&
        FLD_TEST_DRF(OS46, _FLAGS, _KERNEL_MAPPING, _ENABLE,
                     pDmaMappingInfo->Flags))
    {
        NV_ASSERT_OR_RETURN(!bPartialUnmap, NV_ERR_INVALID_ARGUMENT);

        //
        // if Kernel cookie exists and mapping is in sysmem, free sysmem mapping
        // for ADDR_FBMEM function determines whether mapping was created itself
        //
        if ((pDmaMappingInfo->KernelPriv != NULL) &&
            (memdescGetAddressSpace(pDmaMappingInfo->pMemDesc) == ADDR_SYSMEM))
        {
            memdescUnmapOld(pDmaMappingInfo->pMemDesc, NV_TRUE,
                            pDmaMappingInfo->KernelVAddr[gpumgrGetSubDeviceInstanceFromGpu(gpumgrGetParentGPU(pGpu))],
                            pDmaMappingInfo->KernelPriv);
            pDmaMappingInfo->KernelPriv = NULL;
        }
        else if (memdescGetAddressSpace(memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu)) == ADDR_FBMEM)
        {
            _virtmemFreeKernelMapping(pGpu, pDmaMappingInfo);
        }
    }

    // if this was peer mapped context dma, remove it from P2P object
    if (RMCFG_CLASS_NV50_P2P && pDmaMappingInfo->bP2P)
    {
        NV_ASSERT_OR_RETURN(!bPartialUnmap, NV_ERR_INVALID_ARGUMENT);
        dmaFreeBar1P2PMapping_HAL(GPU_GET_DMA(pGpu), pDmaMappingInfo);
    }

    if (!bMap40ExperimentalUnmap &&
        dmaOffset > pDmaMappingInfo->DmaOffset)
    {
        NV_ASSERT_OK_OR_GOTO(status,
            intermapCreateDmaMapping(pClient, pVirtualMemory, &pDmaMappingInfoLeft, pDmaMappingInfo->Flags, pDmaMappingInfo->Flags2),
            failed);

        pDmaMappingInfoLeft->DmaOffset          = pDmaMappingInfo->DmaOffset;
        pDmaMappingInfoLeft->bP2P               = pDmaMappingInfo->bP2P;
        pDmaMappingInfoLeft->addressTranslation = pDmaMappingInfo->addressTranslation;
        pDmaMappingInfoLeft->mapPageSize        = pDmaMappingInfo->mapPageSize;

        NV_ASSERT_OK_OR_GOTO(status,
            memdescCreateSubMem(&pDmaMappingInfoLeft->pMemDesc, pDmaMappingInfo->pMemDesc, pGpu,
                                pDmaMappingInfoLeft->DmaOffset - pDmaMappingInfo->DmaOffset,
                                dmaOffset - pDmaMappingInfoLeft->DmaOffset),
            failed);
    }

    if (!bMap40ExperimentalUnmap &&
        dmaOffset + pParams->size <
            pDmaMappingInfo->DmaOffset + pDmaMappingInfo->pMemDesc->Size)
    {
        NV_ASSERT_OK_OR_GOTO(status,
            intermapCreateDmaMapping(pClient, pVirtualMemory, &pDmaMappingInfoRight, pDmaMappingInfo->Flags, pDmaMappingInfo->Flags2),
            failed);

        pDmaMappingInfoRight->DmaOffset          = dmaOffset + pParams->size;
        pDmaMappingInfoRight->bP2P               = pDmaMappingInfo->bP2P;
        pDmaMappingInfoRight->addressTranslation = pDmaMappingInfo->addressTranslation;
        pDmaMappingInfoRight->mapPageSize        = pDmaMappingInfo->mapPageSize;

        NV_ASSERT_OK_OR_GOTO(status,
            memdescCreateSubMem(&pDmaMappingInfoRight->pMemDesc, pDmaMappingInfo->pMemDesc, pGpu,
                pDmaMappingInfoRight->DmaOffset - pDmaMappingInfo->DmaOffset,
                pDmaMappingInfo->DmaOffset + pDmaMappingInfo->pMemDesc->Size - pDmaMappingInfoRight->DmaOffset),
            failed);
    }

    pDmaMappingInfoUnmap = pDmaMappingInfo;
    if (pDmaMappingInfoLeft != NULL || pDmaMappingInfoRight != NULL)
    {
        NV_ASSERT_OK_OR_GOTO(status,
            intermapCreateDmaMapping(pClient, pVirtualMemory, &pDmaMappingInfoUnmap, pDmaMappingInfo->Flags, pDmaMappingInfo->Flags2),
            failed);

        pDmaMappingInfoUnmap->DmaOffset          = dmaOffset;
        pDmaMappingInfoUnmap->bP2P               = pDmaMappingInfo->bP2P;
        pDmaMappingInfoUnmap->addressTranslation = pDmaMappingInfo->addressTranslation;
        pDmaMappingInfoUnmap->mapPageSize        = pDmaMappingInfo->mapPageSize;
        pDmaMappingInfoUnmap->gpuMask            = pDmaMappingInfo->gpuMask;

        NV_ASSERT_OK_OR_GOTO(status,
            memdescCreateSubMem(&pDmaMappingInfoUnmap->pMemDesc, pDmaMappingInfo->pMemDesc, pGpu,
                                pDmaMappingInfoUnmap->DmaOffset - pDmaMappingInfo->DmaOffset,
                                pParams->size),
            failed);
    }

    if ((!pMemory->bRpcAlloc || gpuIsSplitVasManagementServerClientRmEnabled(pGpu)) &&
        !bMap40DmaRetired && !bMap40PreparedOnly)
    {
#if defined(NV_SUNOS)
        if (pDmaMappingInfo->map40Experimental)
        {
            pDmaMappingInfo->checkedPteTeardown = NV_TRUE;
            pDmaMappingInfo->checkedPhase = VMM_PHASE_UNMAP_SENT;
        }
#endif
        // free mapping in context dma
        status = dmaFreeMap(pGpu, GPU_GET_DMA(pGpu), pVas, pVirtualMemory,
                            pDmaMappingInfoUnmap, pParams->flags);
#if defined(NV_SUNOS)
        if (pDmaMappingInfo->map40Experimental)
            NV_PRINTF(LEVEL_ERROR,
                "RTX615_CACHE52 T11 map40-dmafree-return client=0x%x mapper=0x%x dma=0x%llx size=0x%llx status=0x%x desc=%u parent=%u\n",
                pClient->hClient, hVirtualMem, dmaOffset, pParams->size,
                status, pDmaMappingInfoUnmap->pMemDesc != NULL,
                pDmaMappingInfoUnmap->pMemDesc != NULL &&
                    pDmaMappingInfoUnmap->pMemDesc->_pParentDescriptor != NULL);
        if (status != NV_OK)
            goto failed;
        if (pDmaMappingInfo->map40Experimental)
        {
            pDmaMappingInfo->checkedDmaRetireRequired = NV_FALSE;
            pDmaMappingInfo->checkedPhase = VMM_PHASE_REMOTE_UNMAPPED;
        }
#endif

#if !defined(NV_SUNOS)
        if (status != NV_OK)
            goto failed;
#endif

        if ((memdescGetAddressSpace(memdescGetMemDescFromGpu(pDmaMappingInfo->pMemDesc, pGpu)) == ADDR_FBMEM) &&
             bIsIndirectPeer)
        {
            memdescUnmapIommu(pDmaMappingInfo->pMemDesc, pGpu->busInfo.iovaspaceId);
        }
    }

#if defined(NV_SUNOS)
    if (pDmaMappingInfo->map40Experimental)
    {
        MEMORY_DESCRIPTOR *pMap40MemDesc;
        NvBool bMap40Counted;

        /* intermapDelDmaMapping() is fallible and frees the CLI record.
         * Keep the descriptor attached until deletion succeeds so a retry
         * after REMOTE_UNMAPPED never dereferences a cleared descriptor. */
        status = _virtmemMap40DetachOwned(pClient, pVirtualMemory,
                                          pDmaMappingInfo, gpuMask,
                                          &pMap40MemDesc, &bMap40Counted);
        if (status != NV_OK)
            return status;
        NV_PRINTF(LEVEL_ERROR,
            "RTX615_CACHE52 T12 map40-desc-release client=0x%x mapper=0x%x dma=0x%llx desc_ref=%u desc_child=%u parent_ref=%u parent_child=%u\n",
            pClient->hClient, hVirtualMem, dmaOffset,
            pMap40MemDesc->RefCount, pMap40MemDesc->childDescriptorCnt,
            pMap40MemDesc->_pParentDescriptor != NULL ?
                pMap40MemDesc->_pParentDescriptor->RefCount : 0,
            pMap40MemDesc->_pParentDescriptor != NULL ?
                pMap40MemDesc->_pParentDescriptor->childDescriptorCnt : 0);
        memdescFree(pMap40MemDesc);
        memdescDestroy(pMap40MemDesc);
        if (bMap40Counted)
            portAtomicDecrementU32(&vmmCheckedMappings);
    }
    else
#endif
    {
        // Ordinary mappings retain the historical release order.
        memdescFree(pDmaMappingInfo->pMemDesc);
        memdescDestroy(pDmaMappingInfo->pMemDesc);
        pDmaMappingInfo->pMemDesc = NULL;
        intermapDelDmaMapping(pClient, pVirtualMemory,
                              pDmaMappingInfo->DmaOffset, gpuMask);
    }

    if (pDmaMappingInfoLeft != NULL)
    {
        NV_ASSERT_OK_OR_GOTO(status,
            intermapRegisterDmaMapping(pClient, pVirtualMemory, pDmaMappingInfoLeft,
                                       pDmaMappingInfoLeft->DmaOffset, gpuMask),
            failed);
        bDmaMappingInfoLeftRegistered = NV_TRUE;
    }

    if (pDmaMappingInfoRight != NULL)
    {
        NV_ASSERT_OK_OR_GOTO(status,
            intermapRegisterDmaMapping(pClient, pVirtualMemory, pDmaMappingInfoRight,
                                       pDmaMappingInfoRight->DmaOffset, gpuMask),
            failed);
        bDmaMappingInfoRightRegistered = NV_TRUE;
    }

failed:
    if (pDmaMappingInfoUnmap != NULL && pDmaMappingInfoUnmap != pDmaMappingInfo)
    {
        memdescFree(pDmaMappingInfoUnmap->pMemDesc);
        memdescDestroy(pDmaMappingInfoUnmap->pMemDesc);
        intermapFreeDmaMapping(pDmaMappingInfoUnmap);
    }

    if (status != NV_OK)
    {
        if (pDmaMappingInfoLeft != NULL)
        {
            memdescFree(pDmaMappingInfoLeft->pMemDesc);
            memdescDestroy(pDmaMappingInfoLeft->pMemDesc);
            if (bDmaMappingInfoLeftRegistered)
                intermapDelDmaMapping(pClient, pVirtualMemory, pDmaMappingInfoLeft->DmaOffset, gpuMask);
            else
                intermapFreeDmaMapping(pDmaMappingInfoLeft);
        }

        if (pDmaMappingInfoRight != NULL)
        {
            memdescFree(pDmaMappingInfoRight->pMemDesc);
            memdescDestroy(pDmaMappingInfoRight->pMemDesc);
            if (bDmaMappingInfoRightRegistered)
                intermapDelDmaMapping(pClient, pVirtualMemory, pDmaMappingInfoRight->DmaOffset, gpuMask);
            else
                intermapFreeDmaMapping(pDmaMappingInfoRight);
        }

    }
    //
    // vGPU:
    //
    // Since vGPU does all real hardware management in the
    // host, if we are in guest OS (where IS_VIRTUAL(pGpu) is true),
    // do an RPC to the host to do the hardware update.
    //
    // vGPU doesn't understand subdevice handles.  But clients map memory
    // with subdevice handles and we don't want that to fail on vGPU.
    // Currently, we just pass down the broadcast device handle to the host
    // (which should be equivalent if SLI is disabled).  This will need to
    // be revisited if vGPU ever supports SLI.
    //
    NV_ASSERT((!IS_VIRTUAL(pGpu) && !IS_GSP_CLIENT(pGpu)) || !IsSLIEnabled(pGpu));

    if (!bMap40PreparedOnly && pMemory->bRpcAlloc &&
        (NV01_NULL_OBJECT != hMemory) &&
        (resGetRefCount(staticCast(pVirtualMemory, RsResource)) || (hVirtualMem == hMemory)))
    {
        //
        // resGetRefCount(pMemCtx->pResource) is zero when we are here from call of
        // RmFree -> clientFreeResourceTree_IMPL -> clientFreeResource_IMPL -> __nvoc_objDelete
        //
        // memDestruct_IMPL-> CliDelDeviceMemory(i.e. hVirtualMem == hMemory) -> RmUnmapMemoryDma are valid calls since we
        // call RPC_FREE later in memDestruct_IMPL.
        //
        // ifbDestruct_IMPL-> RmUnmapMemoryDma should not RPC_UNMAP_MEMORY_DMA since RPC_FREE is invoked in call stack earlier.
        //
        NVOS47_PARAMETERS params = {0};

        params.hClient = hClient;
        params.hDevice = hBroadcastDevice;
        params.hDma = hVirtualMem;
        params.hMemory = hMemory;
        params.size = 0;
        params.dmaOffset = dmaOffset;

        NV_RM_RPC_UNMAP_MEMORY_DMA(pGpu, &params, status);
    }

    return status;
}

/*!
 * @brief return address and size of a VirtualMemory object
 */
void virtmemGetAddressAndSize_IMPL
(
    VirtualMemory *pVirtualMemory,
    NvU64 *pVAddr,
    NvU64 *pSize
)
{
    MEMORY_DESCRIPTOR *pMemDesc = staticCast(pVirtualMemory, Memory)->pMemDesc;

    *pVAddr = memdescGetPhysAddr(pMemDesc, AT_GPU_VA, 0);
    *pSize  = memdescGetSize(pMemDesc);
}
