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
 * DMA mappings of system memory, MMIO and peer BARs.
 */

#include "nv-illumos.h"
#include "nv-reg.h"
#include "nvidia_mem.h"

#include <sys/vmem.h>
#include <sys/vmsystm.h>
#include <sys/gfx_private.h>
#include <sys/ddi_impldefs.h>
#include <sys/pci_impl.h>
#include <vm/hat.h>
#include <vm/as.h>
#include <vm/seg.h>
#include <vm/seg_kmem.h>
#include <vm/page.h>

/*
 * DMA mapping.  Without an IOMMU translating for the GPU, bus addresses are
 * CPU physical addresses and RM uses the page table directly.  Otherwise the
 * pages are bound through a kernel mapping, which gives the rootnex the page
 * frames it needs to set up the IOMMU.
 */
typedef struct nv_dma_map_s {
    nv_pending_cleanup_t pending;
    nv_illumos_alloc_t *alloc;
    ddi_dma_handle_t    handle;
    caddr_t             kva;
    NvU64               page_count;
    NvBool              own_kva;
} nv_dma_map_t;

/* Owned cleanup for unpublished aborts only. No GPU drain is inferred here.
 * Entries are allocated BEFORE binding and never exposed to RM on failure. */
static kmutex_t nv_pending_lock;
static list_t nv_pending_list;
static NvBool nv_pending_draining;
void nv_pending_init(void)
{
    mutex_init(&nv_pending_lock, NULL, MUTEX_DRIVER, NULL);
    list_create(&nv_pending_list, sizeof(nv_pending_cleanup_t),
        offsetof(nv_pending_cleanup_t, link));
}
void nv_pending_add(nv_pending_cleanup_t *p, dev_info_t *dip,
    NV_STATUS (*cleanup)(void *), void *data)
{
    p->dip = dip; p->cleanup = cleanup; p->data = data;
    ndi_hold_devi(dip);
    mutex_enter(&nv_pending_lock);
    ASSERT(!p->queued); p->queued = NV_TRUE;
    list_insert_tail(&nv_pending_list, p);
    mutex_exit(&nv_pending_lock);
}
NvBool nv_pending_exists(dev_info_t *dip)
{
    nv_pending_cleanup_t *p; NvBool found;
    mutex_enter(&nv_pending_lock);
    found = nv_pending_draining;
    for (p = list_head(&nv_pending_list); p != NULL && !found;
        p = list_next(&nv_pending_list, p))
        if (dip == NULL || dip == p->dip) found = NV_TRUE;
    mutex_exit(&nv_pending_lock);
    return found;
}
NV_STATUS nv_pending_retry(dev_info_t *dip)
{
    nv_pending_cleanup_t *p, *next;
    NvU32 remaining = 0;
    NV_STATUS result = NV_OK;
    mutex_enter(&nv_pending_lock);
    if (nv_pending_draining) {
        mutex_exit(&nv_pending_lock); return NV_ERR_STATE_IN_USE;
    }
    nv_pending_draining = NV_TRUE;
    for (p = list_head(&nv_pending_list); p != NULL;
        p = list_next(&nv_pending_list, p))
        if (dip == NULL || dip == p->dip) remaining++;
    while (remaining-- != 0)
    {
        dev_info_t *owner_dip;
        NV_STATUS status;
        for (p = list_head(&nv_pending_list); p != NULL;
            p = list_next(&nv_pending_list, p))
            if (dip == NULL || dip == p->dip) break;
        ASSERT(p != NULL);
        next = list_next(&nv_pending_list, p); (void)next;
        list_remove(&nv_pending_list, p);
        owner_dip = p->dip;
        mutex_exit(&nv_pending_lock);
        status = p->cleanup(p->data);
        /* On success cleanup freed p; only the saved dip may be accessed. */
        if (status == NV_OK) ndi_rele_devi(owner_dip);
        mutex_enter(&nv_pending_lock);
        if (status != NV_OK) {
            list_insert_tail(&nv_pending_list, p); result = status;
        }
    }
    nv_pending_draining = NV_FALSE;
    mutex_exit(&nv_pending_lock);
    return result;
}
void nv_pending_fini(void)
{
    ASSERT(!nv_pending_exists(NULL));
    list_destroy(&nv_pending_list);
    mutex_destroy(&nv_pending_lock);
}

/*
 * Detect DMA remapping by binding a page and comparing the cookie with the
 * page's physical address.
 */
