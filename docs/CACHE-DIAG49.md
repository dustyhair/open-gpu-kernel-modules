# Cache49 retained-view policy trace

Cache48 proved that the retained 4 KiB mapping for mapper `0xcaf0000a`
stops in `_vmmLocalSysViewCheckPolicy` before channel retirement or lower PTE
teardown.  A later mapping with the same public shape completes the full
teardown route.

This diagnostic revision records every predicate used by the view and root
policies only when that policy rejects a mapping.  It does not change policy,
ownership, teardown order, or return status.  The trace is intended to select
the next narrow behavioral fix from observed state instead of weakening the
reference and child-descriptor checks.
