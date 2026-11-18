# Active cleanup39 scope

cleanup39 adds one keyed, post-TLS completion record to the selected TU102
RUSD free path. `RTX615_CLEANUP39 R15` is emitted only after the checked
device-memory teardown returned `NV_OK`, the descriptor reference was removed,
and the wrapper's `pMemDesc` pointer was cleared. The record includes the
client and resource handles, successful btree unlink, descriptor reference and
duplicate counts, constructed state, the cleared pointer predicate, and the
exact active TLS client/resource context.

`RTX615_CLEANUP39 R16` follows `objDelete` and the Resource Server wrapper
pointer clear. `R17` follows successful resource-reference destruction and
records whether the same handle still appears in the client resource map.
Both use handles saved before destruction and do not dereference the deleted
wrapper or resource reference.

The lookup is read-only and does not change the return status. This change
does not accept `NOT_FOUND`, weaken an ownership check, or add a new cleanup
retry. The existing cleanup38 behavior is otherwise unchanged.

Together the three markers prove completion of this selected wrapper commit,
object deletion, and resource-map removal. They do not prove generic RUSD,
Resource Server, GPU, or driver teardown.
