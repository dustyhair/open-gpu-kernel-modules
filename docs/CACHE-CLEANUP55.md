# Cache cleanup 55: checked adjacent page-table instances

The physical cache54 trace proved that the selected 256 KiB WC mapping spans
two adjacent MMU page-table instances.  The existing checked leaf helper found
the first instance (`0x41d0000..0x41fffff`) and rejected the requested end
(`0x420ffff`) before issuing a write.

The SunOS-only checked helper now performs two passes.  The first verifies that
every byte of the requested range belongs to a contiguous instance with real
memory, a tracker, in-bounds entry indices, and only PTE/INVALID states.  The
second submits one synchronous checked write per instance and publishes tracker
state only after that instance reports complete progress.  A gap or unsupported
shape changes nothing.  A later writer failure retains the mapping owner; only
already acknowledged chunks are marked invalid, so software state describes
the hardware work that actually completed.

This does not add a retry-as-success rule, infer TLB completion, relax any
lifetime predicate, or enable the sealed GR experiment.  The caller still owns
the later invalidate, ledger, mapping, cache, and backing-release phases.
