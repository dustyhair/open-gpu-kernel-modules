# Cache cleanup 45

The cache43 trace showed two legacy renderer channels whose channel groups are
allocated internally by RM.  The channel destructor removes the channel from
its one-channel group and then calls `RM_API::Free` for the group, but the
destructor is void and discards that nested free result.

Cache45 does not make that nested call successful by assumption.  It supports
only an RM-allocated, exclusive group that is already owned by the same
client's pending-free transaction.  The checked channel prologue retains the
existing channel record, performs the acknowledged disable, idle and remote
free phases, and records that the group free must remain deferred.

The channel destructor then removes the channel from the group as before but
does not issue the nested group free.  It clears only the dying channel's
borrowed group pointer.  The resource server still owns the group reference in
its pending-free list and processes it after the high-priority channel, where
the group free status can propagate through the ordinary checked loop.

An internal group that is not pending, belongs to another client, or has more
than one shared owner remains unsupported.  No group is fabricated, detached
from the resource map, or reported free before the outer server completes it.