typedef struct nv_dma_probe {
    nv_pending_cleanup_t pending;
    ddi_dma_handle_t handle;
    ddi_acc_handle_t acc;
    caddr_t kva;
    NvBool bound;
} nv_dma_probe_t;
static NV_STATUS nv_dma_probe_cleanup(void *data)
{
    nv_dma_probe_t *p = data;
    if (p->bound) {
        if (ddi_dma_unbind_handle(p->handle) != DDI_SUCCESS)
            return NV_ERR_OPERATING_SYSTEM;
        p->bound = NV_FALSE;
    }
    if (p->acc != NULL) ddi_dma_mem_free(&p->acc);
    if (p->handle != NULL) ddi_dma_free_handle(&p->handle);
    kmem_free(p, sizeof(*p)); return NV_OK;
}
NV_STATUS nv_dma_detect_remap(dev_info_t *dip, NvBool *result)
{
    nv_dma_probe_t *p;
    ddi_dma_attr_t attr;
    ddi_dma_cookie_t cookie;
    uint_t count;
    size_t length;
    NV_STATUS status = NV_ERR_OPERATING_SYSTEM;
    NvBool remap;
    int rc;
    if (result == NULL) return NV_ERR_INVALID_ARGUMENT;
    if (nv_pending_retry(dip) != NV_OK) return NV_ERR_OPERATING_SYSTEM;
    p = kmem_zalloc(sizeof(*p), KM_NOSLEEP);
    if (p == NULL) return NV_ERR_NO_MEMORY;
    nv_dma_attr_init(&attr, UINT64_MAX, MMU_PAGESIZE, 1);
    if (ddi_dma_alloc_handle(dip, &attr, DDI_DMA_SLEEP, NULL, &p->handle) != DDI_SUCCESS) goto done;
    if (ddi_dma_mem_alloc(p->handle, MMU_PAGESIZE, &nv_sysmem_acc_attr,
        DDI_DMA_CONSISTENT, DDI_DMA_SLEEP, NULL, &p->kva, &length, &p->acc) != DDI_SUCCESS) goto done;
    rc = ddi_dma_addr_bind_handle(p->handle, NULL, p->kva, MMU_PAGESIZE,
        DDI_DMA_RDWR | DDI_DMA_CONSISTENT, DDI_DMA_SLEEP, NULL, &cookie, &count);
    p->bound = rc == DDI_DMA_MAPPED || rc == DDI_DMA_PARTIAL_MAP;
    if (rc == DDI_DMA_MAPPED && count == 1 && length >= MMU_PAGESIZE &&
        cookie.dmac_size == MMU_PAGESIZE && cookie.dmac_laddress <= UINT64_MAX - (MMU_PAGESIZE-1)) {
        remap = cookie.dmac_laddress != nv_kva_to_phys(p->kva);
        status = NV_OK;
    }
done:
    if (nv_dma_probe_cleanup(p) != NV_OK) {
        nv_pending_add(&p->pending, dip, nv_dma_probe_cleanup, p);
        return NV_ERR_OPERATING_SYSTEM;
    }
    if (status == NV_OK) *result = remap;
    return status;
}



