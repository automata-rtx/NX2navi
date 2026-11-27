# Pipeline creation during movement

| Archive | Movement wall time | Create wrapper calls | Summed wrapper elapsed |
| --- | ---: | ---: | ---: |
| WIP22 Field | 67.8 s | 1,153 | 78.99 s |
| WIP24 Field | 67.2 s | 1,143 | 79.18 s |
| WIP25 Kokiri | 19.2 s | 389 | 21.64 s |

The `PERF_M_PIPE` mark begins in `vk_pipeline.c` `pipe_create_in` before the shared cache lock. It ends after the Vulkan create or the cache probe followed by the create. It counts completed wrapper calls in the current presentation bucket. Background elapsed can overlap other background work and replay. Lock waits, descheduling and driver execution all contribute to that duration. Treat these sums independently of frame wall time, renderer-thread waits, and process CPU time. A long create's completed bucket can be many frames after it began.

## What keeps building

The archived boot graphics path built 7,613 pending keys with zero left queued and zero failures. The file records also include 5,761 keys already known under the live projection and 346 entries whose shader could not be loaded. Cache feedback shows roughly 19% application cache hits during that startup. No conclusion about why a particular driver entry missed follows from that percentage. This whole graphics path finishes before the separate work described below.

`prewarm_run` then calls `lb_start`. It separately starts the library check/repair worker `lw_main` and sorts the compute warm list so recently used compute shaders come first. `lb_next` lets two workers take the 512 retained entries. The default lets one worker continue through 3,566 further compute entries. `lb_compute` creates a pipeline for a tail entry's cache and destroys it unless a real dispatch comes to demand the same job. The whole process can run through the movement interval. The library-repair terminal receipt comes from `lw_main` and reports a separate queue. None of the three archived logs reports the compute list reaching its terminal state during the capture.

Two WIP22 Field saves logged inside movement show 869 additional valid compute feedback entries, 25 full graphics entries and 35 library entries. These are asynchronous save checkpoints. They are a narrower interval and use Vulkan feedback rather than `PERF_M_PIPE`. The compute change accounts for 93.5% of these 929 classified feedback entries and about 55 s of their approximately 61 s driver-duration sum, estimated from rounded cumulative average times. WIP24 and WIP25 likewise reported zero synchronous first-dispatch compute creates by the final summary. Demand can promote a compute job already in flight, so zero synchronous creates does not rule out all first-use waits or establish that every tail entry is unnecessary.

Genuine pipeline discoveries still occur. WIP24 logged 103 new graphics fast links and 103 optimized replacements over the process. A fast link, its required stage libraries, and its replacement can each count as different work. The optimizations run on the low queue. The original graphics key file does not record indirect-pool variants. `vk_pipeline_graphics_indirect_acquire` sets the extra key bit and queues an optional variant, and the worker adds keys only for ordinary original pipelines. The traces do not attribute all remaining creates to that path, nor do they isolate exact specialization or driver-cache misses for every call.

The Vulkan fork's Field receipt reported zero startup pipeline builds, 14,505 prior noted states, and zero compute programs prepared by read-ahead. It did perform ordered graphics read-ahead. Its generic prediction worker reported tens of thousands of remaining candidates, but `bg_game_in_play` parks this worker during recent frames with at least 600 draws at the default setting. Those are different scheduling rules. The fork log cannot be used as a comparable count of create-wrapper elapsed.

## Same-binary test

Keep the executable, warmed inputs, graphics options, and route fixed. Change only `NX2NAVI_LIB_PREBUILD=1` versus `NX2NAVI_LIB_PREBUILD=512` using equivalent private cache seeds. In this observed installation `512` includes exactly the 512 recent jobs. `cfg_bool` accepts numeric nonzero and `lb_start` caps the list only after selecting that prefix and starting the independent library worker. Ordinary graphics, eventual indirect/optimized builds and synchronous compute first-use behavior remain active. Verify the boot's `compute-used.bin` receipt, program list count, and compute-warm terminal line in the capped arm at movement start. A capped list can start the separate large-compute tail earlier if it queued one, so confirm that worker alongside the marker. The three current archives have no such worker-start receipt.

Compare movement create counts and sums, render-thread pipeline wait, CPU use, application frame-time distribution, successful issue/skip counts, and route/visual receipts. Use paired fresh processes and balance order since driver caches may carry work between arms. A reduction in wrapper work tests the scheduling hypothesis. A reduction in frame time under equivalent issue and visual receipts measures the gain. The existing capture only establishes ongoing background work and its duration, with no measured causal FPS change.

```powershell
node build/triforce-match/pipeline-background/inspect.mjs <archived-nx-run-directory>
python -B build/triforce-match/pipeline-background/score_pair.py --scene both
python -B build/triforce-match/pipeline-background/test_score_pair.py
```

The paired scorer is pinned to WIP25 and those two archived arms. It hashes the staged executable, revalidates each movement capture with the existing route scorer, and compares every recorded graphics control. It normalizes only each run's verified recorder destinations, unique benchmark input channel, and treatment flag. A library receipt mismatch makes the pair unmatched. Screenshot review, route delivery and decoded waits appear in the output. The synchronous per-frame wait section reports coverage explicitly. Whole-process first-demand counts remain separate because the underlying counter has no exact movement split when it is positive.
