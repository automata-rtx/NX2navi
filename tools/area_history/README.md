# WIP 10 area-history experiment

Purpose: determine whether visiting areas changes the cost of the same Kakariko route.
This is a local diagnostic tool, not a performance fix or a release candidate. Never promote
this checkout to improvements/main. The public VERSION remains unchanged.

## Conditions

Each condition starts a new process from the same private copy of the Kakariko benchmark
save. The executable, DLLs, INI, graphics settings, save hashes and reference must match.

* **Fresh:** align at the captured starting point, restore the clock and run the route.
* **Tour:** use normal game transitions to visit 2–12 explicitly selected destinations.
  Each visit waits a fixed game-time interval, pans the normal camera, waits another two
  seconds and records resource totals. Return to Kakariko in the SAME process, align and
  run the identical route. No save reload, restart, cache flush or resource purge.
* **Idle:** remain in Kakariko for the measured tour wall time, then align and run the route.
  This separates elapsed time from the history of loading different areas. Do not score
  the idle wait as gameplay performance.

The tour's waits are fixed, not “wait until all uploads stop”: the latter could conceal
resource churn. A named entrance must exist exactly; fallback spawns, failure to arrive,
large position errors and timeouts stop the experiment. The operator selects destinations
from the catalog read from the user's game files, avoiding boss/event rooms and unsafe
spawns. Tour configuration is not guessed from area display names.

## Starting state and route

Calibration captures Link's position, the normal rendered camera position/direction and
the day clock within the first 30 seconds after loading the benchmark save. It also exports
the exact teleport catalog and nearby return entrance candidates. Keep these under ignored
build storage; they are derived from the user's game data.

Alignment walks Link through normal physics, approaching the final position from behind
the reference facing direction, then adjusts the normal camera with right-stick input.
It never writes an actor transform or substitutes a free camera. It requires 0.12 m
horizontal error, 0.15 m vertical error, 0.25 m camera-position error and about 0.23 degrees
of yaw/pitch error, stable for half a second. These controls remain subject to in-game
calibration: deadzones, camera collisions and terrain can make alignment fail. The failure
must be resolved, not silently accepted or relaxed to get a performance number.

The existing `frame_rate_day_host` hook exposes the clock object. The lifted time-update
function stores the per-update delta at +0x3c and accumulates seconds of day at +0x28,
wrapping at 86400. The diagnostic writes only +0x28, on that game's update thread, after
range checks; special forced-time mode is rejected. It does not rewrite arbitrary memory,
saved flags, weather, NPCs or renderer resources. The clock starts 240 game seconds before
the reference, then advances normally to the target; the route starts within six game
seconds of it. Verify actual sunlight/time and normal clock progression in the first
correctness session. Equal clock time does not guarantee identical NPC/weather state;
compare draw/resource counts and route images only if later screenshot permission is given.

The measured input is 15 seconds of full forward stick, 0.5 seconds stationary, then full
right stick until the observed camera has turned approximately 360 degrees. Durations use
the existing world/game clock, not an external sleep that extends the input across a hitch.
Camera jumps, wrong-direction rotation and missing telemetry invalidate the route.

## Recording and overhead

Normal presentation, physical controller polling and full FPS overlay remain enabled.
The test overrides DLSS Quality, FG2X, unlimited FPS and one-frame-ahead OFF. There are no
desktop/window inspection APIs or screen captures in this controller. Focus and FG status
are audited from the game's own log.

Route samples (position/camera/time) are buffered in a bounded allocation and written AFTER
the movement-end marker. There is no command-file polling, resource census, compression or
controller response writing during the scored route. A few transition markers still go
through the existing asynchronous logger. Read-only camera telemetry uses a short mutex;
both conditions must use the same diagnostic executable.

The flight recorder retains 7200 compact frame records in memory, with its original fixed
texture-event ring. Periodic/spike dumps and thumbnails are disabled. One explicit dump
is triggered after route end, with the recorder's normal 30 post-trigger frames. Continuous
host present-return timing supplies independent delivery evidence. Resource counts, VRAM
budget/usage and process/system commit are sampled only at unscored phase boundaries.
An incomplete frame or texture-event ring is rejected, not represented as complete data.

The analysis reports rendered average/median FPS, reciprocal p95/p99/p99.9 frame times as
5%/1%/0.1% lows, whole-route/walk/opening-ten-second windows, fence/upload/pipeline counters,
texture-drop reasons, and presentation queue age. Queue age is not physical scanout or
GPU execution time. The resource snapshots remain alongside the analysis for lifetime work.

The comparison also checks half-second trajectory samples. Differences over 0.75 m player
position, 1.25 m camera position or 2 degrees direction reject a direct comparison. Draw
counts are reported, not forced to match: extra work is what this experiment investigates.

## Commands (run later, only with game-run authorization)

Use the available Python interpreter with `-B`. Paths below are relative to this checkout.

```text
python -B tools/area_history/build.py --check-disabled
python -B tools/area_history/test_control.py
```

`session.py` prepares only unless `--launch` is explicitly supplied. It creates private
benchmark saves, links the installed game/shader directories and shares the existing
pipeline-cache path from the copied INI. DLLs use file symlinks when available, otherwise a
bounded temporary copy. No shader/game-data duplication, personal-save changes or installer
changes occur. Shared caches can be updated by the game and are never deleted by cleanup.

```text
python -B tools/area_history/session.py calibration --condition calibrate --reference ../area-history-reference.json --launch
python -B tools/area_history/session.py fresh-1 --condition fresh --reference ../area-history-reference.json --launch
python -B tools/area_history/session.py tour-1 --condition tour --reference ../area-history-reference.json --plan ../area-history-plan.json --launch
python -B tools/area_history/session.py idle-1 --condition idle --reference ../area-history-reference.json --idle-from ../area-history-diagnostic-runs/tour-1/condition.json --launch
python -B tools/area_history/analyze.py ../area-history-diagnostic-runs/fresh-1
python -B tools/area_history/analyze.py ../area-history-diagnostic-runs/tour-1 --compare ../area-history-diagnostic-runs/fresh-1
```

Create the reviewed plan from `places.json`. Example structure only (placeholder destinations
deliberately fail validation):

```json
{"schema":1,"visits":[
  {"area":"EXACT_FIRST_AREA","start":"EXACT_ENTRANCE","dwell_ms":10000,"pan_ms":5000},
  {"area":"EXACT_SECOND_AREA","start":"EXACT_ENTRANCE","dwell_ms":10000,"pan_ms":5000}
],"return":{"area":"REFERENCE_AREA","start":"REVIEWED_NEARBY_ENTRANCE"}}
```

The first calibration/correctness session establishes viable entrance/position/camera/clock
behavior. Its result is not a benchmark. The fresh diagnostic route becomes the paired
control; old stock/WIP10 numbers are context only because instrumentation differs.

The launcher refuses Administrator tokens, holds the existing GPU-run lock, checks for
competing game/build processes and records overlap. It closes only its own diagnostic
process; bounded forced termination after a control failure marks the run invalid. It
compresses logs losslessly after exit, verifies the result before deleting raw files, and
removes private profiles and runtime staging. Shared junctions are detached before any
recursive cleanup. Unknown links stop cleanup rather than risking their targets. Failures
retain an explicit record and cannot count as accepted performance runs.