static NV_STATUS
nv_dma_bind(nv_dma_device_t *dma_dev, caddr_t kva, NvU64 page_count,
    NvBool contig, NvBool read_only, NvU64 *va_array, ddi_dma_handle_t *hp)
{
    ddi_dma_attr_t attr;
    ddi_dma_cookie_t cookie;
    uint_t ccount, c;
    NvU64 page = 0, *staged;
    int bound_status;
    uint_t dir = read_only ? DDI_DMA_WRITE : DDI_DMA_RDWR;
    if (page_count == 0 || page_count > SIZE_MAX / MMU_PAGESIZE ||
        page_count > SIZE_MAX / sizeof(NvU64)) return NV_ERR_INVALID_ARGUMENT;
    staged = kmem_zalloc(page_count * sizeof(NvU64), KM_NOSLEEP);
    if (staged == NULL) return NV_ERR_NO_MEMORY;
    nv_dma_attr_init(&attr, dma_dev->addressable_range.limit, MMU_PAGESIZE,
        contig ? 1 : (int)MIN(page_count, (NvU64)INT32_MAX));
    if (ddi_dma_alloc_handle(dma_dev->dip, &attr, DDI_DMA_SLEEP, NULL, hp) !=
        DDI_SUCCESS) { kmem_free(staged, page_count * sizeof(NvU64)); return NV_ERR_NO_MEMORY; }
    bound_status = ddi_dma_addr_bind_handle(*hp, NULL, kva,
        (size_t)mmu_ptob(page_count), dir | DDI_DMA_CONSISTENT,
        DDI_DMA_SLEEP, NULL, &cookie, &ccount);
    if (bound_status != DDI_DMA_MAPPED && bound_status != DDI_DMA_PARTIAL_MAP)
    {
        /* DDI bind errors establish no mapping; PARTIAL_MAP is bound. */
        ddi_dma_free_handle(hp); *hp = NULL;
        kmem_free(staged, page_count * sizeof(NvU64));
        return NV_ERR_OPERATING_SYSTEM;
    }
    if (bound_status != DDI_DMA_MAPPED || ccount == 0 ||
        ccount > page_count || (contig && ccount != 1)) goto reject;
    for (c = 0; c < ccount; c++)
    {
        NvU64 off;
        if (cookie.dmac_size == 0 || cookie.dmac_size % MMU_PAGESIZE != 0 ||
            cookie.dmac_laddress % MMU_PAGESIZE != 0 ||
            cookie.dmac_laddress > UINT64_MAX - (cookie.dmac_size - 1) ||
            cookie.dmac_laddress + cookie.dmac_size - 1 > dma_dev->addressable_range.limit ||
            cookie.dmac_size / MMU_PAGESIZE > page_count - page) goto reject;
        for (off = 0; off < cookie.dmac_size; off += MMU_PAGESIZE)
            staged[page++] = cookie.dmac_laddress + off;
        if (c + 1 < ccount) ddi_dma_nextcookie(*hp, &cookie);
    }
    if (page != page_count) goto reject;
    bcopy(staged, va_array, (contig ? 1 : page_count) * sizeof(NvU64));
    kmem_free(staged, page_count * sizeof(NvU64));
    return NV_OK;
reject:
    kmem_free(staged, page_count * sizeof(NvU64));
    if (ddi_dma_unbind_handle(*hp) == DDI_SUCCESS) {
        ddi_dma_free_handle(hp); *hp = NULL;
    }
    /* Non-NULL hp retains a binding; caller must retain its backing owner. */
    return NV_ERR_OPERATING_SYSTEM;
}



static NV_STATUS nv_dma_map_abort_cleanup(void *data)
{
    nv_dma_map_t *map = data;
    NV_STATUS status;
    if (map->handle != NULL) {
        if (ddi_dma_unbind_handle(map->handle) != DDI_SUCCESS)
            return NV_ERR_OPERATING_SYSTEM;
        ddi_dma_free_handle(&map->handle); map->handle = NULL;
    }
    if (map->alloc != NULL) {
        /* The public RM owner still holds a reference, or this abort entry
         * owns the final reference after another checked release deferred. */
        if (map->alloc->refcnt > 1) { nv_alloc_rele(map->alloc); map->alloc = NULL; }
        else {
            status = nv_alloc_rele_checked(&map->alloc);
            if (status != NV_OK) return status;
        }
    }
    if (map->own_kva) nv_kunmap_phys(map->kva, map->page_count);
    kmem_free(map, sizeof(*map)); return NV_OK;
}

/* SPDX-License-Identifier: MIT */
/* TU102 boot buffers only. Source callers prove either no GPU publication
 * or the selected terminal reset/FWSEC/Booter completion chain. This is
 * an ownership transfer, never a claim that refcounts drained GPU use. */
