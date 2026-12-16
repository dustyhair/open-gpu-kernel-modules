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

        allocator_unmap = function_body(
            self.allocator_source, "dmaFreeMapping_GM107\n(")
        self.assertIn(
            "_dmaLocalSysFourPageWcTeardownShape(", allocator_unmap)
        self.assertIn(
            "(!wcMapping && !page4kMapping && !fourPageWcMapping)",
            allocator_unmap)
        self.assertIn("checkedPteTeardown", allocator_unmap)


if __name__ == "__main__":
    unittest.main()
