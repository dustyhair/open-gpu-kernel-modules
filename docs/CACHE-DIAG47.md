# Cache diagnostic 47

Cache46 retained one distinct cached 4 KiB mapping after the selected channels
eventually drained.  The checked lower teardown returned
`NV_ERR_NOT_SUPPORTED`, but the existing log did not identify whether the
rejection came from VAS shape, ledger identity, page-table level, or the later
invalidate phase.

This diagnostic adds stage and shape logging around the already-checked leaf
retirement.  It does not change admission, ordering, retry, PTE, ledger, cache,
or TLB behavior.  It also records the exact memory-descriptor reference count
behind framebuffer-free reject 9.  Cache47 is diagnostic-only and cannot be
accepted as a cleanup or runtime result.
