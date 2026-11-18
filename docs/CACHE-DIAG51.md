# cache51 checked auto-unmap trace

cache50 proved that the cached 4 KiB sysmem view can be released without
releasing its root or sibling. A separate 512 KiB class-0x40 VideoMemory map
still leaves the source descriptor at three references and two children.

cache51 does not change release behavior. It logs the checked inter-mapping
counts at each resource pre-free, the exact mapper, mappable, context, address,
size, and descriptor-presence values passed to automatic unmap, and the
returned status. The trace distinguishes three cases before the next behavior
change:

* the VideoMemory back-reference reaches `serverInterUnmap` and succeeds;
* it reaches unmap and fails while the checked owner remains;
* the resource graph no longer contains the back-reference even though the
  descriptor children remain.

The physical run remains limited to the existing TU102, one LX hardware draw,
stable log collection, and return to Recovery55.
