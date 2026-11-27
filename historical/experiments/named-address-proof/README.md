# Named table address proof

WIP27 warm runs used 8.43–9.23 ms of named preparation per successful Field delivery and 8.21–8.74 ms in Kokiri. Address events queued 4.90–5.02 million dependency nodes per Field run and 0.76–0.80 million in Kokiri. A dirty row can have two watched nodes.

| WIP26 interior movement, per successful delivery | Field | Kokiri |
|---|---:|---:|
| Named preparation, exact time | 9.21 ms | 9.08 ms |
| Watch, sampled fraction of exact time | 4.79 ms | 5.29 ms |
| Row resolve, sampled fraction of exact time | 3.91 ms | 2.92 ms |
| Address journal and visitor, exact time | 3.55 ms | 3.21 ms |
| Existing shared resident proofs, count | 4,145 | 4,510 |
| Existing serial advances without repair, count | 5,544 | 3,827 |

Address time is a gross ceiling that also includes journal overhead. In Field the address visitor had 985 owner stack points over all delivery intervals, and slot selection and source snapshot refresh had 385 and 200. In the slowest 1%, the latter paths had 42 and 33 points and the address visitor was absent from the 12 leading subtrees. This change targets recurring work. The cold selection tail remains separate.

An earlier Field per-cause sample found 42,753 unchanged native views and 1,072 changed views after 43,825 failed native address proofs. That sample predates the current serial advance. WIP25 admitted group members but logged zero accepted visits against 1,158,099 misses in Field and 139,453 in Kokiri. The trace lacks the admission clause for each miss.

`vk_texture.c` reports an address when a resident changes. An inserted or released resident can change the winning compatible source for other registrations at the address. The producer does not know the chosen registrations. The pinned Vulkan frontend uses shader-reflected lists in `vk_draw.cpp::build_descriptors`, then pushes changed descriptors in `bind_descriptors`. The current shader-visible pool indices still require allocation custody and row invalidation in this renderer.

The existing filtered visitor reuses a resolved native choice across rows but still checks each row. The new group proof performs the existing first-row epoch touch once, renews exact original mapping and placement at a stable current topology, and admits forward scene transitions of the same live cut. Singletons already remain in the ordinary index. The group still requires identical selector and range, exact winner and held allocation, and ordered read permission. True mapping changes, missing custody, pending upload, retirement and any incomplete proof use the ordinary path. Member ownership and original registration, write, byte, retry and deadline invalidation remain in effect. The candidate retains the texture lock and defaults to off.

`tests/check_groups.py` passed the extracted baseline and candidate production proofs on the headless custody fixture with UBSan. The fixture exercised texture epoch changes, unrelated topology changes, actual remap and placement differences, registration replacement, a dirty sibling, blocked reads and retirement. On the constructed 12-row virtual group, seven measurements of 4,096 visits yielded median times of 260 ns for the ordinary visitor, 289 ns for the previous group attempt plus fallback, and 38 ns for the renewed group. Fixture cost does not predict route timing. A live comparison should use the same movement interval and report actual accepted groups, avoided rows, full address visitor time, and named preparation time.

## WIP28 result

The opt-in run accepted 0 of 978,604 persistent group visits in Field and 0 of 107,979 in Kokiri. Their wrappers took 1,267 and 232 ms respectively, including the original fallback row work. The existing `missed` counter does not identify whether the recorder scope or journal gate failed, the representative proof refused, or authority moved after the proof. Ordinary native outcome counters describe the fallback rows.

The grouped predicate still requires `Tex.uploaded`. `vk_texture.c::init_new` and `gpu_written_prepared` can publish a native GPU image without setting that flag. `make_fresh_snap` returns early for the non-storage or GPU-owned image. The plain address visitor accepts that same retained image and uses its ordinary touch. The positive fixture initialized `uploaded` to one, so it did not cover this real class. The grouped predicate also requires a live, unreleased resident, the identical resident pointer, and write-permission proof even for an unchanged resident serial. The plain visitor can retain the exact released fallback or an already-current serial. No WIP28 capture joins those provider states to the first group refusal. Leave persistent grouping off.

In the address visitor's successful ordinary proof counts, group-on fallback ordering increased the shared fraction from 36.8% to 56.3% in Field and from 45.1% to 69.4% in Kokiri compared with the separate probe run. The world windows differ and these fractions measure locality. They do not establish time savings. To test a bounded per-address cache of multiple already-proved plain choices, sample existing full-lookup misses and check whether an earlier choice passes the exact current member and placement checks, then compare the result with the real full lookup. Scope receipts to the existing texture lock and unchanged address visit. Preserve every member's registration, held allocation, range, serial, and permission checks.
