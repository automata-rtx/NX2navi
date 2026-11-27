# Area-history diagnostic workspace

This detached checkout is based on WIP 10, commit `338adb588f5a26501a29d66159600aaa31e9a413`.
The user explicitly requires this work to remain diagnostic-only. Do not merge, cherry-pick,
commit or push it to `improvements` or `main`. Do not replace the playable installation,
desktop shortcut, version label, settings or personal saves with this executable.

The local executable is built under `../area-history-diagnostic-build/`. Only that build
defines `AREA_HISTORY_DIAGNOSTIC`. It also requires `NX2NAVI_AREA_DIAGNOSTIC` to name a
private command directory before diagnostic input or clock control becomes active.
The unmodified WIP 10 runtime objects and lifted game objects are reused read-only.

See [the diagnostic procedure](tools/area_history/README.md). Compilation and offline
checks do not establish in-game correctness. No game run was performed during initial
implementation. Validate the clock, return entrance, movement alignment and camera turn
before accepting performance comparisons.
