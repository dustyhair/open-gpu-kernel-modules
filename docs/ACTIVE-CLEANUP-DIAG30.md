# Active cleanup diagnostic 30

Experiment29 proved that exact active leaf channel groups can complete remote
free. It removed the P02 failures but did not remove the pending-free failures.
The next first failures were a SystemMemory CPU unmap at P04C and active
VideoMemory at P05.

This successor changes no admission or cleanup behavior. It records the
SystemMemory mapping flags and owner fields evaluated by the existing checked
unmap gate. It also records the VideoMemory registration and duplicate-list
fields evaluated after the exact PMA and reference checks. If an active
VideoMemory free still has a channel on the same GPU, the diagnostic records
that channel handle before returning `NV_ERR_STATE_IN_USE`.

These logs contain RM handles and numeric shape fields, not user data. A full
native build and one retained hardware run remain required. No log value is a
completion signal by itself.
