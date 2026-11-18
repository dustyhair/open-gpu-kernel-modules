# Active cleanup diagnostic 34

This successor keeps cleanup33's admission and failure behavior unchanged.
It records the CPU mapping that remains on the observed RM_USER_SHARED_DATA
wrapper when the generic SystemMemory-only checked-unmap gate declines it.

`RTX615_CLEANUP34 U10` records the wrapper and context classes, resource and
private-token identity, kernel/GPU/protection fields, range, address, mapping
flags, process ownership, native sole-owner check, internal GPU mapping and
reference count, GSP registration flag, and private kernel virtual address.
The function still returns with `checked` false.  It does not call
`serverUnmap`, remove the Resource Server mapping, change polling, or release
any descriptor reference.
