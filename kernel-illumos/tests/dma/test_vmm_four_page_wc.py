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
MMU_WALK_SOURCE = ROOT / "src/nvidia/src/libraries/mmu/mmu_walk.c"
RS_SERVER_SOURCE = ROOT / "src/nvidia/src/libraries/resserv/src/rs_server.c"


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
        cls.mmu_walk_source = MMU_WALK_SOURCE.read_text()
        cls.rs_server_source = RS_SERVER_SOURCE.read_text()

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
        self.assertNotIn("intermapRegisterDmaMapping(", allocate)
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

    def test_rpc_owned_mapper_uses_normal_gsp_lifecycle(self):
        selected = function_body(
            self.source, "NvBool virtmemSelectedMapperChecked(")
        map_key = function_body(self.source, "NV_STATUS virtmemCheckedMapKey(")
        map_to = function_body(self.source, "virtmemMapTo_IMPL\n(")
        unmap_from = function_body(self.source, "virtmemUnmapFrom_IMPL\n(")

        self.assertIn("!memory->bRpcAlloc", selected)
        self.assertIn("memory->bRpcAlloc ||", map_key)
        self.assertNotIn("_virtmemWatchdogHybridMapChecked(", map_to)
        self.assertNotIn("_virtmemWatchdogHybridUnmapChecked(", unmap_from)
        self.assertIn(
            "never compile it into a production module", self.source)

    def test_generic_checked_state_is_not_created_without_rs_owner(self):
        map_body = function_body(self.source, "virtmemMapTo_IMPL\n(")
        allocate = function_body(
            self.allocator_source, "dmaAllocMapping_GM107\n(")

        self.assertNotIn("checkedGenericTeardown = NV_TRUE", map_body)
        self.assertNotIn("checkedCliRegistered = NV_TRUE", allocate)
        self.assertNotIn("_virtmemRollbackGenericChecked(", self.source)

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
        exact_range = function_body(
            self.source, "static NvBool\n_vmmLocalSysExactLeafRange(")
        leaf_span = function_body(
            self.source, "static NvBool\n_vmmLocalSysLeafSpan(")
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
#define NV_FALSE 0
#define NV_TRUE 1
#define NV_MEMORY_WRITECOMBINED 2U
#define VMM_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL
#define DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH 0x4000ULL
#define _KERNEL_MAPPING 1U
#define _PAGE_SIZE 2U
#define DRF_DEF(domain, field, selector, value) \
    ((selector) == _KERNEL_MAPPING ? 0x20U : \
     (selector) == _PAGE_SIZE ? 0x100U : 0xffffffffU)

''' + descriptor + '\n' + request + '\n' + exact_range + '\n' + leaf_span + '\n' + address_range + '\n' + teardown + r'''

static void expect(const char *name, int actual, int wanted)
{
    if (!!actual != !!wanted) {
        fprintf(stderr, "%s: got %d, wanted %d\n", name, !!actual, !!wanted);
        exit(1);
    }
}

