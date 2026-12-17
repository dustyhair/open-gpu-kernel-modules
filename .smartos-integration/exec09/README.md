# EXEC09 qualification contract

`qualification-v1.json` is the compact, repository-owned record of the
successful SmartOS LX / NVIDIA / Proton milestone. It binds the exact driver
implementation files, workload components, observed capabilities, performance
samples, external evidence manifests, and known limitations.

The raw logs and screenshots are intentionally not duplicated in Git. Retain
them in an evidence store under the SHA-256 manifests recorded in the
contract. A Git checkout plus those externally sealed archives is the complete
review input.

Verify the contract from the repository root:

```sh
python3 tools/exec09/verify_qualification.py
python3 tools/exec09/test_verify_qualification.py
python3 tools/exec09/test_validate_q2rtx_logs.py
python3 tools/exec09/test_run_q2rtx_runner.py
python3 tools/exec09/test_validate_snapshot_tree.py
python3 tools/exec09/test_check_log_writers.py
python3 tools/exec09/test_regular_file.py
```

That first command validates the immutable offline contract and reports
`evidence=UNVERIFIED`. Verify the retained external evidence separately:

```sh
python3 tools/exec09/verify_qualification.py \
  --q2rtx-evidence-dir ../steam-proton-20261213/exec09-proton-q2rtx-live-20261216 \
  --sync-evidence-dir ../steam-proton-20261213/exec09-proton-esync-ab-20261216
```

`tools/exec09/run_q2rtx_sync_ab.sh` is the exact-workload runner made portable
enough for a qualified successor zone. It deliberately does not create or
alter zones, LX gates, PCI views, Xorg, driver files, or game content. Those
are separate deployment and recovery responsibilities. The runner requires a
fresh per-run directory and absent source logs, takes a host-wide workload
lock, and never overwrites an earlier run. It executes root-controlled private
copies of the game tree, Proton tree, and shim, then removes those copies after
recording the exact four pinned inputs. The game console, Proton log, and
workload stdout/stderr each go through a dedicated FIFO to a trusted collector
whose regular capture is root-owned. Workload descendants therefore cannot
seek backward and erase an earlier diagnostic. All three collectors must reach
EOF within a bounded deadline. Reviewed input symlinks are replaced by
independent regular copies, and the resulting tree is checked again after log
creation and immediately before launch. Captures are frozen to root/0444 after
EOF and accepted only after an independent process- and task-level `/proc`
census finds no surviving writable descriptor and no missing descriptor or
`fdinfo` inventory.
Its log validator pins the unique Proton version, application, complete
command (including requested geometry), Q2RTX version and map, and requires
map loading before either measurement. The realized display geometry is not
present in the workload logs and is reported explicitly as unobserved. The
validator rejects ambiguous synchronization signals, preload failures,
graphics faults, and nonpositive or extra measurements. A successful run
publishes a portable relative `SHA256SUMS` containing the exact eight-file
inventory plus `decision.txt` only after both hidden candidates verify. The
decision bytes are derived from the fixed run ID rather than read back from a
mutable candidate. The manifest and final validator use
descriptor-first, nonblocking regular-file reads, require single-link files,
bind the exact captured log digests, and revalidate the published bytes before
PASS. Any missing file, late write, cleanup failure, or publication failure
revokes both public files. Raw failure evidence stays in the fresh run
directory. Host Xid review and the recovery checklist remain separate
evidence.

External verification captures every listed file twice with unchanged
metadata, validates the captured bytes, and emits one combined
`snapshot_sha256`. The PASS applies to that immutable byte snapshot. It does
not claim that an independently mutable directory will remain unchanged after
the verifier returns; retain the emitted seal with the release decision.
