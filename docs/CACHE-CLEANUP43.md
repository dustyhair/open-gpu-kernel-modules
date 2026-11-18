# RTX615 cache cleanup43

Cleanup42 proved the checked active-unmap path and left two identical local
system-memory map requests returning `NV_ERR_NOT_SUPPORTED`. Each request was
one full 4 KiB cached allocation with GPU snooping, a CPU kernel mapping, and
an explicit 4 KiB GPU page selector. The checked local path accepted the
cache-snoop and kernel-map bits but omitted that page-size bit from its flag
admission.

Cleanup43 admits only the observed `NV50_MEMORY_VIRTUAL` to
`NV01_MEMORY_SYSTEM` one-page shape. It requires reserved VA, exact zero
offsets, exact root and virtual descriptor sizes, cached CPU memory,
GPU-uncached and P2P-uncached attributes, and the existing owner/topology
checks. The page-size selector is passed unchanged to `dmaAllocMap`; no cache
attribute is changed.

Ownership is published before the first PTE write. A PTE or kernel-map failure
therefore leaves the mapping and its backing reachable for the existing
checked retry path. This change does not add a global cache flush and does not
claim that the physical rendering fault is fixed. It enables the exact native
mapping contract needed to test whether the previously rejected page was the
missing synchronization or query-result buffer.
