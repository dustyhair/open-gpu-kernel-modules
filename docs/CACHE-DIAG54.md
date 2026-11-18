# Cache54 checked-leaf diagnostic

Cache53 removed the retained-list ordering failures.  The remaining physical
teardown failure is one exact 256 KiB WC mapping whose selected checked unmap
reaches `gmmuRetirePteEntriesChecked` and returns `NV_ERR_NOT_SUPPORTED`.

Cache54 adds stage-only diagnostics to `mmuWalkFillInvalidChecked`:

- `W00`: unsupported walk/input/staging/ATS shape;
- `W01`: level-instance search failure;
- `W02`: missing or short instance backing/tracker;
- `W03`: unsupported tracked entry state;
- `W04`: checked PTE writer failure/progress.

No return value, tracker update, retry rule, ownership rule, channel/GR guard,
or hardware operation is changed.  In particular, an uncertain checked write
remains retained and is not reissued.
