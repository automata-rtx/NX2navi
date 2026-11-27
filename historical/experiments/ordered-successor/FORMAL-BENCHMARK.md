# WIP26 and WIP27 formal benchmark

The formal lane uses the pinned WIP26 executable or the staged `resource-lookup` WIP27 child named in its build receipt. Both use the matched 3440×1440, DLSS Quality preset K profile and the same rich route, GPU, work, wait and writer recorders as the archived full replay and original NX suites. Candidate-specific probes are disabled. The executable uses its normal renderer defaults. The protected runner retains the standard-user foreground launch, GPU ownership, competing-process exclusion, commit checks and disposable saves.

On the already approved benchmark desktop, run these stages from the project root with the existing benchmark Python. Preflight and comparison are offline. Warm and score open the game through the protected runner.

```powershell
$formalBench = 'build/triforce-match/ordered-successor/bench_formal.py'
$benchPython = 'C:/Users/Andrew/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe'
& $benchPython -B $formalBench preflight --candidate wip27
& $benchPython -B $formalBench warm --candidate wip27
& $benchPython -B $formalBench score --candidate wip27
```

Omit `--candidate` for the original WIP26 lane. Warm-ups use indices 1–3 per save. Scoring requires three sealed warm-ups for its own save, then uses the next unused scored index. Compile-linked stutters and unresolved compile attribution receive a sealed exclusion with the evidence and an automatic retry. The cap is eight scored slots per save. A profile, protection, archive or route mismatch stops the run for diagnosis. Existing slots stay on disk and caches remain under the protected runner. `--scene` narrows the scope. `--index` runs only the selected unused attempt. Each launch retains the existing 1,500-second protected timeout.

The runner compresses logs and cadence data and keeps entry and movement screenshots on eligible scored attempts. When three captures per save await review, inspect both images and record each verdict. Entry notes should cover orientation, camera, framing and scene. Movement notes should cover orientation, path, visible objects and rendering defects. For a failed visual review, use `--reject` and rerun `score` to fill the next unused slot. `status` lists captured, rejected and pending attempts.

```powershell
& $benchPython -B $formalBench review --candidate wip27 --scene field --index 1 --entry '<entry observations>' --movement '<movement observations>'
& $benchPython -B $formalBench compare --candidate wip27
```

Comparison requires the first three qualifying, archive-verified visual reviews per save. It reports exclusions, each qualifying capture, its exact input world-clock window, application and successful Vulkan host-call distributions, compile-hitch and startup proof, graphics observations, and path checks. Per-route medians and percent changes are relative to the three archives in each pinned reference. The full replay is `bc62272a15`, Kokiri attempts 02/03/04 and Field 02/03/05. Both 01 captures had compile-linked hitches. Historical `f295e2c6` NX and the matched instrumented Triforce use scored-before-bloom 01–03. The reference snapshots have entry reviews. The candidate movement screenshot can affect its capture interval.

Both candidates request graphics pipeline prebuild and full prewarm. The receipt accounts separately for built, already available and dropped records, and requires zero failed or outstanding startup jobs. Three prior warm-ups, positive startup pipeline-cache use and a clean movement compile-hitch gate are required. Existing archives can report partial global pipeline residency. The comparison exposes startup evidence and the control difference from the archived NX references. GPU scan-out and first-run responsiveness lie outside these presentation distributions.

Use the reviewed per-run results and per-route medians for any desktop replacement decision. The harness performs no installation, version promotion or desktop update.
