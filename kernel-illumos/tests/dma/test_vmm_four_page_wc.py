#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Edgecast Cloud LLC.
# SPDX-License-Identifier: MIT
"""Exercise the exact WC46 four-page write-combined RM map shape."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "src/nvidia/src/kernel/mem_mgr/virtual_mem.c"
ALLOCATOR_SOURCE = ROOT / (
    "src/nvidia/src/kernel/gpu/mem_mgr/arch/maxwell/"
    "virt_mem_allocator_gm107.c")
GVASPACE_SOURCE = ROOT / "src/nvidia/src/kernel/mem_mgr/gpu_vaspace.c"
MAPPING_SOURCE = ROOT / "src/nvidia/src/kernel/rmapi/mapping_list.c"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise ValueError(f"unterminated function: {signature}")


class FourPageWriteCombinedShape(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text()
        cls.allocator_source = ALLOCATOR_SOURCE.read_text()
        cls.gvaspace_source = GVASPACE_SOURCE.read_text()
        cls.mapping_source = MAPPING_SOURCE.read_text()

    def test_tracking_node_precedes_gpu_publication(self):
        create = function_body(
            self.mapping_source, "intermapCreateDmaMapping\n(")
        register = function_body(
            self.mapping_source, "intermapRegisterDmaMapping\n(")
        release = function_body(
            self.mapping_source, "intermapFreeDmaMapping\n(")

        self.assertIn(
            "pDmaMapping->pRegistrationNode = "
            "portMemAllocNonPaged(sizeof(NODE))", create)
        self.assertNotIn("portMemAllocNonPaged", register)
        self.assertIn("pNode = pDmaMapping->pRegistrationNode", register)
        self.assertIn("pDmaMapping->pRegistrationNode = NULL", register)
        self.assertIn(
            "portMemFree(pDmaMapping->pRegistrationNode)", release)

    def test_partial_map_failure_retains_checked_owner(self):
        allocate = function_body(
            self.allocator_source, "dmaAllocMapping_GM107\n(")
        update = function_body(
            self.allocator_source, "dmaUpdateVASpace_GF100\n(")
        release = function_body(
            self.allocator_source, "dmaFreeMapping_GM107\n(")
        gvas_map = function_body(
            self.gvaspace_source, "gvaspaceMap_IMPL\n(")

        self.assertIn("gvaspaceBeginMapChecked(", allocate)
        self.assertIn("gvaspaceEndMapChecked(", allocate)
        self.assertIn("intermapRegisterDmaMapping(", allocate)
        self.assertLess(
            allocate.index("intermapRegisterDmaMapping("),
            allocate.index("gvaspaceBeginMapChecked("))
        self.assertLess(
            allocate.index("gvaspaceBeginMapChecked("),
            allocate.index("status = dmaUpdateVASpace_HAL("))
        self.assertIn("checkedVasLedgerPublished = NV_TRUE", gvas_map)
        self.assertIn("checkedDmaRetireRequired = NV_TRUE", gvas_map)
        self.assertLess(
            gvas_map.index("checkedVasLedgerPublished = NV_TRUE"),
            gvas_map.index("gvaspaceWalkUserCtxAcquire("))
        self.assertIn(
            "pCliMapInfo->pDmaMappingInfo->checkedDmaRetireRequired)\n"
            "        {", allocate)
        self.assertIn(
            "status = tlbStatus == NV_OK ? NV_OK : "
            "NV_ERR_STATE_IN_USE", update)
        self.assertIn("!pMapping->checkedVaReleased", release)
        self.assertIn("status = gvaspaceReleaseVaChecked(", release)
        self.assertIn("&pMapping->checkedVaReleased", release)

    def test_checked_map_owns_exact_ledger_before_retirement(self):
        gvas_map = function_body(
            self.gvaspace_source, "gvaspaceMap_IMPL\n(")
        begin = function_body(
            self.gvaspace_source, "gvaspaceBeginMapChecked\n(")
        release = function_body(
            self.gvaspace_source, "gvaspaceReleaseVaChecked\n(")
        allocator_release = function_body(
            self.allocator_source, "dmaFreeMapping_GM107\n(")

        self.assertIn("pGVAS->pCheckedMapTransaction = pMap", begin)
        self.assertIn("checkedVasLedgerPublished = NV_FALSE", begin)
        self.assertIn("checkedDmaRetireRequired = NV_FALSE", begin)
        self.assertLess(
            gvas_map.index("checkedVasLedgerPublished = NV_TRUE"),
            gvas_map.index("gvaspaceWalkUserCtxAcquire("))
        self.assertIn("&& pCheckedMap == NULL", gvas_map)
        unmap = function_body(
            self.gvaspace_source, "gvaspaceUnmapLeafChecked\n(")
        self.assertIn("! *pLedgerPublished".replace(" ", ""),
                      unmap.replace(" ", ""))
        self.assertIn("*pLedgerPublished = NV_FALSE", unmap)
        self.assertIn("pVASBlock->pMapTree != NULL", release)
        self.assertIn("&pMapping->checkedVaPtReleaseMask", allocator_release)
        self.assertIn("gvaspaceInvalidateTlbChecked(", release)
        self.assertIn("*pUncertain = NV_TRUE", release)

    def test_checked_use_gate_scans_every_registration(self):
        use_gate = function_body(self.source, "virtmemCheckUseChecked(")

        self.assertIn("btreeEnumStart(", use_gate)
        self.assertIn("btreeEnumNext(", use_gate)
        self.assertIn("while (map != NULL)", use_gate)
        self.assertIn("map->checkedPhase != VMM_PHASE_MAPPED", use_gate)
        self.assertIn("map->checkedGenericTeardown", use_gate)

    def test_generic_owner_rolls_back_before_release(self):
        map_body = function_body(self.source, "virtmemMapTo_IMPL\n(")
        rollback = function_body(
            self.source, "static NV_STATUS _virtmemRollbackGenericChecked(")
        unmap = function_body(self.source, "virtmemUnmapFrom_IMPL\n(")

        self.assertEqual(
            map_body.count("_virtmemRollbackGenericChecked("), 2)
        self.assertIn("return dmaFreeMap(", rollback)
        self.assertIn("checkedVasLedgerPublished", rollback)
        self.assertIn("checkedPteWriteUncertain", rollback)
        self.assertIn("!checked->checkedGenericTeardown", unmap)

    def test_final_offset_prefers_exact_registered_owner(self):
        lookup = function_body(
            self.source,
            "static CLI_DMA_MAPPING_INFO *_virtmemMap40ByFinalOffset(")
        harness = r'''
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef struct CLI_DMA_MAPPING_INFO CLI_DMA_MAPPING_INFO;
typedef struct NODE NODE;
typedef NODE *PNODE;
struct CLI_DMA_MAPPING_INFO {
    int map40Experimental;
    NvU64 DmaOffset;
    NvU32 gpuMask;
    CLI_DMA_MAPPING_INFO *pNext;
};
struct NODE { void *Data; NODE *next; };
typedef struct { PNODE pDmaMappingList; } VirtualMemory;

static CLI_DMA_MAPPING_INFO *exact_owner;
static CLI_DMA_MAPPING_INFO *intermapGetDmaMappingExact(
    VirtualMemory *vm, NvU64 key, NvU32 mask)
{
    (void)vm;
    return exact_owner != NULL && exact_owner->DmaOffset == key &&
        exact_owner->gpuMask == mask ? exact_owner : NULL;
}
#define btreeEnumStart(key, node, root) \
    do { (void)(key); *(node) = (root); } while (0)
#define btreeEnumNext(node, root) \
    do { (void)(root); *(node) = (*(node))->next; } while (0)

''' + lookup + r'''

static void expect(const char *name, const void *actual, const void *wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %p, wanted %p\n", name, actual, wanted);
        exit(1);
    }
}

int main(void)
{
    CLI_DMA_MAPPING_INFO original = {0, 0x8000, 1, NULL};
    CLI_DMA_MAPPING_INFO failed_a = {1, 0x8000, 1, NULL};
    CLI_DMA_MAPPING_INFO failed_b = {1, 0x8000, 1, NULL};
    NODE second = {&failed_b, NULL};
    NODE first = {&failed_a, &second};
    VirtualMemory vm = {&first};

    exact_owner = &original;
    expect("exact owner", _virtmemMap40ByFinalOffset(&vm, 0x8000, 1),
           &original);
    exact_owner = NULL;
    expect("ambiguous fallback", _virtmemMap40ByFinalOffset(&vm, 0x8000, 1),
           NULL);
    first.next = NULL;
    expect("unique fallback", _virtmemMap40ByFinalOffset(&vm, 0x8000, 1),
           &failed_a);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "map40_lookup.c"
            binary = Path(temp) / "map40_lookup"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_exact_lookup_rejects_interval_only_matches(self):
        helper = function_body(
            self.mapping_source,
            "CLI_DMA_MAPPING_INFO *\nintermapGetDmaMappingExact\n(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NV_STATUS;
typedef struct CLI_DMA_MAPPING_INFO CLI_DMA_MAPPING_INFO;
typedef struct NODE NODE;
typedef NODE *PNODE;
struct CLI_DMA_MAPPING_INFO {
    NvU64 DmaOffset;
    NvU64 checkedKey;
    NvU32 gpuMask;
    NvU32 checkedPhase;
    int map40Experimental;
    CLI_DMA_MAPPING_INFO *pNext;
};
struct NODE {
    NvU64 keyStart;
    NvU64 keyEnd;
    void *Data;
};
typedef struct { PNODE pDmaMappingList; } VirtualMemory;

#define NV_OK 0
static NV_STATUS btreeSearch(NvU64 key, PNODE *node, PNODE root)
{
    if (root == NULL || key < root->keyStart || key > root->keyEnd)
        return 1;
    *node = root;
    return NV_OK;
}

''' + helper + r'''

static void expect(const char *name, const void *actual, const void *wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %p, wanted %p\n", name, actual, wanted);
        exit(1);
    }
}

int main(void)
{
    CLI_DMA_MAPPING_INFO map = {0x8000, 0, 1, 0, 0, NULL};
    NODE node = {0x8000, 0xbfff, &map};
    VirtualMemory vm = {&node};

    expect("registration key", intermapGetDmaMappingExact(
        &vm, 0x8000, 1), &map);
    expect("interior address", intermapGetDmaMappingExact(
        &vm, 0x9000, 1), NULL);
    expect("wrong mask", intermapGetDmaMappingExact(
        &vm, 0x8000, 2), NULL);
    map.checkedPhase = 1;
    map.checkedKey = 0x7000000000000001ULL;
    node.keyStart = node.keyEnd = map.checkedKey;
    expect("checked registration key", intermapGetDmaMappingExact(
        &vm, map.checkedKey, 1), &map);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "exact_lookup.c"
            binary = Path(temp) / "exact_lookup"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_selected_maps_bind_exact_owner_and_checked_retirement(self):
        fb_map = function_body(self.source, "_virtmemFbMapChecked(")
        fixed_map = function_body(self.source, "_virtmemMapChecked(")
        local_map = function_body(self.source, "_virtmemLocalSysMapChecked(")
        fb_unmap = function_body(self.source, "_virtmemFbUnmapChecked(")
        use_gate = function_body(self.source, "virtmemCheckUseChecked(")
        generic_unmap = function_body(self.source, "virtmemUnmapFrom_IMPL\n(")
        allocate = function_body(
            self.allocator_source, "dmaAllocMapping_GM107\n(")
        gvas_map = function_body(
            self.gvaspace_source, "gvaspaceMap_IMPL\n(")

        self.assertIn("map->checkedKey = map->DmaOffset", fb_map)
        self.assertIn("map->checkedKey = map->DmaOffset", fixed_map)
        self.assertIn("map->checkedKey = expected", local_map)
        self.assertIn("map->checkedAddressSpace = ADDR_FBMEM", fb_map)
        self.assertIn("map->checkedAddressSpace = ADDR_SYSMEM", fixed_map)
        self.assertIn("map->checkedAddressSpace = ADDR_SYSMEM", local_map)
        self.assertIn("gvaspaceBeginMapChecked(", allocate)
        self.assertIn("checkedDmaRetireRequired = NV_TRUE", gvas_map)
        self.assertIn(
            "phase == VMM_PHASE_MAP_SENT || phase == VMM_PHASE_MAPPED ||\n"
            "        phase == VMM_PHASE_UNMAP_SENT", fb_unmap)
        self.assertIn("btreeEnumStart(", use_gate)
        self.assertIn("map->checkedPhase != VMM_PHASE_MAPPED", use_gate)
        self.assertIn(
            "pDmaMappingInfo->checkedPhase = VMM_PHASE_UNMAP_SENT",
            generic_unmap)

    def test_exact_predicates_compile_and_reject_near_misses(self):
        descriptor = function_body(
            self.source, "static NvBool\n_vmmLocalSysFourPageWcShape(")
        request = function_body(
            self.source,
            "static NvBool\n_vmmLocalSysFourPageWcRequestShape(")
        address_range = function_body(
            self.source, "static NvBool\n_vmmLocalSysPageRangeValid(")
        teardown = function_body(
            self.allocator_source,
            "static NvBool\n_dmaLocalSysFourPageWcTeardownShape(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NvBool;

#define RM_PAGE_SIZE 0x1000ULL
#define NV_U64_MAX UINT64_MAX
#define NV_MEMORY_WRITECOMBINED 2U
#define VMM_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL
#define DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL
#define _KERNEL_MAPPING 1U
#define _PAGE_SIZE 2U
#define DRF_DEF(domain, field, selector, value) \
    ((selector) == _KERNEL_MAPPING ? 0x20U : \
     (selector) == _PAGE_SIZE ? 0x100U : 0xffffffffU)

''' + descriptor + '\n' + request + '\n' + address_range + '\n' + teardown + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (!!actual != !!wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, !!actual, !!wanted);
        exit(1);
    }
}

int main(void)
{
    /* The retained WC46 request is exactly 0x120, not 0x130. */
    expect("exact request", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x4000, 0x4000, 2), 1);
    expect("cache-snoop bit", _vmmLocalSysFourPageWcRequestShape(
        0x130, 0, 0, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("missing kernel bit", _vmmLocalSysFourPageWcRequestShape(
        0x100, 0, 0, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("missing page bit", _vmmLocalSysFourPageWcRequestShape(
        0x020, 0, 0, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("extra flag", _vmmLocalSysFourPageWcRequestShape(
        0x121, 0, 0, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("flags2", _vmmLocalSysFourPageWcRequestShape(
        0x120, 1, 0, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("request offset", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0x1000, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("request dma offset", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0x1000, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("one page", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x1000, 0x1000, 0x1000, 2), 0);
    expect("three pages", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x3000, 0x3000, 0x3000, 2), 0);
    expect("five pages", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x5000, 0x5000, 0x5000, 2), 0);
    expect("short root", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x3000, 0x4000, 2), 0);
    expect("long root", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x5000, 0x4000, 2), 0);
    expect("short view", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x4000, 0x3000, 2), 0);
    expect("long view", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x4000, 0x5000, 2), 0);
    expect("cached", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x4000, 0x4000, 0), 0);
    expect("uncached", _vmmLocalSysFourPageWcRequestShape(
        0x120, 0, 0, 0, 0x4000, 0x4000, 0x4000, 1), 0);

    expect("teardown exact", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x4000, 0x4000, 0x1000, 2), 1);
    expect("teardown cache-snoop bit", _dmaLocalSysFourPageWcTeardownShape(
        0x130, 0, 0x4000, 0x4000, 0x1000, 2), 0);
    expect("teardown missing kernel", _dmaLocalSysFourPageWcTeardownShape(
        0x100, 0, 0x4000, 0x4000, 0x1000, 2), 0);
    expect("teardown missing 4K", _dmaLocalSysFourPageWcTeardownShape(
        0x020, 0, 0x4000, 0x4000, 0x1000, 2), 0);
    expect("teardown extra flag", _dmaLocalSysFourPageWcTeardownShape(
        0x121, 0, 0x4000, 0x4000, 0x1000, 2), 0);
    expect("teardown flags2", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 1, 0x4000, 0x4000, 0x1000, 2), 0);
    expect("teardown one page", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x1000, 0x1000, 0x1000, 2), 0);
    expect("teardown wrong descriptor", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x4000, 0x3000, 0x1000, 2), 0);
    expect("teardown wrong map page", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x4000, 0x4000, 0x4000, 2), 0);
    expect("teardown cached", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x4000, 0x4000, 0x1000, 0), 0);
    expect("teardown uncached", _dmaLocalSysFourPageWcTeardownShape(
        0x120, 0, 0x4000, 0x4000, 0x1000, 1), 0);

    expect("aligned range", _vmmLocalSysPageRangeValid(
        0x1000, 0x4000), 1);
    expect("zero length", _vmmLocalSysPageRangeValid(0x1000, 0), 0);
    expect("unaligned base", _vmmLocalSysPageRangeValid(
        0x1001, 0x4000), 0);
    expect("unaligned length", _vmmLocalSysPageRangeValid(
        0x1000, 0x4001), 0);
    expect("overflow", _vmmLocalSysPageRangeValid(
        UINT64_MAX - 0x3fff, 0x4000), 0);
    expect("highest aligned safe range", _vmmLocalSysPageRangeValid(
        UINT64_MAX - 0x4fff, 0x4000), 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "four_page_wc.c"
            binary = Path(temp) / "four_page_wc"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_checked_teardown_is_limited_to_supported_shapes(self):
        four_page = function_body(
            self.allocator_source,
            "static NvBool\n_dmaLocalSysFourPageWcTeardownShape(")
        checked = function_body(
            self.allocator_source,
            "static NvBool\n_dmaCheckedPteTeardownShape(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NvBool;
typedef struct {
    NvU64 Size;
    NvU32 cpuCache;
} MEMORY_DESCRIPTOR;
typedef struct {
    NvU32 Flags;
    NvU32 Flags2;
    NvU64 checkedLength;
    NvU32 checkedPhase;
    NvU32 checkedAddressSpace;
    NvBool map40Experimental;
    NvBool checkedGenericTeardown;
} CLI_DMA_MAPPING_INFO;

#define NV_FALSE 0
#define NV_TRUE 1
#define RM_PAGE_SIZE 0x1000ULL
#define DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL
#define NV_MEMORY_CACHED 1U
#define NV_MEMORY_WRITECOMBINED 2U
#define ADDR_SYSMEM 1U
#define ADDR_FBMEM 2U
#define _CACHE_SNOOP 1U
#define _KERNEL_MAPPING 2U
#define _PAGE_SIZE 4U
#define DRF_DEF(domain, field, selector, value) (selector)
static NvU32 memdescGetCpuCacheAttrib(MEMORY_DESCRIPTOR *desc)
{ return desc->cpuCache; }

''' + four_page + '\n' + checked + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (!!actual != !!wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, !!actual, !!wanted);
        exit(1);
    }
}

int main(void)
{
    MEMORY_DESCRIPTOR desc = {0x2000, NV_MEMORY_CACHED};
    CLI_DMA_MAPPING_INFO map = {0, 0, 0x2000, 0, 0, NV_FALSE, NV_FALSE};

    expect("ordinary map", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedLength = desc.Size = 0x40000;
    desc.cpuCache = NV_MEMORY_WRITECOMBINED;
    expect("wc 256k", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.Flags = _CACHE_SNOOP | _KERNEL_MAPPING | _PAGE_SIZE;
    map.checkedLength = desc.Size = RM_PAGE_SIZE;
    desc.cpuCache = NV_MEMORY_CACHED;
    expect("cached page", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.Flags = _KERNEL_MAPPING | _PAGE_SIZE;
    map.checkedLength = desc.Size = DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH;
    desc.cpuCache = NV_MEMORY_WRITECOMBINED;
    expect("four page wc", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.Flags = 0x8000;
    expect("unsupported checked phase", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedPhase = 1;
    map.checkedAddressSpace = ADDR_SYSMEM;
    expect("selected sysmem", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedAddressSpace = ADDR_FBMEM;
    expect("selected fbmem", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedAddressSpace = 0;
    expect("selected unknown address space", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedGenericTeardown = NV_TRUE;
    expect("generic SmartOS owner", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedGenericTeardown = NV_FALSE;
    map.map40Experimental = NV_TRUE;
    expect("experimental", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "checked_shapes.c"
            binary = Path(temp) / "checked_shapes"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_map_and_unmap_use_the_same_wc_policy(self):
        map_body = function_body(self.source, "_virtmemLocalSysMapChecked(")
        unmap_body = function_body(
            self.source, "_virtmemLocalSysUnmapChecked(")

        self.assertIn("_vmmLocalSysFourPageWcRequestShape(", map_body)
        self.assertIn(
            "writeCombinedRequest = wcRequest || fourPageWcKernelRequest",
            map_body)
        self.assertIn(
            "_vmmLocalSysRootCheckPolicy(root, p->pGpu, 1,\n"
            "                                                       writeCombinedRequest)",
            map_body)
        self.assertIn(
            "_vmmLocalSysViewCheckPolicy(map->pMemDesc,\n"
            "                                          writeCombinedRequest)",
            map_body)
        self.assertIn("_vmmLocalSysPageRangeValid(base, p->length)", map_body)
        self.assertIn(
            "(wcRequest || page4kKernelRequest || fourPageWcKernelRequest) &&\n"
            "        (vaspaceGetFlags(scope) & VASPACE_FLAGS_SPARSIFIED)",
            map_body)
        self.assertIn("gvaspaceAdmitLeafChecked(", map_body)
        self.assertIn("stage=leaf-admission", map_body)
        self.assertIn("if (!map->checkedDmaRetireRequired)", map_body)
        self.assertIn("intermapDelDmaMapping(", map_body)
        self.assertIn("memdescDestroy(view)", map_body)
        self.assertIn("portAtomicDecrementU32(&vmmCheckedMappings)", map_body)

        self.assertIn("_vmmLocalSysFourPageWcShape(", unmap_body)
        self.assertIn(
            "writeCombinedMapping = wcMapping || fourPageWcMapping",
            unmap_body)
        self.assertIn(
            "checkedPteMapping = map->checkedPteTeardown", unmap_body)
        self.assertIn(
            "_vmmLocalSysPageRangeValid(p->dmaOffset, p->size)", unmap_body)
        self.assertIn(
            "_vmmLocalSysViewCheckPolicy(map->pMemDesc,\n"
            "                                              writeCombinedMapping)",
            unmap_body)
        self.assertIn(
            "_vmmReleaseLocalSysViewCheckedPolicy(&map->pMemDesc,\n"
            "                                                       "
            "writeCombinedMapping)", unmap_body)
        self.assertEqual(
            unmap_body.count("_vmmLocalSysAdmitTeardownChecked("), 4)
        self.assertIn("stage=rollback-channel", unmap_body)
        self.assertIn("stage=retry-channel", unmap_body)
        self.assertIn(
            "checkedPteMapping && !map->checkedPteWriteComplete", unmap_body)

        allocator_unmap = function_body(
            self.allocator_source, "dmaFreeMapping_GM107\n(")
        self.assertIn(
            "_dmaLocalSysFourPageWcTeardownShape(", allocator_unmap)
        self.assertIn(
            "supportedMapping = _dmaCheckedPteTeardownShape(",
            allocator_unmap)
        self.assertIn("!supportedMapping", allocator_unmap)
        self.assertIn("return NV_ERR_NOT_SUPPORTED;", allocator_unmap)
        self.assertIn("checkedPteTeardown", allocator_unmap)
        self.assertIn(
            "map->pMemDesc == NULL &&\n"
            "          map->checkedPhase == VMM_PHASE_VIEW_RELEASED",
            unmap_body)

    def test_checked_teardown_admission_failure_is_retryable(self):
        helper = function_body(
            self.source,
            "static NV_STATUS\n_vmmLocalSysAdmitTeardownChecked(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef int NV_STATUS;
typedef int NvBool;
typedef struct { int bDisabled; } RsClient;
typedef struct { int unused; } OBJGPU;
typedef struct { int unused; } OBJVASPACE;
typedef struct { int checkedPteTeardown; } CLI_DMA_MAPPING_INFO;

#define NV_OK 0
#define NV_ERR_STATE_IN_USE 2
#define NV_TRUE 1

static NV_STATUS active_result;
static NV_STATUS retire_result;
static int active_calls;
static int retire_calls;

static NV_STATUS kchannelAdmitActiveVaUnmapChecked(
    RsClient *client, OBJGPU *gpu, OBJVASPACE *scope)
{
    (void)client; (void)gpu; (void)scope;
    active_calls++;
    return active_result;
}

static NV_STATUS kchannelAdmitVaRetireChecked(
    RsClient *client, OBJGPU *gpu, OBJVASPACE *scope)
{
    (void)client; (void)gpu; (void)scope;
    retire_calls++;
    return retire_result;
}

''' + helper + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, actual, wanted);
        exit(1);
    }
}

int main(void)
{
    RsClient client = {0};
    OBJGPU gpu = {0};
    OBJVASPACE scope = {0};
    CLI_DMA_MAPPING_INFO map = {0};

    active_result = NV_ERR_STATE_IN_USE;
    expect("first failure", _vmmLocalSysAdmitTeardownChecked(
        &client, &gpu, &scope, &map, 1), NV_ERR_STATE_IN_USE);
    expect("flag clear", map.checkedPteTeardown, 0);
    expect("first admission", active_calls, 1);

    active_result = NV_OK;
    expect("retry success", _vmmLocalSysAdmitTeardownChecked(
        &client, &gpu, &scope, &map, 1), NV_OK);
    expect("flag set", map.checkedPteTeardown, 1);
    expect("retry admission", active_calls, 2);

    map.checkedPteTeardown = 0;
    retire_result = NV_OK;
    expect("ordinary retire", _vmmLocalSysAdmitTeardownChecked(
        &client, &gpu, &scope, &map, 0), NV_OK);
    expect("ordinary flag clear", map.checkedPteTeardown, 0);
    expect("ordinary retire call", retire_calls, 1);

    client.bDisabled = 1;
    expect("disabled retire", _vmmLocalSysAdmitTeardownChecked(
        &client, &gpu, &scope, &map, 1), NV_OK);
    expect("disabled flag set", map.checkedPteTeardown, 1);
    expect("disabled retire call", retire_calls, 2);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "teardown_retry.c"
            binary = Path(temp) / "teardown_retry"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_sparse_leaf_admission_uses_reserved_block_state(self):
        helper = function_body(
            self.gvaspace_source,
            "NV_STATUS\ngvaspaceAdmitLeafChecked\n(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NV_STATUS;
typedef struct { int bSparse; } VAS_FLAGS;
typedef struct { VAS_FLAGS flags; } GVAS_BLOCK;
typedef struct { NvU64 end; void *pData; } EMEMBLOCK;
typedef struct HEAP HEAP;
struct HEAP {
    EMEMBLOCK *(*eheapGetBlock)(HEAP *, NvU64, int);
};
typedef struct { NvU32 gpuMask; } OBJVASPACE;
typedef struct { HEAP *pHeap; NvU32 flags; } OBJGVASPACE;
typedef struct { NvU32 gpuInstance; } OBJGPU;

#define NV_OK 0
#define NV_ERR_INVALID_ARGUMENT 1
#define NV_ERR_INVALID_LOCK_STATE 2
#define NV_ERR_NOT_SUPPORTED 3
#define NV_U64_MAX UINT64_MAX
#define VASPACE_FLAGS_SPARSIFIED 0x1000U
#define VASPACE_FLAGS_FLA 0x2000U
#define NVBIT(n) (1U << (n))
#define NV_IS_ALIGNED(v, a) (((v) & ((a) - 1)) == 0)

static OBJVASPACE vas;
static EMEMBLOCK block;
static GVAS_BLOCK vas_block;
static int write_lock = 1;
static int gpu_lock = 1;
static int bc_enabled;

#define staticCast(object, type) (&vas)
static int rmapiLockIsWriteOwner(void) { return write_lock; }
static int rmGpuLockIsOwner(void) { return gpu_lock; }
static int gpumgrGetBcEnabledStatus(OBJGPU *gpu)
{
    (void)gpu;
    return bc_enabled;
}
static EMEMBLOCK *get_block(HEAP *heap, NvU64 address, int flags)
{
    (void)heap; (void)address; (void)flags;
    return &block;
}

''' + helper + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, actual, wanted);
        exit(1);
    }
}

int main(void)
{
    HEAP heap = { get_block };
    OBJGVASPACE gvas = { &heap, 0 };
    OBJGPU gpu = { 0 };

    vas.gpuMask = 1;
    block.end = 0x4fff;
    block.pData = &vas_block;
    expect("ordinary range", gvaspaceAdmitLeafChecked(
        &gvas, &gpu, 0x1000, 0x4fff, 0x1000), NV_OK);

    vas_block.flags.bSparse = 1;
    expect("allocation sparse", gvaspaceAdmitLeafChecked(
        &gvas, &gpu, 0x1000, 0x4fff, 0x1000), NV_ERR_NOT_SUPPORTED);
    vas_block.flags.bSparse = 0;

    gvas.flags = VASPACE_FLAGS_SPARSIFIED;
    expect("global sparse", gvaspaceAdmitLeafChecked(
        &gvas, &gpu, 0x1000, 0x4fff, 0x1000), NV_ERR_NOT_SUPPORTED);
    gvas.flags = 0;

    write_lock = 0;
    expect("missing write lock", gvaspaceAdmitLeafChecked(
        &gvas, &gpu, 0x1000, 0x4fff, 0x1000), NV_ERR_INVALID_LOCK_STATE);
    write_lock = 1;

    block.end = 0x3fff;
    expect("range outside block", gvaspaceAdmitLeafChecked(
        &gvas, &gpu, 0x1000, 0x4fff, 0x1000), NV_ERR_INVALID_ARGUMENT);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "leaf_admission.c"
            binary = Path(temp) / "leaf_admission"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_checked_tlb_requires_positive_hardware_preconditions(self):
        helper = function_body(
            self.gvaspace_source,
            "NV_STATUS\ngvaspaceInvalidateTlbChecked\n(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef int NV_STATUS;
typedef int VAS_PTE_UPDATE_TYPE;
typedef struct { int unused; } MMU_WALK;
typedef struct { int unused; } MMU_FMT_LEVEL;
typedef struct { MMU_FMT_LEVEL *pRoot; } GMMU_FMT;
typedef struct { int unused; } MEMORY_DESCRIPTOR;
typedef MEMORY_DESCRIPTOR MMU_WALK_MEMDESC;
typedef struct { MMU_WALK *pWalk; GMMU_FMT *pFmt; } GVAS_GPU_STATE;
typedef struct { int unused; } KernelGmmu;
typedef struct { NvU32 gpuMask; } OBJVASPACE;
typedef struct { NvU32 flags; GVAS_GPU_STATE *state; } OBJGVASPACE;
typedef struct { NvU32 gpuInstance; } OBJGPU;

#define NV_OK 0
#define NV_ERR_INVALID_ARGUMENT 1
#define NV_ERR_INVALID_LOCK_STATE 2
#define NV_ERR_NOT_SUPPORTED 3
#define NV_ERR_INVALID_STATE 4
#define VASPACE_FLAGS_BAR 0x10U
#define NVBIT(n) (1U << (n))

static OBJVASPACE vas;
static MEMORY_DESCRIPTOR root_mem;
static KernelGmmu kernel_gmmu;
static int write_lock = 1;
static int gpu_lock = 1;
static int bc_enabled;
static int in_reset;
static int virtual_gpu;
static int sriov_gpu;
static int heavy_sriov;
static int ignore_bar;
static int have_root = 1;
static int invalidate_calls;

#define staticCast(object, type) (&vas)
#define API_GPU_IN_RESET_SANITY_CHECK(gpu) (in_reset)
#define IS_VIRTUAL(gpu) (virtual_gpu)
#define IS_VIRTUAL_WITHOUT_SRIOV(gpu) (virtual_gpu && !sriov_gpu)
#define GPU_GET_KERNEL_GMMU(gpu) (&kernel_gmmu)
static int rmapiLockIsWriteOwner(void) { return write_lock; }
static int rmGpuLockIsOwner(void) { return gpu_lock; }
static int gpumgrGetBcEnabledStatus(OBJGPU *gpu)
{ (void)gpu; return bc_enabled; }
static int gpuIsWarBug200577889SriovHeavyEnabled(OBJGPU *gpu)
{ (void)gpu; return heavy_sriov; }
static GVAS_GPU_STATE *gvaspaceGetGpuState(OBJGVASPACE *gvas, OBJGPU *gpu)
{ (void)gpu; return gvas->state; }
static void mmuWalkGetPageLevelInfo(MMU_WALK *walk, MMU_FMT_LEVEL *level,
    int index, const MMU_WALK_MEMDESC **root, NvU32 *root_size)
{
    (void)walk; (void)level; (void)index;
    *root = have_root ? &root_mem : NULL;
    *root_size = have_root ? 0x1000U : 0;
}
static int kgmmuIsIgnoreHubTlbInvalidate(KernelGmmu *gmmu)
{ (void)gmmu; return ignore_bar; }
static NV_STATUS gvaspaceInvalidateTlb(OBJGVASPACE *gvas, OBJGPU *gpu,
    VAS_PTE_UPDATE_TYPE update)
{
    (void)gvas; (void)gpu; (void)update;
    invalidate_calls++;
    return NV_OK;
}

''' + helper + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, actual, wanted);
        exit(1);
    }
}

int main(void)
{
    MMU_WALK walk;
    MMU_FMT_LEVEL level;
    GMMU_FMT fmt = { &level };
    GVAS_GPU_STATE state = { &walk, &fmt };
    OBJGVASPACE gvas = { 0, &state };
    OBJGPU gpu = { 0 };
    vas.gpuMask = 1;

    expect("ordinary invalidate", gvaspaceInvalidateTlbChecked(
        &gvas, &gpu, 1), NV_OK);
    expect("ordinary call", invalidate_calls, 1);

    have_root = 0;
    expect("missing root", gvaspaceInvalidateTlbChecked(
        &gvas, &gpu, 1), NV_ERR_INVALID_STATE);
    expect("missing root no call", invalidate_calls, 1);
    have_root = 1;

    in_reset = 1;
    expect("reset", gvaspaceInvalidateTlbChecked(
        &gvas, &gpu, 1), NV_ERR_INVALID_STATE);
    expect("reset no call", invalidate_calls, 1);
    in_reset = 0;

    virtual_gpu = 1;
    expect("virtual no sriov", gvaspaceInvalidateTlbChecked(
        &gvas, &gpu, 1), NV_ERR_NOT_SUPPORTED);
    virtual_gpu = 0;

    gvas.flags = VASPACE_FLAGS_BAR;
    ignore_bar = 1;
    expect("bar invalidate disabled", gvaspaceInvalidateTlbChecked(
        &gvas, &gpu, 1), NV_ERR_NOT_SUPPORTED);
    expect("all no-ops rejected", invalidate_calls, 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "checked_tlb.c"
            binary = Path(temp) / "checked_tlb"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_failed_intermap_retention_is_transaction_specific(self):
        owner_helper = function_body(
            self.source,
            "static CLI_DMA_MAPPING_INFO *_virtmemOwnedInterMapChecked(")
        keep_helper = function_body(
            self.source,
            "NvBool virtmemKeepFailedInterMapChecked(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NvBool;
typedef struct NODE NODE;
typedef struct { NODE *pDmaMappingList; } VirtualMemory;
typedef struct { NvU64 hResource; void *pResource; } RsResourceRef;
typedef struct {
    RsResourceRef *pMapperRef;
    RsResourceRef *pMappableRef;
    RsResourceRef *pContextRef;
    NvU32 flags;
    NvU32 flags2;
    NvU64 dmaOffset;
    NvU64 size;
} RsInterMapping;
typedef struct CLI_DMA_MAPPING_INFO {
    struct CLI_DMA_MAPPING_INFO *pNext;
    NvU64 DmaOffset;
    NvU32 gpuMask;
    NvU64 checkedMemory;
    NvU64 checkedLength;
    NvU32 Flags;
    NvU32 Flags2;
    NvU32 checkedPhase;
    NvBool map40Experimental;
    NvU64 checkedKey;
    void *checkedOwnerToken;
} CLI_DMA_MAPPING_INFO;
struct NODE { CLI_DMA_MAPPING_INFO *Data; NODE *next; };
typedef NODE *PNODE;

#define NV_FALSE 0
#define NV_TRUE 1
static VirtualMemory vm;
#define dynamicCast(resource, type) ((VirtualMemory *)(resource))
static void btreeEnumStart(NvU64 key, PNODE *node, PNODE root)
{ (void)key; *node = root; }
static void btreeEnumNext(PNODE *node, PNODE root)
{ (void)root; *node = (*node)->next; }

''' + owner_helper + '\n' + keep_helper + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (!!actual != !!wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, !!actual, !!wanted);
        exit(1);
    }
}

int main(void)
{
    RsResourceRef mapper = { 1, &vm };
    RsResourceRef memory = { 2, NULL };
    RsResourceRef context = { 3, NULL };
    RsInterMapping owner = {
        &mapper, &memory, &context, 0x120, 0, 0x8000, 0x4000
    };
    int current_token;
    int old_token;
    CLI_DMA_MAPPING_INFO current = {
        NULL, 0, 1, 2, 0x4000, 0x120, 0, 1, 0, 0x8000,
        &current_token
    };
    CLI_DMA_MAPPING_INFO older_overlap = {
        NULL, 0x4000, 1, 2, 0x4000, 0x120, 0, 1, 0, 0x4000,
        &old_token
    };
    NODE current_node = { &current, NULL };
    NODE old_node = { &older_overlap, NULL };
    vm.pDmaMappingList = &current_node;
    expect("nonzero-base failed transaction", virtmemKeepFailedInterMapChecked(
        &mapper, &owner, 0x8000, 1, &current_token), 1);
    expect("token consumed", current.checkedOwnerToken == NULL, 1);

    vm.pDmaMappingList = &old_node;
    expect("overlap +0x1000", virtmemKeepFailedInterMapChecked(
        &mapper, &owner, 0x8000, 1, &current_token), 0);
    expect("overlap +0x2000", virtmemKeepFailedInterMapChecked(
        &mapper, &owner, 0x9000, 1, &current_token), 0);
    expect("overlap +0x3000", virtmemKeepFailedInterMapChecked(
        &mapper, &owner, 0xa000, 1, &current_token), 0);

    vm.pDmaMappingList = &current_node;
    current.checkedOwnerToken = &current_token;
    current.checkedMemory = 99;
    expect("wrong memory owner", virtmemKeepFailedInterMapChecked(
        &mapper, &owner, 0x8000, 1, &current_token), 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "intermap_owner.c"
            binary = Path(temp) / "intermap_owner"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_map40_publication_and_retryable_detach(self):
        publish_pending = function_body(
            self.source, "static NV_STATUS _virtmemMap40PublishPending(")
        publish_final = function_body(
            self.source, "static NV_STATUS _virtmemMap40PublishFinal(")
        detach = function_body(
            self.source, "static NV_STATUS _virtmemMap40DetachOwned(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NvBool;
typedef int NV_STATUS;
typedef struct { int unused; } RsClient;
typedef struct { int unused; } VirtualMemory;
typedef struct { int marker; } MEMORY_DESCRIPTOR;
typedef struct {
    NvU32 checkedPhase;
    NvU64 checkedKey;
    NvU64 DmaOffset;
    MEMORY_DESCRIPTOR *pMemDesc;
    NvBool map40Counted;
} CLI_DMA_MAPPING_INFO;

#define NV_OK 0
#define NV_ERR_INVALID_ARGUMENT 1
#define NV_ERR_INVALID_STATE 2
#define NV_FALSE 0
#define NV_TRUE 1
#define VMM_PHASE_MAP_SENT 3
#define VMM_PHASE_MAPPED 4
#define VMM_MAP40_PENDING_KEY 0x7000000000000001ULL

static NV_STATUS register_status;
static NV_STATUS delete_status;
static NvU64 last_delete_key;
static CLI_DMA_MAPPING_INFO *lookup_result;
static NV_STATUS intermapRegisterDmaMapping(RsClient *client,
    VirtualMemory *vm, CLI_DMA_MAPPING_INFO *map, NvU64 key, NvU32 mask)
{
    (void)client; (void)vm; (void)map; (void)key; (void)mask;
    return register_status;
}
static CLI_DMA_MAPPING_INFO *intermapGetDmaMapping(VirtualMemory *vm,
    NvU64 key, NvU32 mask)
{
    (void)vm; (void)key; (void)mask;
    return lookup_result;
}
static NV_STATUS intermapDelDmaMapping(RsClient *client, VirtualMemory *vm,
    NvU64 key, NvU32 mask)
{
    (void)client; (void)vm; (void)mask; last_delete_key = key;
    return delete_status;
}

''' + publish_pending + '\n' + publish_final + '\n' + detach + r'''

static void expect(const char *name, NvU64 actual, NvU64 wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %llu, wanted %llu\n", name,
            (unsigned long long)actual, (unsigned long long)wanted);
        exit(1);
    }
}

int main(void)
{
    RsClient client = { 0 };
    VirtualMemory vm = { 0 };
    MEMORY_DESCRIPTOR descriptor = { 7 };
    MEMORY_DESCRIPTOR *detached = (void *)1;
    NvBool counted = NV_TRUE;
    CLI_DMA_MAPPING_INFO map = {
        0, VMM_MAP40_PENDING_KEY, 0x9000, &descriptor, NV_TRUE
    };

    register_status = NV_ERR_INVALID_STATE;
    expect("publish refusal", _virtmemMap40PublishPending(
        &client, &vm, &map, 1), NV_ERR_INVALID_STATE);
    expect("refusal does not advance", map.checkedPhase, 0);
    register_status = NV_OK;
    expect("publish pending", _virtmemMap40PublishPending(
        &client, &vm, &map, 1), NV_OK);
    expect("pending phase", map.checkedPhase, VMM_PHASE_MAP_SENT);

    lookup_result = NULL;
    expect("move refusal", _virtmemMap40PublishFinal(
        &vm, &map, 1), NV_ERR_INVALID_STATE);
    expect("pending key retained", map.checkedKey,
        VMM_MAP40_PENDING_KEY);
    expect("pending phase retained", map.checkedPhase,
        VMM_PHASE_MAP_SENT);
    lookup_result = &map;
    expect("move final", _virtmemMap40PublishFinal(
        &vm, &map, 1), NV_OK);
    expect("CLI remains pending", map.checkedKey,
        VMM_MAP40_PENDING_KEY);
    expect("mapped phase", map.checkedPhase, VMM_PHASE_MAPPED);

    delete_status = NV_ERR_INVALID_STATE;
    detached = (void *)1; counted = NV_TRUE;
    expect("delete refusal", _virtmemMap40DetachOwned(
        &client, &vm, &map, 1, &detached, &counted),
        NV_ERR_INVALID_STATE);
    expect("refusal output descriptor", detached == NULL, 1);
    expect("refusal output count", counted, NV_FALSE);
    expect("descriptor still attached", map.pMemDesc == &descriptor, 1);

    delete_status = NV_OK;
    expect("delete success", _virtmemMap40DetachOwned(
        &client, &vm, &map, 1, &detached, &counted), NV_OK);
    expect("delete uses pending key", last_delete_key,
        VMM_MAP40_PENDING_KEY);
    expect("detached descriptor", detached == &descriptor, 1);
    expect("count transferred", counted, NV_TRUE);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "map40_ownership.c"
            binary = Path(temp) / "map40_ownership"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

        map_body = function_body(self.source, "virtmemMapTo_IMPL\n(")
        unmap_body = function_body(self.source, "virtmemUnmapFrom_IMPL\n(")
        self.assertEqual(map_body.count("_virtmemMap40PublishPending("), 2)
        self.assertEqual(map_body.count("_virtmemMap40PublishFinal("), 2)
        self.assertEqual(
            map_body.count("pDmaMappingInfo->checkedDmaRetireRequired ?"), 2)
        self.assertEqual(
            map_body.count("VMM_PHASE_MAP_SENT : VMM_PHASE_PREPARED"), 2)
        self.assertEqual(
            map_body.count("NV_STATUS rollbackStatus = dmaFreeMap("), 2)
        self.assertIn(
            "bMap40Experimental && bDmaMappingRegistered", map_body)
        self.assertIn(
            "!bMap40DmaRetired && !bMap40PreparedOnly", unmap_body)
        self.assertIn(
            "if (!bMap40PreparedOnly && pMemory->bRpcAlloc", unmap_body)
        self.assertIn("_virtmemMap40DetachOwned(", unmap_body)

    def test_map40_finalization_is_two_phase_and_retryable(self):
        owner_helper = function_body(
            self.source,
            "static CLI_DMA_MAPPING_INFO *_virtmemOwnedInterMapChecked(")
        finish_helper = function_body(
            self.source, "NV_STATUS virtmemFinishInterMapChecked(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NvBool;
typedef int NV_STATUS;
typedef struct NODE NODE;
typedef struct { NODE *pDmaMappingList; } VirtualMemory;
typedef struct { NvU64 hResource; void *pResource; } RsResourceRef;
typedef struct {
    RsResourceRef *pMapperRef;
    RsResourceRef *pMappableRef;
    RsResourceRef *pContextRef;
    NvU32 flags;
    NvU32 flags2;
    NvU64 dmaOffset;
    NvU64 size;
} RsInterMapping;
typedef struct CLI_DMA_MAPPING_INFO {
    struct CLI_DMA_MAPPING_INFO *pNext;
    NvU64 DmaOffset;
    NvU32 gpuMask;
    NvU64 checkedMemory;
    NvU64 checkedLength;
    NvU32 Flags;
    NvU32 Flags2;
    NvU32 checkedPhase;
    NvBool map40Experimental;
    NvU64 checkedKey;
    void *checkedOwnerToken;
    NvBool map40PendingFinalize;
    NvBool map40Counted;
} CLI_DMA_MAPPING_INFO;
struct NODE { CLI_DMA_MAPPING_INFO *Data; NODE *next; };
typedef NODE *PNODE;

#define NV_OK 0
#define NV_ERR_INVALID_STATE 2
#define NV_FALSE 0
#define NV_TRUE 1
#define dynamicCast(resource, type) ((VirtualMemory *)(resource))
static NvU32 vmmCheckedMappings;
static NV_STATUS move_status;
static void btreeEnumStart(NvU64 key, PNODE *node, PNODE root)
{ (void)key; *node = root; }
static void btreeEnumNext(PNODE *node, PNODE root)
{ (void)root; *node = (*node)->next; }
static NV_STATUS intermapMoveDmaMapping(VirtualMemory *vm, NvU64 old_key,
    NvU64 new_key, NvU32 mask, CLI_DMA_MAPPING_INFO *map)
{
    (void)vm; (void)old_key; (void)new_key; (void)mask; (void)map;
    return move_status;
}
static void portAtomicIncrementU32(NvU32 *value) { ++*value; }

''' + owner_helper + '\n' + finish_helper + r'''

static void expect(const char *name, NvU64 actual, NvU64 wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %llu, wanted %llu\n", name,
            (unsigned long long)actual, (unsigned long long)wanted);
        exit(1);
    }
}

int main(void)
{
    int token;
    VirtualMemory vm = { 0 };
    RsResourceRef mapper = { 1, &vm };
    RsResourceRef memory = { 2, NULL };
    RsResourceRef context = { 3, NULL };
    RsInterMapping owner = {
        &mapper, &memory, &context, 0x120, 0, 0x9000, 0x4000
    };
    CLI_DMA_MAPPING_INFO map = {
        NULL, 0x9000, 1, 2, 0x4000, 0x120, 0, 4, NV_TRUE,
        0x7000000000000001ULL, &token, NV_TRUE, NV_FALSE
    };
    NODE node = { &map, NULL };
    vm.pDmaMappingList = &node;

    move_status = NV_ERR_INVALID_STATE;
    expect("failed CLI move", virtmemFinishInterMapChecked(
        &mapper, &owner, 0x9000, 1, &token), NV_ERR_INVALID_STATE);
    expect("pending key retained", map.checkedKey,
        0x7000000000000001ULL);
    expect("pending finalization retained", map.map40PendingFinalize, 1);
    expect("token retained", map.checkedOwnerToken == &token, 1);
    expect("not counted", vmmCheckedMappings, 0);

    move_status = NV_OK;
    expect("successful CLI move", virtmemFinishInterMapChecked(
        &mapper, &owner, 0x9000, 1, &token), NV_OK);
    expect("final key committed", map.checkedKey, 0x9000);
    expect("finalization consumed", map.map40PendingFinalize, 0);
    expect("token consumed", map.checkedOwnerToken == NULL, 1);
    expect("counted once", vmmCheckedMappings, 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "map40_finalize.c"
            binary = Path(temp) / "map40_finalize"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

        server = (
            ROOT / "src/nvidia/src/libraries/resserv/src/rs_server.c"
        ).read_text(encoding="utf-8")
        server_map = function_body(server, "serverInterMap\n(")
        self.assertIn("checkedPendingKey = checkedMapKey", server_map)
        self.assertIn("bCheckedRsMoved", server_map)
        self.assertIn(
            "_serverMoveCheckedInterMapping(pMapperRef, pMapping,\n"
            "                                               checkedPendingKey)",
            server_map)

    def test_final_key_discovery_scans_for_transaction_token(self):
        helper = function_body(
            self.source, "NV_STATUS virtmemCheckedMapFinalKey(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t NvU32;
typedef uint64_t NvU64;
typedef int NV_STATUS;
typedef struct CLI_DMA_MAPPING_INFO CLI_DMA_MAPPING_INFO;
struct CLI_DMA_MAPPING_INFO {
    CLI_DMA_MAPPING_INFO *pNext;
    void *checkedOwnerToken;
    int checkedHybrid;
    NvU64 checkedKey;
    int map40Experimental;
    int map40PendingFinalize;
    int map40Counted;
    uint32_t checkedPhase;
    NvU64 DmaOffset;
};
typedef struct NODE {
    void *Data;
    struct NODE *next;
} NODE, *PNODE;
typedef struct { PNODE pDmaMappingList; } VirtualMemory;
typedef struct { void *pResource; } RsResourceRef;

#define NV_OK 0
#define NV_ERR_OBJECT_NOT_FOUND 1
#define NV_ERR_INVALID_STATE 2
#define NV_FALSE 0
#define NV_TRUE 1
#define VMM_PHASE_MAPPED 4
#define dynamicCast(resource, type) ((VirtualMemory *)(resource))
static void btreeEnumStart(NvU64 key, PNODE *node, PNODE root)
{ (void)key; *node = root; }
static void btreeEnumNext(PNODE *node, PNODE root)
{ (void)root; *node = (*node)->next; }
''' + helper + r'''

static void expect(const char *name, NvU64 actual, NvU64 wanted)
{
    if (actual != wanted) {
        fprintf(stderr, "%s: got %llu, wanted %llu\n", name,
            (unsigned long long)actual, (unsigned long long)wanted);
        exit(1);
    }
}

int main(void)
{
    int current_token;
    int old_token;
    CLI_DMA_MAPPING_INFO older = {
        NULL, &old_token, 0, 0x4000, 1, 1, 0, VMM_PHASE_MAPPED,
        0x4000
    };
    CLI_DMA_MAPPING_INFO current = {
        NULL, &current_token, 0, 0x7000000000000001ULL, 1, 1, 0,
        VMM_PHASE_MAPPED, 0x9000
    };
    NODE second = { &current, NULL };
    NODE first = { &older, &second };
    VirtualMemory vm = { &first };
    RsResourceRef ref = { &vm };
    NvU64 key = 1;

    expect("second-node result", virtmemCheckedMapFinalKey(
        &ref, &key, &current_token), NV_OK);
    expect("second-node key", key, 0x9000);
    expect("pending retained", current.map40PendingFinalize, 1);
    expect("not counted by discovery", current.map40Counted, 0);

    current.map40PendingFinalize = 1;
    older.checkedOwnerToken = &current_token;
    expect("duplicate token", virtmemCheckedMapFinalKey(
        &ref, &key, &current_token), NV_ERR_INVALID_STATE);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "final_key.c"
            binary = Path(temp) / "final_key"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
