# Active cleanup36 scope

cleanup36 narrows cleanup35 before physical execution.

The selected VideoMemory path now requires the exact canonical `0x0000ffff`
hardware-resource ID, local-only ownership, scrub-on-free, and no
`PMA_ALLOCATE_NO_ZERO`. A last-reference ZBC release marks the GPU/index as
pending before the firmware request. New ZBC allocation on that GPU fails
while the request is ambiguous. Only an acknowledged retry decrements the
host count and clears the pending mark.

The selected RUSD path returns the native drain error while the devmap owner
remains. It no longer tells Resource Server that an unchecked unmap may use
the legacy mapping-removal path. Poll removal remains in the free prologue,
but descriptor-reference consumption and metadata detach wait until Resource
Server has installed the destructor TLS context. A TLS failure restores the
pending-free entry and leaves the wrapper, descriptor pointer, and mapping
owners intact. The final commit clears the wrapper descriptor pointer after
dropping its one reference.

This remains a bounded physical experiment. It does not establish generic
VideoMemory, ZBC, RUSD, GPU, or Resource Server lifetime correctness.
