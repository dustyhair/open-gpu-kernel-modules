# Cache cleanup 44

Cache43 proved that the exact cached 4 KiB kernel mapping request uses the
reviewed local mapping path.  Its first physical run also proved two missing
pieces in the corresponding release path.

The unmap admission accepted only the older `0x10` and `0x30` cached shapes.
It rejected the newly admitted `0x130` shape before the checked PTE, ledger,
TLB, kernel-view and owner-release transaction.  Cache44 recognizes the same
one-page cached shape on unmap and sends it through that existing checked
transaction.  Other page selectors, sizes, flags and cache policies remain
unsupported.

The active VAS guard also treated the channel group's one list reference as an
unknown second borrower.  A normal explicit one-channel group holds exactly
that reference until `kchangrpRemoveChannel` runs in the destructor.  Cache44
accepts only the observed two-reference shape with one group, one list node
and the exact channel pointer.  It does not lower or overwrite the count.

A channel still blocks a direct live unmap.  During resource-tree teardown,
the channel must already be on the client's pending-free list.  Only then does
the guard use the existing checked channel retire record to issue the real
disable RPC and synchronous idle wait.  Mapping state is unchanged until all
matching channels acknowledge idle.  Partial disable or idle progress stays
owned and retryable.

Internally allocated channel groups remain outside this change.  Their nested
group-free status is still discarded by the legacy destructor path, so they
remain a separate runtime blocker rather than being treated as successful.
