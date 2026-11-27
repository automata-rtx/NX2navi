# Writer capacity prototype

The WIP26 recorder forces a writer-progress prefix when the registry has at least 6,144 active writers and at least 128 tracked graphics writer tickets. This threshold uses the configured 8,192 slots. The registry separately commits more slots when an allocation needs them, with stable writer and scratch array bases. The earlier writer-growth fixture reached 16,493 simultaneous writers and 32,768 committed slots. It did not measure game high water. WIP26's coarse registry snapshots reached 5,516 active in Kokiri and 5,736 in Field. They miss transient high water between snapshots.

| WIP26 movement | Owner stack points | Capacity prefix points | Genuine descriptor prefix points | Combined prefix waits |
|---|---:|---:|---:|---:|
| Kokiri | 5,142 | 233 at the identified inline call site | 96 | 39 waits, 315.14 ms |
| Field | 17,553 | 0 observed | 34 | 11 waits, 38.52 ms |

The capacity call site is `vk_exec.c::walk` at PE address `0x1508c9d40` in the pinned executable. Counts measure owner-stack residence, including waits. The combined wait recorder measures graphics semaphore waits for either reason and excludes work outside each wait. Neither value predicts frame-time savings. Kokiri has 147 movement owner samples inside `vk_sync.c::results_run_prefix` under the capacity branch, including 114 whose nearby path is occlusion result disposal and 18 in the occlusion result's memory-write guard. The capped startup result logs show 4,143–5,166 writer tickets retired in each reported marker but do not join the scored wait points. Field's measured prefix samples are genuine reads.

## Policy and correctness

The standalone overlay reuses a successful descriptor marker from the same recording scene and graphics queue epoch. This uses the existing ordered, prefix-safe result FIFO and consumes the marker once. A capacity check can then defer the old blocking path only once the recorder establishes there are no open results, no unpublished result batch, no queued results and no result callback actively publishing. The proof uses the same result queue locks in the same order as its existing runners. Busy locks refuse the optimization. This preserves the old watermark when reports might otherwise become visible later, including samples-passed conditionals and event and counter reports. `vk_exec.c::vk_exec_descriptor_prefix`, guest fence waits, the ordered-result publication checks and callbacks remain on their original paths. Reserve growth never advances a GPU timeline, settles a writer, marks a result ready, or authorizes an overlapping read.

The runtime reserve grows to 32,768 slots before reverting to capacity drains at 75% of the committed soft capacity. At the tested 676 bytes per writer and scratch entry, the soft capacity is about 21.13 MiB of writer and scratch pages. Mandatory allocation has a separate 65,536-slot cap, about 42.25 MiB, and still goes through the OS commit check. Proactive growth also requires physical and commit headroom. A failed second commit rolls back newly committed scratch pages and retains all previous addresses and tickets. Explicit fixed configurations keep their existing behavior. Normal scene completion is still the asynchronous retirement path. No new Vulkan submission or marker is issued by the reuse path.

## Verification and disposition

`tests/check.py` uses the WIP26 source overlay and pinned compiler to syntax-check `vk_exec.c`, `vk_sync.c` and `resource_core_registry.c`. The UBSan fixture verifies two proactive capacity transitions, low-memory and second-commit refusal, rollback, the soft and hard bounds, stable writer addresses and ticket identity, a disjoint source, an overlapping source before submission and through completion, strict fixed-capacity behavior, and single-use completed frontier checks. An integrated Vulkan run has not been made. `NX2NAVI_WRITER_PRESSURE_TRACE=1` adds cumulative counters for reuse, room, growth, result-blocked and other forced drains, pressure wall time, and the observed writer peak.

The overlay stays out of WIP27. The current Field capture does not fund it, and the observed Kokiri work includes report publication that the guarded policy deliberately preserves.
