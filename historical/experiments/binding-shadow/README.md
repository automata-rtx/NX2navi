# Binding receipt

Set `NX2NAVI_BINDING_SHADOW=1` on the diagnostic executable. Each replay thread selects an eight-binding block from every 256 original graphics binds, independent of outcome. One worker compares detached descriptor values by shader, layout and opcode across sampled operations. The owner never waits for that worker while recording. A full queue or contended handoff contributes to drop counts and dropped producer time.

The worker reports completed 60-frame windows. A window ends just before frame `60 * (window + 1)`. Window 127 contains delayed records that could not be assigned to the already reported window and records from longer sessions. Use complete movement windows and include the drop totals. Results are sampled owner wall time, not savings. The recorder clocks the producer before descriptor emission, the emission phase and the pool phase separately. Named pool contents require separate authority even when set handles match.

The detail row reports production, issue and comparison evidence.

- `gate_count/ns` gives incomplete, no earlier sample, changed ownership, invalid order, changed layout shape, special path, unproven pool, issue effects, and structural packet match. Structural matches still require current per-op permission, source identity, physical retention and writer checks.
- `producer_gate_count/ns` gives exact path, CPU sample gate, native output, plane substitution, alternate shader state, writable storage and absent complete packed output. These gates can overlap.
- `effects` gives writes, regular retained buffer use, CPU samples, inline uniforms, table or sampler publication, native custody and selected image lifetimes. The owner sets them at final binding and actual graphics issue.
- `phase_ns` gives UBO producer, direct read-only image producer, exact image fallback, other classified work, separately observed authorization, and post-draw input issue. Authorization includes regular captured source permission, image lifetime publication and read-only prepared packet validation. Post-draw input issue ends before storage-output commit. Untimed differences between the phase sum and the total include common binder setup, gates and packet assembly.
- `proven_members` counts descriptor members accepted by existing live source proofs before the current resolver would run. The separate `slots_equal/changed` and changed-slot bands compare final resolved values. They cannot authorize reuse.
- `offset/same_bytes/changed_bytes/unknown` gives UBO and SSBO offset-only changes with the same selected buffer and range. Exact bytes are copied only from a selected immutable submit snapshot, up to 256 bytes per slot and 1536 bytes per packet. SSBO and unavailable UBO bytes stay unknown.

The worker never opens guest memory, calls Vulkan, or holds renderer resources. The original preparation and issue side effects remain in place. There is no change to descriptor emission.

The WIP28 builder reproduces the exact WIP27 parent link and recompiles `vk_exec_draw.c` and `vk_texture.c`. The second unit incorporates the independently tested optional named address grouping. Both experiments default to off.

Run the standalone fixture with `tests/check_model.py`. Use `build_candidate.py --syntax-only` to check the pinned production translation units without linking.

The protected diagnostic launcher uses the staged SHA, protected save copies, full graphics prebuild, the existing movement routes, and the compile-stutter qualification. Run the short Kokiri route first.

```powershell
python build/triforce-match/binding-shadow/check_routes.py --record --scene kokiri --mode probe
python build/triforce-match/binding-shadow/check_routes.py --record --scene field --mode probe
```

For the separate grouping experiment, use `--mode groups-off` and `--mode groups-on` on the same route. Both modes disable the binding receipt. Each run archives the route metrics and entry and movement images for visual review. The grouping receipt gives the cumulative interior delta of accepted groups, avoided rows, misses, paid time, joins and detaches.
