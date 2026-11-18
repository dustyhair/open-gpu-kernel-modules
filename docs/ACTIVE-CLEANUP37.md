# Active cleanup37 scope

cleanup37 closes two remaining cleanup36 ownership-loss paths.

The ZBC ambiguity flag now belongs to the attached `nv_priv_t`, so a new GPU
object starts with clear state. Allocation checks the flag before entering the
HAL call that the caller treats as having acquired hardware resources. A
blocked allocation therefore cannot run the legacy hardware-resource rollback
and decrement the retained owner's ZBC count.

On SunOS, automatic CPU unmap no longer removes a Resource Server mapping
after `serverUnmap` reports failure. Disable-only client cleanup propagates the
failure and leaves the mapping record and native tokens linked. The normal
free path also refuses to enter `resPreDestruct` if a selected checked mapping
somehow remains after the free prologue.

This remains a bounded physical experiment. It does not establish generic
VideoMemory, ZBC, RUSD, GPU, or Resource Server lifetime correctness.
