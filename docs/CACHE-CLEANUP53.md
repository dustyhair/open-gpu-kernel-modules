# Cache53 target-last scheduling

Cache52 proved that the explicit framebuffer inter-map unmap completed and
released its descriptor successfully.  The first video-owner free attempt was
premature: other retained entries still existed, and the same video objects
later passed their unchanged checked lifetime predicates after those entries
retired.

On SunOS only, cache53 enforces the resource-server's existing rule that a
nonrecursive explicit target is freed last.  If that target reaches the head
while more pending entries remain, it is moved to the tail without invoking
its free prologue.  Recursive ordering and sole-target behavior are unchanged.
Any failure while draining another entry remains caller-visible and retained.

This does not relax video, channel, DMA, cache, mapping, GSP, or GPU-completion
requirements.  It changes only scheduling of already-pending resource refs.
