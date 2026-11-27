# Placed attachment peer publication

WIP26 owner samples were assigned to successful host delivery intervals before resolving the full stack beneath `finish_storage_writes`. Rows are inclusive counts except the direct peer leaf. The sampling period was 1 ms.

| Stack scope | Hyrule Field | Kokiri Forest |
| --- | ---: | ---: |
| Delivered frames | 1,092 | 226 |
| Owner samples | 17,553 | 5,142 |
| Draw write publication | 721 | 303 |
| Attachment write publication | 622 | 271 |
| Physical peer lookup and effects | 295 | 137 |
| Physical peer lookup and loop, direct leaf | 191 | 100 |
| Central registry placed writer publication | 144 | 64 |

The direct peer leaf accounts for about 0.175 and 0.442 ms per delivery, including iteration still required for verified overlapping peers. The full draw write subtree represents 0.660 and 1.341 ms. These are sampled residence estimates. Actual savings depend on the original peer count, which the old cache stopped recording at its eight-entry limit. Cumulative cache receipts wholly within the route show 919,769 of 1,114,963 Field checks and 146,114 of 154,886 Kokiri checks using the overflow path. Those receipt spans cover frames 2160–3120 and 2280–2400 respectively.

The reference's dry pass remembers the preceding render targets and repeats its GPU-ownership mark only when the targets change within the pass. Its comments identify stale data from keeping the memo across passes when a matching address represents a recreated image. Here the central registry advances the placed writer and attachment output at each real command position. Intermediate reads need that precise output cut. The physical peer set, by contrast, depends on the actual allocation identity and placement membership. See `gpu/vk/vk_draw.cpp:dry_mark_written`, `vk_native_image_plane_memory.inc:vk_native_placed_attachment_issued`, and `resource_core_registry.c:rc_registry_placed_image_written`.

The successor keeps eight peer pointers inline and allocates additional space only for a wider overlapping cohort. Each exact vector is keyed by writer birth and pool membership revision under the existing command lock. It includes physically overlapping peers with no current logical owner, so later activation is visible. The hit uses the original list order, self-inclusion rule, live owner test, and all per-peer effects. Membership change, mapping change, and lifetime replacement rebuild the vector. Revision saturation, a cohort above 256, or allocation failure uses the original scan. The spill memory is bounded by 1,024 cache entries times 248 pointers. A rich capture reports wide hits and the largest retained cohort.

The offline differential compared all affected local fields and ordered invalidation calls to the original list walk. It exercised wide cohorts, late owner activation, physical relocation, unlink, hash collisions, revision saturation, allocation failure, and capacity fallback. A verified 241-peer lookup skipped 400 original overlap comparisons. The enclosing WIP26 memory translation unit compiled with the source override.
