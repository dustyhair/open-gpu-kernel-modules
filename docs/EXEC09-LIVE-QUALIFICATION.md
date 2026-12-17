# EXEC09 live qualification and release handoff

## Productized milestone

Commit `a3171dcd386cea8ee2fe9e34bef5ead228fba236` contains the final exact
four-page WC mapping admission. The retained live evidence proves that a
SmartOS candidate on the physical RTX 2080 Ti ran the Windows x86-64 Quake II
RTX 1.8.1 workload through the custom Proton 11 tool in an LX zone. It does
not independently prove that the loaded kernel module was built from that Git
commit; this source-to-runtime binding remains an explicit release gap.

Version 1 is an immutable historical observation contract. Its verifier reads
the pinned blobs from that Git commit, so it remains reproducible from a later
descendant checkout without pretending that later rollback hardening was part
of the observed live module. A successor qualification must use a new contract
and fresh source-to-runtime evidence.

The observed path created a Vulkan ray-query device, reported FP16 support,
loaded the Windows game DLL, entered `Outer Base`, rendered `demo1`, completed
two in-engine `timerefresh` samples per treatment, and tore down without an
NVIDIA Xid or Vulkan device loss. The two qualified means were 175.616028 FPS
and 175.703568 FPS with a requested 1280x720 window. The workload logs do not
independently emit the realized output geometry, so resolution remains a
request-bound identity rather than an observed display measurement.

This is stronger than a screenshot or process-presence check: it binds exact
game, Proton, shim, driver-source, workload, output, and recovery evidence.

## Repository assets

- `.smartos-integration/exec09/qualification-v1.json` is the release contract.
- `tools/exec09/verify_qualification.py` verifies source pins, evidence pins,
  milestones, arithmetic, and the synchronization conclusion.
- `tools/exec09/run_q2rtx_sync_ab.sh` reruns one pinned workload treatment in
  an already-qualified graphics session.
- `kernel-illumos/tests/dma/test_vmm_four_page_wc.py` exercises the final
  production predicates and their near-miss rejection behavior.

Run the offline release checks from the repository root:

```sh
make -C kernel-illumos/tests/dma check
python3 tools/exec09/verify_qualification.py
python3 tools/exec09/test_verify_qualification.py
python3 tools/exec09/test_validate_q2rtx_logs.py
python3 tools/exec09/test_run_q2rtx_runner.py
python3 tools/exec09/test_validate_snapshot_tree.py
python3 tools/exec09/test_check_log_writers.py
python3 tools/exec09/test_regular_file.py
bash -n tools/exec09/run_q2rtx_sync_ab.sh
```

The contract-only verifier reports external evidence as unverified. To verify
the retained evidence archives too, provide both directories as documented in
`.smartos-integration/exec09/README.md`.

The successor runner captures the game console, Proton log, and workload
stdout/stderr through three non-seekable FIFOs. Trusted collectors are the only
writers to the corresponding root-owned regular capture files, and all three
must reach EOF within a bounded deadline before their bytes are accepted.
Reviewed input symlinks are materialized as independent regular copies before
launch, then the tree is checked again after output creation and immediately
before execution. Final log validation, exact-inventory relative-manifest
generation, publication, and post-publication revalidation use
descriptor-first, nonblocking regular-file reads and require a single link.
An independent process- and task-level `/proc` descriptor census fails closed
if any required inventory or `fdinfo` record is unavailable.

## External evidence custody

Raw live logs and screenshots stay outside Git. Their evidence manifests are
bound in the qualification contract:

| Evidence set | Manifest SHA-256 |
|---|---|
| Proton/Q2RTX live result | `00202bcee7863c322587629f77648bf46de99f9fca095d0fb4456ba935eadc94` |
| Synchronization A/B | `df4e164e74ae4fbe3d7fb0fd3dc749e591d498f42224f1401046cdd755b7e7c2` |

Keep those archives in independent storage and verify them before using their
results in a release decision. External verification emits a combined snapshot
SHA-256 over the exact bytes captured from both archives. Preserve that value:
the result attests the immutable captured snapshot, not future state of mutable
source directories.

## What is not qualified

- The installed Proton/Wine has no ESYNC path. The requested ESYNC treatment
  also used server-side synchronization, so the approximately 0.05% delta is
  noise, not an ESYNC result.
- `/dev/ntsync` is absent; NTSYNC requires a separately reviewed kernel/device
  implementation.
- The PE32 graphics path still has a separate first-submit/device-mapping
  defect.
- Physical audio and persistent input handling were not part of this run.
- Run 04-A initially stopped at a live-process HOLD. Later process evidence
  established that both Q2RTX tasks were zombies; that manual reconciliation
  is part of the result and must not be omitted.
- The workload runner assumes a separately qualified zone, PCI view, Xorg
  session, LX gate state, runtime, and recovery procedure. It intentionally
  does not mutate those facilities.

## Recovery obligations

After evidence collection, a release operator must reconcile exited Wine and
Q2RTX tasks, restore all six experimental LX gates to zero, stop the task Xorg,
Openbox and session D-Bus processes, unmount and remove the synthetic PCI LOFS
view, reboot the LX zone, verify normal `sysfs`, verify no Steam/Proton/Q2RTX
process remains, and review host NVIDIA Xid evidence. If the session modified
the Steam runtime, restore all three pinned originals; if it created a
temporary `/dev/shm` mount, remove it. The workload runner does not perform or
attest those recovery actions.

## Release discipline

Treat the Git commit, qualification JSON, and external evidence manifests as
one release unit. The v1 result is an observed workload pass with source
binding unproven, not a deployable image receipt. Any changed driver source,
Proton binary, game binary, shim, or evidence digest requires a new
qualification version rather than editing this result in place.
