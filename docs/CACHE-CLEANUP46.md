# Cache cleanup 46

Cache45 reached real NVIDIA EGL/GLSL rendering on the RTX 2080 Ti.  Its final
cleanup repeatedly retained one exact local system-memory mapping: a cached
4 KiB, kernel-mapped, GPU-snooped page with flags `0x130` and DMA address
`0x41b0000`.

The high-level checked unmap already owns that exact shape and sets
`checkedPteTeardown` after the channel-idle gate.  The lower
`dmaFreeMapping_GM107` transaction, however, admitted only the earlier
256 KiB write-combined shape and therefore returned `NV_ERR_NOT_SUPPORTED`
before changing a PTE.

Cache46 extends only that lower transaction's admission to the authenticated
4 KiB shape.  It uses the same checked leaf invalidation, bus flush and TLB
invalidation sequence.  A definite failure is retryable without repeating an
acknowledged leaf change; an uncertain PTE write remains retained and is not
retried.  The existing 256 KiB WC contract is unchanged.  Other flags, sizes,
cache modes, offsets, P2P mappings and address shapes remain unsupported.

This change does not by itself certify renderer cleanup.  The physical retry
must still show that the retained map, framebuffer objects, channels and
pending-free list all drain without assertions before cache46 can be accepted.