volatile uint64_t nv_boot_owner_handoffs;
volatile uint64_t nv_boot_owner_retries;
volatile uint64_t nv_boot_owner_completions;
static NV_STATUS
nv_boot_owner_cleanup(void *data)
{
    nv_illumos_alloc_t *at = data;
    NV_STATUS status;
    atomic_inc_64(&nv_boot_owner_retries);
    if (at->retired_boot_map != NULL) {
        status = nv_dma_unmap_alloc(NULL, at->num_pages, NULL,
            &at->retired_boot_map);
        if (status != NV_OK) return status;
    }
    /* A never-published bad-bind abort may still hold the second ref. The
     * existing pending map callback drops it only after checked unbind. */
    status = nv_alloc_rele_checked(&at);
    if (status == NV_OK) atomic_inc_64(&nv_boot_owner_completions);
    return status;
}
NV_STATUS NV_API_CALL
nv_handoff_retired_boot_pages(void **owner, void **map_owner)
{
    nv_illumos_alloc_t *at;
    nv_dma_map_t *map;
    uint64_t refs;
    if (owner == NULL || *owner == NULL || map_owner == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    at = *owner; map = *map_owner;
    refs = atomic_add_64_nv(&at->refcnt, 0);
    if (at->dip == NULL || at->pending.queued ||
        at->retired_boot_map != NULL || at->flags.user ||
        at->flags.physical || at->flags.peer_io ||
        (refs != 1 && refs != 2))
        return NV_ERR_NOT_SUPPORTED;
    if (map != NULL && (map->alloc != at || map->pending.queued ||
        map->page_count != at->num_pages || refs != 2))
        return NV_ERR_NOT_SUPPORTED;
    at->flags.release_pending = NV_TRUE;
    at->retired_boot_map = map;
    /* Consume both caller tokens before publication. No RM/GPU object,
     * descriptor, IOVA array or dma_dev is needed by this OS callback. */
    *owner = NULL; *map_owner = NULL;
    atomic_inc_64(&nv_boot_owner_handoffs);
    nv_pending_add(&at->pending, at->dip, nv_boot_owner_cleanup, at);
    return NV_OK; /* transfer acknowledgement, not a successful free */
}

NV_STATUS NV_API_CALL nv_dma_map_alloc(
    nv_dma_device_t *dma_dev, NvU64 page_count, NvU64 *va_array,
    NvBool contig, NvBool read_only, void **priv)
{
    nv_illumos_alloc_t *at;
    nv_dma_map_t *map;
    NV_STATUS status;
    if (dma_dev == NULL || dma_dev->nvis == NULL || priv == NULL ||
        va_array == NULL || (at = *priv) == NULL || page_count == 0 ||
        at->num_pages != page_count || at->flags.release_pending || at->flags.user || at->flags.physical ||
        at->flags.peer_io) return NV_ERR_NOT_SUPPORTED;
    if (nv_pending_retry(dma_dev->dip) != NV_OK) return NV_ERR_OPERATING_SYSTEM;
    map = kmem_zalloc(sizeof(*map), KM_SLEEP);
    map->page_count = page_count;
    map->alloc = at; nv_alloc_hold(at);
    /* Bind every allocation: one probe cannot prove all later DMA addresses. */
    map->kva = nv_alloc_kva(at);
    if (map->kva == NULL) { (void)nv_dma_map_abort_cleanup(map); return NV_ERR_NO_MEMORY; }
    status = nv_dma_bind(dma_dev, map->kva, page_count, contig,
        read_only, va_array, &map->handle);
    if (status != NV_OK) {
        if (nv_dma_map_abort_cleanup(map) != NV_OK)
            nv_pending_add(&map->pending, dma_dev->dip, nv_dma_map_abort_cleanup, map);
        return status;
    }
    *priv = map;
    return NV_OK;
}



#include "nvidia_dma_unmap_impl.h"

/*
 * MMIO mappings for peer-to-peer.  With remapping enabled the range is bound
 * through an uncached kernel mapping of the BAR pages; the binding is kept in
 * a small list so the unmap can release it.
 */
typedef struct nv_mmio_map_s {
    nv_pending_cleanup_t pending;
    list_node_t         link;
    nv_dma_device_t    *dma_dev;
    NvU64               dma_addr;
    NvU64               page_count;
    caddr_t             kva;
    ddi_dma_handle_t    handle;
} nv_mmio_map_t;

static list_t   nv_mmio_maps;
static kmutex_t nv_mmio_maps_lock;

void
nv_dma_init(void)
{
    mutex_init(&nv_mmio_maps_lock, NULL, MUTEX_DRIVER, NULL);
    list_create(&nv_mmio_maps, sizeof (nv_mmio_map_t),
        offsetof(nv_mmio_map_t, link));
}

void
nv_dma_fini(void)
{
    list_destroy(&nv_mmio_maps);
    mutex_destroy(&nv_mmio_maps_lock);
}

static NV_STATUS nv_mmio_abort_cleanup(void *data)
{
    nv_mmio_map_t *m = data;
    if (m->handle != NULL) {
        if (ddi_dma_unbind_handle(m->handle) != DDI_SUCCESS)
            return NV_ERR_OPERATING_SYSTEM;
        ddi_dma_free_handle(&m->handle); m->handle = NULL;
    }
    nv_kunmap_phys(m->kva, m->page_count);
    kmem_free(m, sizeof(*m)); return NV_OK;
}
NV_STATUS NV_API_CALL nv_dma_map_mmio(
    nv_dma_device_t *dma_dev,
    NvU64            page_count,
    NvU64           *va
)
{
    nv_mmio_map_t *m;
    NV_STATUS status;

    if (dma_dev == NULL || dma_dev->nvis == NULL || va == NULL)
        return NV_ERR_INVALID_ARGUMENT;

    if (!dma_dev->nvis->dma_remap || !nv_dma_remap_peer_mmio)
    {
        *va = *va + dma_dev->addressable_range.start;
        return NV_OK;
    }

    m = kmem_zalloc(sizeof (*m), KM_SLEEP);
    m->dma_dev = dma_dev;
    m->page_count = page_count;
    m->kva = nv_kmap_phys(va, page_count, NV_TRUE, NV_MEMORY_UNCACHED);
    if (m->kva == NULL)
    {
        kmem_free(m, sizeof (*m));
        return NV_ERR_NO_MEMORY;
    }

    status = nv_dma_bind(dma_dev, m->kva, page_count, NV_TRUE, NV_FALSE, va,
        &m->handle);
    if (status != NV_OK)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, NV_STATE_PTR(dma_dev->nvis),
            "Failed to DMA map MMIO range\n");
        if (nv_mmio_abort_cleanup(m) != NV_OK)
            nv_pending_add(&m->pending, dma_dev->dip, nv_mmio_abort_cleanup, m);
        return NV_ERR_OPERATING_SYSTEM;
    }

    m->dma_addr = *va;

    mutex_enter(&nv_mmio_maps_lock);
    list_insert_tail(&nv_mmio_maps, m);
    mutex_exit(&nv_mmio_maps_lock);

    return NV_OK;
}

