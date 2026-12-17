# Cache cleanup 57: exact four-page WC map

Cache56 exposed the final rejected WC46 request in the live graphics path. It
is a four-page, write-combined local-system allocation with length `0x4000`
and flags `0x120` (kernel mapping plus explicit 4 KiB pages). It is neither the
existing 256 KiB WC shape nor the cached single-page shape.

This change admits only that exact descriptor shape. Map, unmap, and checked
leaf teardown share the same constraints: zero offsets, zero `flags2`, exact
root and view lengths, 4 KiB alignment, no range overflow, and
`NV_MEMORY_WRITECOMBINED`. Near misses remain rejected.

Rollback after a failed CPU kernel-map now takes the same checked channel
admission and leaf teardown path as a fully mapped request. Admission failure
leaves the teardown flag clear so an identical retry repeats the barrier. The
exact four-page shape is also rejected for sparse VASes, where the allocator's
ordinary sparse path does not implement this checked leaf teardown.

Allocation-level sparse reservations are checked independently of the global
VAS flag before publication. An unfinished checked leaf teardown also repeats
channel admission on every `UNMAP_SENT` retry until its PTE write is complete;
completed PTE and ledger phases remain durable and are not replayed.

The regression test compiles the production predicates and rejects changed
flags, lengths, cache types, offsets, descriptor sizes, page sizes, alignment,
and overflow. The DMA failure-path helper was moved into a private
implementation header so the existing host-side teardown test continues to
exercise the production code rather than a copy.

Live qualification subsequently completed a 64-bit Windows Quake II RTX 1.8.1
workload through Proton 11 in the SmartOS LX zone on an RTX 2080 Ti. The
machine-readable qualification and its external evidence pins are under
`.smartos-integration/exec09/`.
