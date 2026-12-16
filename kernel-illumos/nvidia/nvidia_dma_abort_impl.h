/*
 * SPDX-FileCopyrightText: Copyright 2026 Edgecast Cloud LLC
 * SPDX-License-Identifier: MIT
 *
 * Private DMA abort cleanup shared with the host-side failure-path test.
 * The including file provides nv_dma_map_t and the DDI/NVIDIA primitives.
 */
static NV_STATUS
nv_dma_map_abort_cleanup(void *data)
{
    nv_dma_map_t *map = data;
    NV_STATUS status;

    if (map->handle != NULL) {
        if (ddi_dma_unbind_handle(map->handle) != DDI_SUCCESS)
            return NV_ERR_OPERATING_SYSTEM;
        ddi_dma_free_handle(&map->handle);
        map->handle = NULL;
    }
    if (map->alloc != NULL) {
        /* The public RM owner still holds a reference, or this abort entry
         * owns the final reference after another checked release deferred. */
        if (map->alloc->refcnt > 1) {
            nv_alloc_rele(map->alloc);
            map->alloc = NULL;
        } else {
            status = nv_alloc_rele_checked(&map->alloc);
            if (status != NV_OK)
                return status;
        }
    }
    if (map->own_kva)
        nv_kunmap_phys(map->kva, map->page_count);
    kmem_free(map, sizeof(*map));
    return NV_OK;
}
