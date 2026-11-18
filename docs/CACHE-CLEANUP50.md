# Cache50 ordered cached-page view release

Cache49 recorded the retained 4 KiB view and every predicate used by its
policy.  The view itself was an unallocated, reference-one, childless cached
system-memory descriptor.  Its root was otherwise valid but had three
references and two children.  The former policy admitted only two references
and one child.

This revision admits that exact cached one-page state.  The checked PTE and
TLB teardown and channel-idle gate still run before `memdescDestroy(view)`.
Destroying the selected child changes the root from 3/2 to 2/1, so the root
and the unrelated child remain alive.  The existing 2/1 state still works.
Four-or-more references, write-combined and uncached variants, size mismatch,
and every other existing policy failure remain rejected.

This is a cleanup candidate, not runtime acceptance.  The hardware test must
show that the retained mapping, dependent memory resources, pending-free
assertions, and P04/P05 markers all clear through the normal close path.
