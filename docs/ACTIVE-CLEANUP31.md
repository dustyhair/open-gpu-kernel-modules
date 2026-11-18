# Active cleanup31

This checkpoint narrows two cleanup failures observed in the single
completion28 hardware probe.  It does not relax the existing channel, mapping,
dependency, or pending-free gates.

The direct SystemMemory CPU-unmap path now admits the observed user mapping
only when `osFreePagesCheck(m, 1)` proves that RM is the sole remaining native
allocation owner.  File mmap contexts and every devmap mapping hold their own
native reference.  The illumos user-unmap hook is a no-op, so a failed native
reference check leaves the Resource Server mapping linked for retry.

PMA-backed VideoMemory now carries illumos-only backing-wide provenance in
`PMA_ALLOC_INFO`.  Successful non-copy construction marks an exact local
`NV01_MEMORY_LOCAL_USER` owner.  Any FB registration attempt changes the state
to uncertain before the RPC; only an acknowledged RPC changes it to
registered.  This prevents a duplicate wrapper or a failed registration from
being mistaken for a never-registered local allocation.

Local-only retirement requires the original client/parent/memory identity,
single PMA and descriptor ownership, the exact device btree node, a live PMA
heap, no mappings/dependencies, and the existing channel exclusion.  It sends
no fabricated remote FREE.  Registered retirement retains the existing
checked remote FREE path.  Both modes detach metadata before the existing PMA
handoff, and the retire record is completed only after `memmgrFree` returns
`NV_OK`.

The provenance field changes an internal illumos RM structure.  The complete
dependent native object closure must be rebuilt; objects from diag30 must not
be combined unless their dependency files prove they were rebuilt against the
new `heap_base.h`.

This remains an experiment pending authenticated native build, one
Recovery55-armed hardware run, and clean resource/driver teardown evidence.