int main(void)
{
    NvU64 span = 0;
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
    expect("exact 4K leaf", _vmmLocalSysExactLeafRange(
        0x8000, 0x1000, 0x1000), 1);
    expect("partial 4K leaf", _vmmLocalSysExactLeafRange(
        0x8000, 0x800, 0x1000), 0);
    expect("misaligned 4K base", _vmmLocalSysExactLeafRange(
        0x8800, 0x1000, 0x1000), 0);
    expect("exact 64K leaf", _vmmLocalSysExactLeafRange(
        0x10000, 0x20000, 0x10000), 1);
    expect("invalid leaf size", _vmmLocalSysExactLeafRange(
        0x1000, 0x1000, 0x1800), 0);
    expect("live notifier 6c008", _vmmLocalSysLeafSpan(
        0x120000000, 0x6c008, 0x1000, &span), 1);
    expect("live notifier 6c008 span", span == 0x6d000, 1);
    expect("live notifier 30", _vmmLocalSysLeafSpan(
        0x220000000, 0x30, 0x1000, &span), 1);
    expect("live notifier 30 span", span == 0x1000, 1);
    expect("misaligned partial base", _vmmLocalSysLeafSpan(
        0x220000030, 0x30, 0x1000, &span), 0);
    expect("rounded overflow", _vmmLocalSysLeafSpan(
        UINT64_MAX - 0xfff, 0x1001, 0x1000, &span), 0);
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
        requested = function_body(
            self.allocator_source,
            "static NvBool\n_dmaCheckedPteTeardownRequested(")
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
    NvU64 checkedMappedLength;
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

''' + requested + '\n' + checked + r'''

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
    CLI_DMA_MAPPING_INFO map = {
        0, 0, 0x2000, 0x2000, 0, 0, NV_FALSE, NV_FALSE
    };

    expect("ordinary not selected", _dmaCheckedPteTeardownRequested(&map), 0);
    expect("ordinary map", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedLength = map.checkedMappedLength = desc.Size = 0x40000;
    desc.cpuCache = NV_MEMORY_WRITECOMBINED;
    expect("wc 256k", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.Flags = _CACHE_SNOOP | _KERNEL_MAPPING | _PAGE_SIZE;
    map.checkedLength = map.checkedMappedLength = desc.Size = RM_PAGE_SIZE;
    desc.cpuCache = NV_MEMORY_CACHED;
    expect("cached page", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.Flags = _KERNEL_MAPPING | _PAGE_SIZE;
    map.checkedLength = map.checkedMappedLength = desc.Size =
        DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH;
    desc.cpuCache = NV_MEMORY_WRITECOMBINED;
    expect("four page wc", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.Flags = 0x8000;
    expect("unsupported checked phase", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedPhase = 1;
    map.checkedAddressSpace = ADDR_SYSMEM;
    expect("checked phase selected", _dmaCheckedPteTeardownRequested(&map), 1);
    expect("selected sysmem", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedLength = map.checkedMappedLength = desc.Size = 0x800;
    expect("partial page rejected", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedLength = map.checkedMappedLength = desc.Size =
        DMA_LOCAL_SYS_FOUR_PAGE_WC_LENGTH;
    map.checkedAddressSpace = ADDR_FBMEM;
    expect("selected fbmem", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedAddressSpace = 0;
    expect("selected unknown address space", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedGenericTeardown = NV_TRUE;
    expect("generic SmartOS owner", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedGenericTeardown = NV_FALSE;
    map.map40Experimental = NV_TRUE;
    expect("experimental selected", _dmaCheckedPteTeardownRequested(&map), 1);
    expect("experimental", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedLength = 0x10000;
    map.checkedMappedLength = 0x10000;
    desc.Size = 0x200000;
    expect("selected 64K on 2M descriptor", _dmaCheckedPteTeardownRequested(
        &map), 1);
    expect("selected 64K on 2M unsupported", _dmaCheckedPteTeardownShape(
        &map, &desc, 0x200000), 0);
    map.checkedLength = 0x6c008;
    map.checkedMappedLength = desc.Size = 0x6d000;
    map.checkedAddressSpace = ADDR_SYSMEM;
    map.map40Experimental = NV_FALSE;
    expect("live partial logical span", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedLength = 0x30;
    map.checkedMappedLength = desc.Size = RM_PAGE_SIZE;
    expect("live short notifier span", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 1);
    map.checkedMappedLength = 0x800;
    expect("unaligned mapped span", _dmaCheckedPteTeardownShape(
        &map, &desc, RM_PAGE_SIZE), 0);
    map.checkedPhase = 0;
    map.map40Experimental = NV_FALSE;
    expect("ordinary mismatch not selected", _dmaCheckedPteTeardownRequested(
        &map), 0);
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
            "if (vaspaceGetFlags(scope) & VASPACE_FLAGS_SPARSIFIED)",
            map_body)
        self.assertIn(
            "_vmmLocalSysLeafSpan(base, p->length, leafPageSize, &mappedLength)",
            map_body)
        self.assertIn("map->checkedMappedLength = mappedLength", map_body)
        self.assertIn(
            "expected + mappedLength - 1", map_body)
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
        allocator_map = function_body(
            self.allocator_source, "dmaAllocMapping_GM107\n(")
        rejection = allocator_map.index(
            "if (bCheckedRequested && !bCheckedSupported)")
        publication = allocator_map.index("status = dmaUpdateVASpace_HAL(")
        self.assertLess(rejection, publication)
        self.assertIn("status = NV_ERR_NOT_SUPPORTED;", allocator_map[rejection:])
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
        self.assertEqual(
            map_body.count("_virtmemRollbackMap40KernelFailure("), 2)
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

    def test_kernel_map_failure_uses_checked_retirement(self):
        rollback = function_body(
            self.source,
            "static NV_STATUS _virtmemRollbackMap40KernelFailure(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef int NV_STATUS;
typedef int NvBool;
typedef struct { int unused; } OBJGPU;
typedef struct { int unused; } VirtMemAllocator;
typedef struct { int unused; } OBJVASPACE;
typedef struct { int unused; } VirtualMemory;
typedef struct {
    NvBool map40Experimental;
    uint32_t checkedPhase;
    NvBool checkedDmaRetireRequired;
} CLI_DMA_MAPPING_INFO;

#define NV_OK 0
#define NV_ERR_INVALID_STATE 7
#define NV_ERR_TIMEOUT 8
#define NV_FALSE 0
#define NV_TRUE 1
#define VMM_PHASE_MAPPED 4
#define VMM_PHASE_UNMAP_SENT 5
#define VMM_PHASE_REMOTE_UNMAPPED 6
#define _FLAGS 0
#define _DEFER_TLB_INVALIDATION 0
#define _FALSE 0
#define DRF_DEF(a, b, c, d) 0

static NV_STATUS free_status;
static unsigned free_calls;
static NV_STATUS dmaFreeMap(OBJGPU *gpu, VirtMemAllocator *dma,
    OBJVASPACE *vas, VirtualMemory *vm, CLI_DMA_MAPPING_INFO *map,
    uint32_t flags)
{
    (void)gpu; (void)dma; (void)vas; (void)vm; (void)map; (void)flags;
    ++free_calls;
    return free_status;
}

''' + rollback + r'''

static void expect(const char *name, unsigned long long got,
    unsigned long long wanted)
{
    if (got != wanted) {
        fprintf(stderr, "%s: got %llu wanted %llu\n", name, got, wanted);
        exit(1);
    }
}

int main(void)
{
    OBJGPU gpu = {0}; VirtMemAllocator dma = {0};
    OBJVASPACE vas = {0}; VirtualMemory vm = {0};
    CLI_DMA_MAPPING_INFO map = {NV_TRUE, VMM_PHASE_MAPPED, NV_TRUE};

    free_status = NV_ERR_TIMEOUT;
    expect("failed rollback", _virtmemRollbackMap40KernelFailure(
        &gpu, &dma, &vas, &vm, &map, 99), NV_ERR_TIMEOUT);
    expect("owner enters teardown", map.checkedPhase, VMM_PHASE_UNMAP_SENT);
    expect("retirement retained", map.checkedDmaRetireRequired, NV_TRUE);
    expect("one free", free_calls, 1);

    map.checkedPhase = VMM_PHASE_MAPPED;
    free_status = NV_OK;
    expect("successful rollback reports map error",
        _virtmemRollbackMap40KernelFailure(
            &gpu, &dma, &vas, &vm, &map, 99), 99);
    expect("retired phase", map.checkedPhase, VMM_PHASE_REMOTE_UNMAPPED);
    expect("retirement cleared", map.checkedDmaRetireRequired, NV_FALSE);
    expect("two frees", free_calls, 2);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "kernel_map_rollback.c"
            binary = Path(temp) / "kernel_map_rollback"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

        map_body = function_body(self.source, "virtmemMapTo_IMPL\n(")
        self.assertEqual(
            map_body.count("_virtmemRollbackMap40KernelFailure("), 2)

    def test_checked_partial_unmap_is_rejected_before_fragmentation(self):
        reject = function_body(
            self.source,
            "static NvBool _virtmemRejectCheckedPartialUnmap(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef int NvBool;
typedef struct {
    NvBool checkedPteTeardown;
    uint32_t checkedPhase;
    NvBool checkedGenericTeardown;
} CLI_DMA_MAPPING_INFO;
''' + reject + r'''
static void expect(const char *name, int got, int wanted)
{
    if (!!got != !!wanted) {
        fprintf(stderr, "%s: got %d wanted %d\n", name, !!got, !!wanted);
        exit(1);
    }
}
int main(void)
{
    CLI_DMA_MAPPING_INFO map = {0};
    expect("ordinary partial", _virtmemRejectCheckedPartialUnmap(&map, 1), 0);
    map.checkedPteTeardown = 1;
    expect("pte partial", _virtmemRejectCheckedPartialUnmap(&map, 1), 1);
    expect("full checked", _virtmemRejectCheckedPartialUnmap(&map, 0), 0);
    map.checkedPteTeardown = 0; map.checkedPhase = 4;
    expect("phase partial", _virtmemRejectCheckedPartialUnmap(&map, 1), 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "checked_partial.c"
            binary = Path(temp) / "checked_partial"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

        unmap = function_body(self.source, "virtmemUnmapFrom_IMPL\n(")
        self.assertLess(
            unmap.index("_virtmemRejectCheckedPartialUnmap("),
            unmap.index("intermapCreateDmaMapping("))

    def test_parent_pde_release_failure_is_propagated(self):
        commit = function_body(
            self.mmu_walk_source,
            "static NV_STATUS\n_mmuWalkCommitReleasedPde\n(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint32_t NvU32;
typedef int NV_STATUS;
typedef int NvBool;
typedef int MMU_ENTRY_STATE;
typedef struct { int unused; } MMU_FMT_LEVEL;
typedef struct { int unused; } MMU_WALK_MEMDESC;
typedef struct { MMU_FMT_LEVEL *pFmt; } MMU_WALK_LEVEL;
typedef struct { MMU_WALK_MEMDESC *pMemDesc; } MMU_WALK_LEVEL_INST;
typedef struct {
    void (*FillEntries)(void *, MMU_FMT_LEVEL *, MMU_WALK_MEMDESC *,
        NvU32, NvU32, int, NvU32 *);
    NvBool (*UpdatePde)(void *, MMU_FMT_LEVEL *, MMU_WALK_MEMDESC *,
        NvU32, const MMU_WALK_MEMDESC **);
} MMU_WALK_CALLBACKS;
typedef struct { MMU_WALK_CALLBACKS *pCb; void *pUserCtx; } MMU_WALK;
#define NV_OK 0
#define NV_ERR_INVALID_STATE 9
#define MMU_ENTRY_STATE_SPARSE 1
#define MMU_ENTRY_STATE_INVALID 2
#define MMU_ENTRY_STATE_IS_PDE 3
#define MMU_WALK_FILL_SPARSE 4
#define MMU_WALK_FILL_INVALID 5
static NvU32 fill_progress;
static NvBool update_done;
static void fill(void *ctx, MMU_FMT_LEVEL *fmt, MMU_WALK_MEMDESC *desc,
    NvU32 lo, NvU32 hi, int state, NvU32 *progress)
{
    (void)ctx; (void)fmt; (void)desc; (void)lo; (void)hi; (void)state;
    *progress = fill_progress;
}
static NvBool update(void *ctx, MMU_FMT_LEVEL *fmt,
    MMU_WALK_MEMDESC *desc, NvU32 index,
    const MMU_WALK_MEMDESC **children)
{
    (void)ctx; (void)fmt; (void)desc; (void)index; (void)children;
    return update_done;
}
''' + commit + r'''
static void expect(const char *name, int got, int wanted)
{
    if (got != wanted) {
        fprintf(stderr, "%s: got %d wanted %d\n", name, got, wanted);
        exit(1);
    }
}
int main(void)
{
    MMU_FMT_LEVEL fmt = {0}; MMU_WALK_MEMDESC desc = {0};
    MMU_WALK_LEVEL level = {&fmt}; MMU_WALK_LEVEL_INST inst = {&desc};
    MMU_WALK_CALLBACKS cb = {fill, update}; MMU_WALK walk = {&cb, NULL};
    const MMU_WALK_MEMDESC *children[2] = {NULL, NULL};
    fill_progress = 0;
    expect("zero fill progress", _mmuWalkCommitReleasedPde(
        &walk, &level, &inst, 0, MMU_ENTRY_STATE_INVALID, children),
        NV_ERR_INVALID_STATE);
    fill_progress = 1;
    expect("fill complete", _mmuWalkCommitReleasedPde(
        &walk, &level, &inst, 0, MMU_ENTRY_STATE_INVALID, children), NV_OK);
    update_done = 0;
    expect("PDE update refusal", _mmuWalkCommitReleasedPde(
        &walk, &level, &inst, 0, MMU_ENTRY_STATE_IS_PDE, children),
        NV_ERR_INVALID_STATE);
    update_done = 1;
    expect("PDE update complete", _mmuWalkCommitReleasedPde(
        &walk, &level, &inst, 0, MMU_ENTRY_STATE_IS_PDE, children), NV_OK);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "checked_pde_release.c"
            binary = Path(temp) / "checked_pde_release"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

        process = function_body(
            self.mmu_walk_source, "NV_STATUS mmuWalkProcessPdes\n(")
        self.assertEqual(process.count("releaseStatus = _mmuWalkPdeRelease"), 2)

    def test_failed_full_rs_unmap_restores_original_owner(self):
        unmap = function_body(
            self.rs_server_source,
            "static NV_STATUS\nserverInterUnmapMapping\n(")
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint64_t NvU64;
typedef uint32_t NvU32;
typedef int NvBool;
typedef int NV_STATUS;
typedef struct RsResourceRef RsResourceRef;
typedef struct RsInterMapping RsInterMapping;
typedef struct { NvU32 hClient; } RsClient;
typedef struct { int count; } RsInterMappingMap;
struct RsResourceRef {
    NvU32 hResource;
    int interMappingContextMap;
};
struct RsInterMapping {
    RsResourceRef *pMapperRef;
    RsResourceRef *pMappableRef;
    RsResourceRef *pContextRef;
    NvU64 dmaOffset;
    NvU64 size;
    NvU32 flags;
    NvU32 flags2;
    void *pMemDesc;
};
typedef struct {
    NvU64 dmaOffset;
    NvU64 size;
    NvU32 hMappable;
    void *pMemDesc;
} RS_INTER_UNMAP_PARAMS;
#define NV_OK 0
#define NV_ERR_INVALID_STATE 7
#define NV_TRUE 1
#define NV_FALSE 0
#define NV_ASSERT(x) do { if (!(x)) abort(); } while (0)
#define NV_ASSERT_OK_OR_GOTO(st, expr, label) \
    do { (st) = (expr); if ((st) != NV_OK) goto label; } while (0)
#define NV_ASSERT_OK_OR_RETURN(expr) \
    do { NV_STATUS s_ = (expr); if (s_ != NV_OK) return s_; } while (0)
static NvBool owner_present;
static unsigned destroy_calls;
static NV_STATUS unmap_status;
static RsInterMappingMap context_map = {1};
static void refRemoveInterMapping(RsResourceRef *mapper,
    RsInterMapping *mapping, NvBool keep)
{ (void)mapper; (void)mapping; (void)keep; owner_present = NV_FALSE; }
static NV_STATUS refCreateInterMapping(RsResourceRef *mapper,
    RsInterMapping **mapping)
{ (void)mapper; *mapping = NULL; return NV_ERR_INVALID_STATE; }
static NV_STATUS refAddInterMapping(RsResourceRef *mapper,
    RsResourceRef *mappable, NvU64 offset, RsResourceRef *context,
    RsInterMapping *mapping)
{
    (void)mapper; (void)mappable; (void)offset; (void)context; (void)mapping;
    owner_present = NV_TRUE; return NV_OK;
}
static void refDestroyInterMapping(RsResourceRef *mapper,
    RsInterMapping *mapping)
{ (void)mapper; (void)mapping; ++destroy_calls; }
static NV_STATUS clientInterUnmap(RsClient *client, RsResourceRef *mapper,
    RS_INTER_UNMAP_PARAMS *params)
{ (void)client; (void)mapper; (void)params; return unmap_status; }
static RsInterMappingMap *mapFind(void *map, NvU32 key)
{ (void)map; (void)key; return &context_map; }
static unsigned mapCount(RsInterMappingMap *map) { return map->count; }
static void mapDestroy(RsInterMappingMap *map) { map->count = 0; }
static void mapRemove(void *map, RsInterMappingMap *entry)
{ (void)map; (void)entry; }
''' + unmap + r'''
static void expect(const char *name, int got, int wanted)
{
    if (got != wanted) {
        fprintf(stderr, "%s: got %d wanted %d\n", name, got, wanted);
        exit(1);
    }
}
int main(void)
{
    RsClient client = {1};
    RsResourceRef mapper = {2, 0};
    RsResourceRef memory = {3, 0};
    RsResourceRef context = {4, 0};
    RsInterMapping mapping = {
        &mapper, &memory, &context, 0x8000, 0x1000, 0, 0, (void *)1
    };
    RS_INTER_UNMAP_PARAMS params = {0x8000, 0x1000, 0, NULL};

    owner_present = NV_TRUE; unmap_status = NV_ERR_INVALID_STATE;
    expect("failed unmap", serverInterUnmapMapping(
        &client, &mapper, &mapping, &params, NV_FALSE),
        NV_ERR_INVALID_STATE);
    expect("owner restored", owner_present, NV_TRUE);
    expect("owner not destroyed", destroy_calls, 0);

    context_map.count = 0; unmap_status = NV_OK;
    expect("successful unmap", serverInterUnmapMapping(
        &client, &mapper, &mapping, &params, NV_FALSE), NV_OK);
    expect("owner removed", owner_present, NV_FALSE);
    expect("owner destroyed", destroy_calls, 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temp:
            c_file = Path(temp) / "rs_unmap_restore.c"
            binary = Path(temp) / "rs_unmap_restore"
            c_file.write_text(harness)
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-parameter",
                 str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