void NV_API_CALL nv_dma_unmap_mmio(
    nv_dma_device_t *dma_dev,
    NvU64            page_count,
    NvU64            va
)
{
    nv_mmio_map_t *m;

    if (dma_dev == NULL || dma_dev->nvis == NULL ||
        !dma_dev->nvis->dma_remap || !nv_dma_remap_peer_mmio)
        return;

    mutex_enter(&nv_mmio_maps_lock);
    for (m = list_head(&nv_mmio_maps); m != NULL;
         m = list_next(&nv_mmio_maps, m))
    {
        if (m->dma_dev == dma_dev && m->dma_addr == va &&
            m->page_count == page_count)
        {
            list_remove(&nv_mmio_maps, m);
            break;
        }
    }
    mutex_exit(&nv_mmio_maps_lock);

    if (m == NULL)
        return;

    (void) ddi_dma_unbind_handle(m->handle);
    ddi_dma_free_handle(&m->handle);
    nv_kunmap_phys(m->kva, m->page_count);
    kmem_free(m, sizeof (*m));
}

NV_STATUS NV_API_CALL nv_dma_map_peer(
    nv_dma_device_t *dma_dev,
    nv_dma_device_t *peer_dma_dev,
    NvU8             bar_index,
    NvU64            page_count,
    NvU64           *va
)
{
    nv_state_t *peer;
    nv_aperture_t *bar;

    if (peer_dma_dev == NULL || peer_dma_dev->nvis == NULL ||
        bar_index >= NV_GPU_NUM_BARS)
        return NV_ERR_INVALID_REQUEST;

    peer = NV_STATE_PTR(peer_dma_dev->nvis);
    bar = &peer->bars[bar_index];

    if (bar->cpu_address == 0 || *va < bar->cpu_address ||
        *va + mmu_ptob(page_count) > bar->cpu_address + bar->size)
    {
        NV_DEV_PRINTF(NV_DBG_ERRORS, peer,
            "Mapping requested (start = 0x%llx, page_count = 0x%llx)"
            " outside of BAR %u\n", *va, page_count, bar_index);
        return NV_ERR_INVALID_REQUEST;
    }

    /* x86 PCI bus addresses equal CPU physical addresses. */
    return nv_dma_map_mmio(dma_dev, page_count, va);
}

void NV_API_CALL nv_dma_unmap_peer(
    nv_dma_device_t *dma_dev,
    NvU64            page_count,
    NvU64            va
)
{
    nv_dma_unmap_mmio(dma_dev, page_count, va);
}

/* x86 DMA is cache coherent. */
void NV_API_CALL nv_dma_cache_invalidate(nv_dma_device_t *dma_dev, void *priv)
{
}

