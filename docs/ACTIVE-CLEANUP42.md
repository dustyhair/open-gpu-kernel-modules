# RTX615 active cleanup42

The cleanup41 physical run proved that the selected 256 KiB write-combined
maps were created and retained, but every checked inter-unmap returned
`NV_ERR_INVALID_STATE` before either `A05` or `A06`.  The active-unmap
admission required a user context to remain attached to the VAS MMU walk.
That is not a stable property of the normal split-VAS idle state.

Cleanup42 removes only that stale observation.  Admission still requires the
exact TU102, GSP, single-GPU, ordinary non-sparse VAS and valid walk/format,
the API write lock and GPU lock, no foreign channels, and no channel in the
same client using the VAS.  It records `A01` with the observed attachment
state.  The actual unmap continues to call
`gvaspaceWalkUserCtxAcquire()` before any PTE write.  Failure to acquire that
checked context leaves the PTE, mapping ledger, TLB phase, backing, and owner
unchanged.

This source change does not make cleanup or rendering accepted.  A new native
build/import audit and one recoverable physical run are required.  The
cleanup41 clear/readback discrepancy remains a separate unresolved gate.
