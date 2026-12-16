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
            "fourPageWcKernelRequest &&\n"
            "        (vaspaceGetFlags(scope) & VASPACE_FLAGS_SPARSIFIED)",
            map_body)
        self.assertIn("gvaspaceAdmitLeafChecked(", map_body)
        self.assertIn("stage=leaf-admission", map_body)

        self.assertIn("_vmmLocalSysFourPageWcShape(", unmap_body)
        self.assertIn(
            "writeCombinedMapping = wcMapping || fourPageWcMapping",
            unmap_body)
        self.assertIn(
            "checkedPteMapping = wcMapping || page4kMapping || "
            "fourPageWcMapping", unmap_body)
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
            unmap_body.count("_vmmLocalSysAdmitTeardownChecked("), 3)
        self.assertIn("stage=rollback-channel", unmap_body)
        self.assertIn("stage=retry-channel", unmap_body)
        self.assertIn(
            "checkedPteMapping && !map->checkedPteWriteComplete", unmap_body)

        allocator_unmap = function_body(
            self.allocator_source, "dmaFreeMapping_GM107\n(")
        self.assertIn(
            "_dmaLocalSysFourPageWcTeardownShape(", allocator_unmap)
        self.assertIn(
            "(!wcMapping && !page4kMapping && !fourPageWcMapping)",
            allocator_unmap)
        self.assertIn("checkedPteTeardown", allocator_unmap)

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


if __name__ == "__main__":
    unittest.main()