/* There is no device pagemap (ZONE_DEVICE) equivalent on illumos. */
void* NV_API_CALL nv_dma_get_dev_pagemap(NvU64 pfn)
{
    return NULL;
}

void NV_API_CALL nv_dma_put_dev_pagemap(void *pgmap)
{
}

/* The sysmem window is only used on cache-coherent NVLink-C2C platforms. */
NV_STATUS NV_API_CALL nv_dma_init_sysmem_window_for_fabric_access(
    nv_state_t *nv, NvU64 base, NvU64 *start, NvU64 *limit, NvBool *remap)
{
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_destroy_sysmem_window_for_fabric_access(
    nv_state_t *nv, NvU64 start, NvU64 limit)
{
}

/* dma-buf does not exist on illumos. */
NV_STATUS NV_API_CALL nv_dma_import_sgt(nv_dma_device_t *dma_dev,
    struct sg_table *sgt, struct drm_gem_object *gem)
{
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_release_sgt(struct sg_table *sgt,
    struct drm_gem_object *gem)
{
}

NV_STATUS NV_API_CALL nv_dma_import_dma_buf(nv_dma_device_t *dma_dev,
    struct dma_buf *dma_buf, NvBool is_ro_device_map, NvU32 *size,
    struct sg_table **sgt, nv_dma_buf_t **import_priv)
{
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_dma_import_from_fd(nv_dma_device_t *dma_dev,
    NvS32 fd, NvBool is_ro_device_map, NvU32 *size, struct sg_table **sgt,
    nv_dma_buf_t **import_priv)
{
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_release_dma_buf(nv_dma_buf_t *import_priv)
{
}

/*
 * GPUDirect RDMA peers are allowed unless the chipset is known to break
 * peer-to-peer, in which case both devices must share a PCIe switch.
 */
NvBool NV_API_CALL nv_grdma_pci_topology_supported(nv_state_t *nv,
    nv_dma_device_t *dma_peer)
{
    dev_info_t *a, *b;

    if (nv->coherent || (nv->flags & NV_FLAG_PASSTHRU) != 0)
        return NV_TRUE;

    if ((nv->flags & NV_FLAG_PCI_P2P_UNSUPPORTED_CHIPSET) == 0)
        return NV_TRUE;

    if (dma_peer == NULL || dma_peer->dip == NULL)
        return NV_FALSE;

    /* A common ancestor below the root complex is a switch port. */
    for (a = ddi_get_parent(NV_GET_NVIS(nv)->dip); a != NULL;
         a = ddi_get_parent(a))
    {
        for (b = ddi_get_parent(dma_peer->dip); b != NULL;
             b = ddi_get_parent(b))
        {
            if (a == b)
            {
                return ddi_prop_exists(DDI_DEV_T_ANY, a, DDI_PROP_DONTPASS,
                    "vendor-id") ? NV_TRUE : NV_FALSE;
            }
        }
    }

    return NV_FALSE;
}

void NV_API_CALL nv_set_dma_address_size(nv_state_t *nv, NvU32 phys_addr_bits)
{
    nv_illumos_state_t *nvis = NV_GET_NVIS(nv);
    NvU64 mask = (phys_addr_bits >= 64) ? UINT64_MAX :
        ((1ULL << phys_addr_bits) - 1);

    nvis->dma_dev.addressable_range.limit = mask;
    nvis->niso_dma_dev.addressable_range.limit = mask;
    nv->dma_mask = mask;
}

NvBool NV_API_CALL nv_requires_dma_remap(nv_state_t *nv)
{
    return NV_GET_NVIS(nv)->dma_remap;
}

/* x86 keeps CPU caches coherent with device accesses. */
void NV_API_CALL nv_flush_coherent_cpu_cache_range(nv_state_t *nv,
    NvU64 cpu_virtual, NvU64 size)
{
}

/* Device memory as system memory exists only on coherent (C2C) platforms. */
NV_STATUS NV_API_CALL nv_get_device_memory_config(nv_state_t *nv,
    NvU64 *compr_addr_sys_phys, NvU64 *addr_guest_phys, NvU64 *rsvd_phys,
    NvU64 *size, NvU32 *addr_width, NvS32 *node_id)
{
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_get_egm_info(nv_state_t *nv, NvU64 *phys_addr,
    NvU64 *size, NvS32 *egm_node_id)
{
    return NV_ERR_NOT_SUPPORTED;
}
