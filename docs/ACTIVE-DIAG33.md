# Active cleanup diagnostic 33

This successor keeps cleanup32's admission and failure behavior unchanged.
It records the two fields needed to decide whether the observed renderer
wrappers can use a checked retirement path.

`RTX615_CLEANUP33 V12` records the complete `HWRESOURCE_INFO` sidecar for a
VideoMemory object rejected by cleanup32 predicate 29.  It also records the
descriptor hardware-resource ID, decoded comptag ID, canonical sentinel test,
PTE kind, ZBC-kind predicate, ZBC-refcount skip flag, and scrub-on-free state.
No hardware resource is released or admitted.

`RTX615_CLEANUP33 S13` records the exact RM_USER_SHARED_DATA wrapper shape:
its Memory reference count, parent device and subdevice shape, device btree
identity, duplicate-list identity, object poll mask and interval, GPU-global
poll state, and the GPU-owned internal mapping.  It does not change polling,
descriptor references, btree state, or destruction.
