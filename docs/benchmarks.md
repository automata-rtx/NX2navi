# Windows performance benchmarks

Run the suite on the standard-user desktop with a build containing the compact recorder. Use Python 3.12 or newer with Pillow installed. The three routes use 3440 × 1440 fullscreen, DLSS Performance at 1720 × 720, immediate presentation, unlimited FPS, frame generation off and one-frame-ahead off. The runner checks the corresponding game log messages. Keep other branch-specific graphics and latency options at their defaults and record which ones were active. When staging a candidate, include its matching runtime DLLs and use the same installed game data, shader pack, mods and settings where possible. Keep the personal save profile separate.

On the benchmark PC the three original saves, their two account UID files and the scripts live in `build/benchmark-saves`. The approved Castle Town collage is in `build/beta1-baseline-20261116/castle-town-six-turns.jpg`. Its six reference directions are in the JSON below. The saves and reference images belong outside Git. Copies of the scripted inputs are in `tools/input/benchmark`. The suite prefers the copies alongside the saved profiles. Keep their hashes and save hashes matched across candidates.

```powershell
python tools/benchmark_suite.py --exe "PATH/TO/GAME.exe" --version "Beta 1" --revision "SOURCE_COMMIT" --saves build/benchmark-saves --reference build/beta1-baseline-20261116/01-castle-town/camera-vs-reference.json --out build/new-benchmark --runs 3
```

Use the build's actual version and commit. Supply a fresh output directory. The runner rotates Castle Town, Kokiri Forest and Hyrule Field. It waits on the driver library probe or warm-up before feeding the original menu inputs and measures the route between the movement markers. Each launch has a disposable profile. Other running games and compiler processes are checked before and during the route. Compare runs marked `comparable_fully_warm` after verifying visual acceptance. Keep any cold or interrupted runs labeled. Coordinate with other desktop users to avoid competing tests.

Newer builds emit a `library reuse: terminal` status. Only `sample-reused` passes the startup sampling check. It requires hits on recorded and prepared libraries and an independent validation sample. The report stores the status for every launch. Partial residency, repairs, missing inputs, disabled checks, unsupported devices and timeouts stay outside the warm comparison. The check measures stage-library availability at startup. First-use linked pipelines and compute work during a route can still miss.

For Castle Town, review each six-turn collage against the approved reference using stationary landmarks. NPCs can move. Check all six reversals for unintended NPC lock-on. The runner checks the camera direction vectors, retries a missed heading and drops the Castle Town set after three consecutive misses. If visual review discovers a deviation the heading check missed, exclude that attempt from the results. Delete each attempt's screenshots after review and keep the reference collage.

Every benchmark or visual comparison includes cleanup. Record which temporary files the run creates, including recorder executables staged beside the installed game. After verifying the final images or video and compact run records, delete the run's raw captures, intermediate images, disposable profiles and temporary build or recorder copies. On a failed or interrupted run, clean up its scratch files and retain the compact failure record. For staged executables, track whether this run created the file and verify its recorded hash before removal. Check each cleanup location before reporting completion. Keep the shared caches, original saves, benchmark fixtures and requested deliverables.

Each run directory holds `run.json`, `frames.bin` and a verified lossless `game.log.gz`. Compression starts after game exit. Each frame carries its application present number, interval in nanoseconds and game clock in microseconds. Whole-route scores include presents strictly after the start marker through the end marker. The Kokiri stress window is world seconds 1–8, Field is 24–32, and Castle Town is the first 750 ms of present intervals after each of six scored L2 taps. Average FPS is the reciprocal of mean interval. Median, 5%, 1% and 0.1% lows are reciprocals of linearly interpolated P50, P95, P99 and P99.9 frame times. Summarize scenes by the median of the per-run metrics and retain their ranges. Very short windows can have just one or two frames deciding the 0.1% low.

