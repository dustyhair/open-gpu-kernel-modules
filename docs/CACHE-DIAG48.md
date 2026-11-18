# Cache diagnostic 48

Cache47 proved that the later cached 4 KiB mapping reaches and completes the
new lower checked teardown.  The remaining cached 4 KiB mapping never enters
`dmaFreeMapping_GM107`, so its `NV_ERR_NOT_SUPPORTED` originates in the
high-level local-system unmap path.

This diagnostic records the exact mapping, ownership, phase, and channel-gate
state and labels each possible failure stage.  It changes no admission,
ordering, mapping, cache, PTE, TLB, or release behavior.  Cache48 is not a
cleanup or runtime candidate.
