# Persistent native selector groups from WIP23

The WIP23 Field movement ran from presents 2161 through 3314. The complete cumulative log intervals span boundaries 2220–3300, or 1,080 presents. The address watcher took 3.470 ms per present in that interval. This is the measured ceiling for an address-watch-only change. The clock includes the journal, dependency index, callbacks and rich observer overhead. The trace has no times for shared and full proofs individually. It does not establish a positive saving for the group implementation.

| Work in the 1,080-present interval | Count |
| --- | ---: |
| Address journal events | 135,247 |
| Address visits after coalescing | 59,950 |
| Per-row callbacks | 17,068,661 |
| Native full proofs that retained the selected view | 7,960,073 |
| Native shared proofs that retained the selected view | 4,648,198 |
| Other retained outcomes | 22 |
| Resident serial updates with no repair | 6,176,031 |
| Candidate inverse-pair cancellations in the bounded census | 0 |
| Indirect admissions | 312,116 |
| Indirect root clones | 10,522 |

At least 301,594 indirect admissions used the existing root. WIP23 already avoids cloning an unchanged root after planning, through `texture_indirect_arena.inc` `indirect_prepare`. The remaining address-work opportunity is to share the proof before the row callbacks, even when the texture object's resident serial changes. The WIP23 census can only count full proofs, shared proofs between observed rows and serial updates. Persistent group acceptance still needs its own measurement. The 553 windows larger than the bounded undo census preclude drawing conclusions about inverse events in those windows.

`grouped-root.mjs` compares one fixed-cost proof per address group to a reference which resolves every affected row. A group can retain 1,281 individually installed views using one selection proof and zero member visits in the positive synthetic case. The fixture also checks membership replacement, per-row invalidation alongside a valid group, mixed selectors, a backing with two observed addresses, deadlines, blocked reads, replaced ownership, retired custody, and fallback for changes to journal authority, order, protection, mapping or topology. It holds and reads an older root after later operations to check lifetime independence. The counts test scaling and carry no milliseconds estimate.

## Runtime implementation

Install group membership under the texture lock from the exact installed-cut rows at `texture_table_draw.inc` `named_table_install`. Keep a separate address-only index for eligible groups. Preserve the row's ordinary watch nodes for CPU and protection events, byte/content ranges, authored registration changes, scheduled writes, retries and deadlines. Exclude uncertain rows individually. For the first production proof, require one identical watched start, exact nonvirtual GPU-only selector, same selected native image, same retained allocation owner and placement, same range and kind coverage, and a provider already checked in the current texture epoch. Installation must certify every member's own typed views and hold. Retain those individual views in the old root whether or not a certified group later advances its shared serial. Register/finalize, backing changes and independent dirty sources must be processed against the exact original row before publishing replacements. A group never certifies host bytes.

Run the group check at `texture_table_watch.h` `texture_table_watch_address` before `fresh_deps_mark_start_if`. Replace only the successful address contribution. Resolve the exact selector and prove current custody, order, write permissions, upload visibility and unchanged topology at the same replay position. Tracked source and mapping evidence must close on the same authority as the old projection. An unchanged allocation and view imply a fixed shader descriptor, while an independently detected content write continues through the ordinary ordering path. The initial scope requires the provider to already carry its use/disuse state so omitting repeated callbacks has no side effect. Any unresolved group expands to the ordinary address visitor, including mixed holds, changes to authority and topology, outstanding producers, split order, history gaps, or allocations still needing upload. Keep the ordinary sorted row work when a positive group overlaps a dirty source. Keep sampler publication, table prefix logic, and `indirect_bind` fence/mark accounting. This preserves the shader's original slot indices and the allocation lease of every visible root.

The C overlay implements that boundary in `source/runtime`. It requires identical authored and resolved ranges for the first version and leaves singletons on the ordinary address index. Members of a larger group leave only the exact-start index. Their original range nodes remain live. On failure the same row visitor runs for the group's exact-start nodes, with the original row hold and effective serial. An accepted group publishes a lazy serial read by the ordinary visitor if a later proof fails. A row departure materializes that serial before restoring its own start node. The group keeps no independent references, and held descriptors and all fence and mark handling remain on the existing renderer path.

`check_group_runtime.ps1` exercises the C overlay's actual resolver, custody and group implementation against the original row visitor using the existing native-selector fixture. It verifies excluded-node range invalidation, dirty-row accounting, identity and permission failures, recovery of the shared serial on a later ordinary visit, restoration to a singleton, row reinstallation and teardown. The original headless model provides the larger scaling case. The C fixture does not reproduce the live Vulkan workload. A matched warm route still needs to establish the eligible share, wall time, and visual correctness.

The runtime knob is `NX2NAVI_TEXTURE_TABLE_ADDRESS_GROUPS`, with `0` restoring the ordinary per-row address index. Rich captures print cumulative `resource-core address groups` rows every 60 frames. `avoided_rows` counts clean exact-start callbacks that would have run in the ordinary path. `paid_ns` includes group checking and its fallback callbacks. `joins` and `detaches` describe maintenance frequency. Compare total address-watch and plan/install times over matched route windows to account for index maintenance and any deferred repairs.

```powershell
node build/triforce-match/root-reuse/grouped-root.test.mjs
node build/triforce-match/root-reuse/score-grouping.mjs build/triforce-match/runs/diagnostic-replay-prebuild-streamline-3db6cc633d-rich-01/nx-field
& 'build/triforce-match/root-reuse/check_group_runtime.ps1'
```
