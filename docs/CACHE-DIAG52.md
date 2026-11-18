# cache52 explicit map40 unmap trace

cache51 showed that the 512 KiB VideoMemory map's resource-graph entries are
gone before the mapper or source reaches checked free, while the source memory
descriptor still has two children.

cache52 keeps behavior unchanged and traces the earlier explicit inter-unmap.
It records the selected mapper decision, mapping and request ranges, the
`clientInterUnmap` result, the map40 CLI state, the lower `dmaFreeMap` result,
and descriptor parent counts immediately before release.

The trace determines whether the graph loses its owner after a failed lower
unmap or whether a successful unmap releases a different descriptor child.
Only the existing TU102, one LX draw, stable log collection, and return to
Recovery55 are in scope.
