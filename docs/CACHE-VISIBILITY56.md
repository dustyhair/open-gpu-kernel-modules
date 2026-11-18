# Cache visibility 56 diagnostic

Cache55 fixed checked teardown of the observed 256 KiB write-combined system
memory mappings. It did not fix the repeatable partial `glClear` readback that
began when those mappings were first admitted.

This successor changes no cache policy and adds no fence. It records:

- the installed first and last GPU PTE fields for each selected mapping,
  including physical address, aperture/volatile flags, kind and page size;
- the allocation's CPU/GPU snoop policy; and
- the first/last CPU PFNs and the driver's verified primary/KPM cache ledgers
  when the same allocation is exported to userspace.

The effective userspace PTE remains a separate live observation. The next
probe must compare `glClear` and `glClearBufferfv` with the same state and
completion sequence, record mismatch coordinates, and sample through a second
FBO. A fence belongs at the actual producer/publication boundary only if that
evidence proves a missing WC drain.
