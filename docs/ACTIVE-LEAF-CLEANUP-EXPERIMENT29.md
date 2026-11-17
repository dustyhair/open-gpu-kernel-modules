# Active leaf cleanup experiment 29

Completion28 showed that normal EGL teardown reaches three checked SunOS free
helpers while the RM client is active. The live failures were a leaf channel
group, VideoMemory, and the channels beneath that group. Each helper rejected
the operation before its real disable, idle, or remote-free protocol because
the whole client had not been disabled.

This experiment admits only the normal leaf case under the existing RM API
write lock and GPU lock:

* A channel must have one reference and the existing supported TU102/GSP
  topology. The driver sends the real DISABLE_CHANNELS request, waits with
  IDLE_CHANNELS, and requires the channel FREE reply before local destruction.
* A channel group must have one shared reference, no channels, CPU mappings,
  back references, or children. Its remote FREE must return success.
* Active-client VideoMemory keeps every existing PMA, descriptor, reference,
  mapping, and dependency check. It can reach remote FREE only after the client
  has no channel on this GPU. The remote reply remains mandatory before local
  metadata detach or PMA release.

An uncertain or failed RPC keeps the existing retained owner and returns the
error. This change does not treat locks, reference counts, or client activity
as GPU completion. It does not admit shared memory, mapped VideoMemory, active
channels without acknowledged disable and idle, other GPUs, virtual GPUs, SLI,
confidential-compute shapes, or generic whole-client teardown.

The build and one-context hardware cleanup test remain separate gates. This
source change alone is not runtime acceptance.
