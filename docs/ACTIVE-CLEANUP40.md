# Active cleanup40 write-combined internal map

cleanup39 reached the NVIDIA renderer twice and completed the selected RUSD
teardown.  Both runs also exposed the same rejected internal system-memory
map.  The real root had CPU cache attribute `NV_MEMORY_WRITECOMBINED`, while
its GPU and P2P attributes were `NV_MEMORY_UNCACHED`.  Both requests mapped a
full `0x40000` byte `NV01_MEMORY_SYSTEM` root into an
`NV50_MEMORY_VIRTUAL` object with flags and flags2 equal to zero.  Cache57
supports the CPU policy, but the selected local path admitted only cached or
uncached roots and required flags `0x10` or `0x30`.  It returned
`NV_ERR_NOT_SUPPORTED` before ownership publication or a page-table update.

cleanup40 adds one separate write-combined policy.  It requires the exact
class pair, full `0x40000` byte source and destination, zero offset, zero
relative DMA input, and zero flags.  Zero flags retain snoop-disabled and
no-kernel-mapping semantics, so this path does not call `memdescMapOld()` or
create a CPU alias.  The root must still have one owner, one allocation, no
parent, no existing mapping owner, no PMA or heap owner, no callback, no
standby buffer, no deferred free, and a matching GPU.  GPU and P2P cache
attributes remain uncached.  Teardown recognizes the same policy, completes
the checked PTE and nondeferred TLB operation, and then releases the view.

The cached and uncached paths still require flags `0x10` or `0x30`.  The
watchdog hybrid continues to call only those original helpers.  Cleanup40
does not alter cache state, coerce a policy, broaden the watchdog, or treat a
failed map as success.

The first physical gate is one fresh EGL process on the exact cleanup40
module.  Recovery55 must be armed before the process.  Acceptance requires
the previously rejected write-combined map to complete, exact seeded pixels,
the cleanup39 R15/R16/R17 sequence, no retained mapping owner, and a clean
return to Recovery55.  A failure stops the run and preserves evidence.
