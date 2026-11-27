# Indirect root rejection on WIP27

The earlier Kokiri capture identified 13.07 ms per sampled frame in the submitting thread's complete pool scope. The failed-root lead concerns only the part of that scope that constructs and then discards an indirect root when an image is unready.

The opt-in candidate is `source/runtime/texture_indirect_arena.inc`. Its switch, `NX2NAVI_INDIRECT_REFUSAL_PREFLIGHT`, defaults to `0`. It applies to sparse plans with an unchanged set of indirect image families. It preserves root-slot selection and any retirement and mark harvest, reads the same submitted-upload cutoff under the upload lock, and checks the exact retained view. A definite unready case takes the existing direct fallback before copying the speculative root. Seed plans, family changes, historical stand-ins, and allocation or validation failures still have the original writer and fallback available. The normal writing path still updates actual descriptors, versions, page references, and leases. The precheck has no authority to supply an image or a view to that path.

The three scored WIP27 archives under `build/triforce-match/runs/scored-wip27-7d0295a4a3-0{1,2,3}` expose 131.6–138.9 post-clone unready refusals per Kokiri delivery and 5.26–6.27 per Field delivery over complete interior report spans. Kokiri averaged 148.9–155.1 total root copies per delivery, while Field averaged 10.0–11.1. These are cumulative counter differences divided by successful deliveries. The log labels the subcounter `refused_owner_upload`, while the source increments it for a missing view, a hold that does not match the image, or a material upload sequence beyond the submitted cutoff. The archives do not record the failed image's position in the rebase or plan, or the actual exclusive time before rejection.

## Headless measurements

`measure.py` extracts the actual WIP27 `indirect_prepare`, root and page operations, table view readiness, and hash table dependencies. The production arena SHA-256 is `1267e9eb146de3d6e2cfc739a00c30af9afd5220afe2d0c46d4790746606e538`. The headless experiment keeps the original root-slot selection and retirement before checking the original upload cutoff, skips copying a root when its unchanged-family sparse plan would refuse, and uses the original writing path when ready. Successful trial prepares pay the added checks. The lock and Vulkan descriptor-update recorder have controlled fixture implementations. The descriptor-update recorder verifies arguments and does not supply a driver time or a queue result.

Across seven interleaved batches each, ordinary host memory and 256, 768, or 1,024 occupied root pages gave these median differences per attempt.

| Attempt | Headless difference |
|---|---|
| First unready cell | 0.70–0.84 µs saved |
| Unready after seven cells | 3.36–3.72 µs saved |
| Unready after 31 cells | 12.98–14.31 µs saved |
| Ready with 1, 8, or 32 changed cells | Approximately zero to 0.24 µs added |
| Existing root already current | Difference within 0.3 ns |

The sanitized differential checks used 1–32 changes with every failing cell position, an unready rebase entry, a later submitted upload that makes the same input ready, selected image/view/hold equality, page and root cleanup, retirement with a visible mark, and the switch disabled. The candidate passed syntax checking in the pinned WIP27 draw translation unit. These checks preserve the fallback decision on the fixture's fixed upload cutoff. The candidate observes upload progress earlier in wall-clock time when it omits the copy. Actual upload overlap, rejection positions, occupancy and mapped allocation cacheability remain unverified on either route.

Applying these headless differences to the archive rates gives conditional estimates, after allowing the observed headless overhead on root-changing successes. If rejects occur first, the estimate is roughly 0.09–0.12 ms per Kokiri delivery and 0.002–0.005 ms per Field delivery. If most rejects occur after seven cells, it is approximately 0.44–0.52 ms and 0.017–0.024 ms. The late 31-cell scenario reaches about 1.7–2.0 ms and 0.067–0.09 ms. These scenarios assume all counted failures belong to the compatible sparse case under test. The native submission that follows renderer return is the first endpoint eligible to advance for every tested case. Earlier split submissions can already have been issued. A separate queue or delivery bottleneck can absorb the gain.

Host write-combined memory made even the first failure cost 172–180 µs in the fixture, above the per-attempt time consistent with assigning the entire Kokiri pool clock to all observed refusals. That sensitivity result shows that memory type bounds matter. It offers no estimate for the actual Vulkan allocation.

Keep the source isolated. A live verification would need a short sample of refusal position and clone-to-cleanup time, plus added check cost on successful admissions under the same source and allocation settings. The headless result gives no measured change in a delivered frame or 1% low.