The latest Beta 1 reference on the benchmark PC is `build/beta1-frame-recorder/runs.csv` with matching `stress-windows.csv`. Filter on `comparable_fully_warm=True` (four Kokiri, four Field and three Castle Town runs). These historical runs support a comparison with past performance. A small difference inside their run-to-run variation needs stronger evidence to attribute it to a branch.

After verifying a Castle Town collage, write the verdict in that run's `camera-review.txt`. Use `excluded.txt` for a rejected attempt. The comparison tool checks the save hashes, route hashes and capture settings, then writes `comparison.csv` in the candidate directory. It includes both builds' sample counts, medians, ranges and percentage changes for all five FPS metrics in both windows.

```powershell
python tools/compare_benchmarks.py build/beta1-frame-recorder build/new-benchmark
```

## Kakariko Village draw recording experiment, November 17, 2026

WIP 7 (`1c4b2165`) is the reference for this experiment. The candidate allowed four extra workers to record existing chunks of large draw groups and allowed earlier same-frame submission around those groups. Runs 05–10 compared both changes together against the original policy in the same executable. There were three pairs, ordered control/candidate, candidate/control, control/candidate. All six used the full FPS overlay, DLSS Performance, unlimited FPS, frame generation off and one-frame-ahead off. Runs 01–04 used the overlay-off setting and are excluded here. Every scored launch reported partial startup pipeline reuse, outside the fully warm baseline criterion. The harness detected no competing game or compiler, and each camera sweep finished within 0.17° of 360°.

| Segment and measure | Control | Candidate |
|---|---:|---:|
| Whole route, average / median FPS | 77.99 / 76.44 | 79.50 / 78.77 |
| Whole route, 5% / 1% / 0.1% low FPS | 62.44 / 56.76 / 46.82 | 64.18 / 59.56 / 51.62 |
| 15-second walk, average FPS range across runs | 72.83–74.19 | 75.97–76.01 |
| Walk, gap before GPU submission / timed GPU work (ms per frame) | 6.00 / 7.26 | 5.62 / 7.28 |
| Walk seconds 4–5, average FPS in pair order | 62.62 / 68.68 / 65.76 | 68.73 / 65.01 / 72.98 |
| Walk seconds 4–5, 1% low FPS | 51.90 | 52.74 |
| Camera rotation, average / 1% low FPS | 89.97 / 71.56 | 89.83 / 68.95 |
| Camera rotation, gap before GPU submission (ms per frame) | 4.56 | 4.71 |

Values are medians of per-run measurements except where a range or individual pairs are shown. The submission gap measures time between timed GPU workloads before the next submission reaches the queue and can include untimed work.

**What repeated.** During the walk, the candidate delivered frames faster and shortened the submission gap in all three pairs. During rotation, the gap grew in all three pairs and the 1% low fell in two. This makes rotation a useful check on future changes to worker count or submission timing, even when whole-route FPS improves.

**What remains unresolved.** In walk seconds 4–5 the average FPS changed by +6.11, −3.67 and +7.22 across the three pairs. The deepest part of the dip remains. One or two frames heavily influence the 1% low in this window. Even over the full route, one control run reached a 0.1% low of 53.60 FPS, above every candidate run. The +10.3% difference between the two median 0.1% lows needs that context.

**Implication for future work.** The earlier trace modeled a 1.28 ms reduction in recording time for two dense groups if eight lanes could sustain their measured chunk costs. The benchmark measured a 0.38 ms reduction in the median pre-submission gap over the entire walk. These cover different intervals and measure different work. Use the trace to select a target, then check submission timing and delivered frames together in each affected phase. The combined result supports keeping the candidate experimental. The independent `wide` and `publish` modes can distinguish which change helped the walk or cost time during rotation if that attribution is needed.

The local per-run comparison is in `build/kakariko-group-candidate/results/Comparison.md`. Its sibling `comparison.json` retains per-second FPS, timed GPU intervals and camera measurements. The scheduling analysis is in `build/kakariko-group-candidate/Findings.md`.
