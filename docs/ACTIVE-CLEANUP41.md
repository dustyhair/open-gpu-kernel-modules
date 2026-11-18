# Active cleanup41 checked WC unmap

cleanup40 proved that the exact 256 KiB write-combined system-memory map is
needed by the NVIDIA EGL path. It also exposed an unsafe teardown boundary.
The active client reached `kchannelAdmitVaRetireChecked`, which rejects every
non-null VAS while the client is active. The generic lower unmap removes the
VAS mapping ledger before a fallible page-table operation, and its void walker
path can release page-table backing after an uncertain write.

cleanup41 adds a narrow transaction for the same reserved, non-sparse,
single-GPU 256 KiB WC mapping. The client must be active, the exact VAS must
have no same-client or foreign channels, and the API write lock and global GPU
lock must be held. It does not disable or re-enable scheduling.

The transaction writes invalid leaf PTEs through the existing synchronous GSP
MEMSET control. Tracker state changes only after the complete range succeeds.
The mapping ledger is then removed, followed by the existing checked TU102 TLB
invalidation. Each completed phase is recorded in the mapping owner. A ledger
failure retries without rewriting PTEs, and a TLB failure retries only the TLB
operation. A failed or uncertain PTE control pins the owner and is never
resent. Page-table backing is not freed by this transaction.

Other cache policies, sizes, sparse mappings, non-reserved mappings, and the
previously rejected 0x130-byte requests remain outside this path. cleanup41
does not establish generic GPU idleness or enable the separate GR retirement
experiment.

Before a physical run, the source verifier, fault model, native rebuild, full
provider closure, and import audit must pass. The hardware gate is one fresh
EGL process with Recovery55 armed. Acceptance requires exact pixels, successful
cleanup of all selected mappings, no retained mapping owner, and a clean return
to Recovery55.
