# Active cleanup diagnostic 32

Parent: `317bf203ea1e49bdf95d880ae3181c1e67d435bc`

The second physical EGL process rendered the expected RTX pixels, but its
stable post-close log contained three P05 rejections, two P06 rejections, and
one `pendingFreeList` assertion. The earlier five-second log snapshot was
premature and is not acceptance evidence.

This change adds logs only. It does not admit a new resource shape, alter a
return code, dequeue a failed resource, or suppress the assertion.

`RTX615_CLEANUP32 V10` reports the first failed predicate in the existing
VideoMemory preflight. Predicate IDs preserve the old short-circuit order:

1. native device exists
2. confidential compute disabled
3. SLI disabled
4. broadcast mode disabled
5. non-zero-FB GPU
6. memory descriptor exists
7. FB address space
8. `Allocated == 0`
9. descriptor `RefCount == 1`
10. no child descriptors
11. no parent descriptor
12. no IOMMU mappings
13. one subdevice allocation
14. no subdevice descriptors
15. no MemData
16. no MemData release callback
17. no destroy callback
18. no internal mapping
19. no standby buffer
20. not deferred
21. PMA record exists
22. PMA reference count is one
23. Device owner exists
24. heap exists
25. heap PMA exists
26. Memory and descriptor heap agree
27. heap owner is live
28. no custom heap
29. no hardware resource
30. no kernel virtual mapping
31. Memory reference count is one
32. no static BAR1 refcount contract
33. no CPU mappings
34. no back references
35. no child resources
36. no dependencies
37. no reverse dependencies
38. no mappable inter-map back references
39. no context inter-map back references
40. no inter-map contexts

`RTX615_CLEANUP32 V11` reports the existing btree lookup and identity checks.

`RTX615_CLEANUP32 S10` reports an ownerless `RM_USER_SHARED_DATA` wrapper. It
records API-lock ownership, equality with the GPU-owned shared-data descriptor,
the descriptor allocation state, and resource graph counts. `S11` and `S12`
record the unexpected owner-present and shared-wrapper paths if either occurs.

The pending-list assertion remains intact. A failed free prologue returns
before the resource leaves the per-client pending list, so the assertion is
likely a consequence of the P05 and P06 failures. The next physical run must
confirm that ordering rather than infer it from source alone.
