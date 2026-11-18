# Active cleanup38 scope

cleanup38 applies the ZBC allocation fence at every direct
`memmgrAllocHwResources` caller. The rollback-managed general path still
checks before setting its acquired-resource flag. The two direct paths that
can carry requested ZBC kind and attributes now check the same per-device
owner, as do the skip-ZBC and alignment-only paths for complete coverage.

Automatic CPU unmap now preserves errors only when
`memAdmitSysmemCpuUnmapChecked` selected the checked mapping. Legacy behavior
remains unchanged for unselected mappings. Disable-only cleanup returns the
selected failure through RMAPI, and a later disable pass may revisit the
already-disabled client to finish the retained mapping rather than failing
before the retry walk.

This remains a bounded physical experiment. It does not establish generic
VideoMemory, ZBC, RUSD, GPU, or Resource Server lifetime correctness.
