# Direct CPU image acquisition

WIP29 moves the upload and detached-texture stack out of the already-retained acquisition path. It preserves the original raw backing, same-operation effects, snapshot and ordered registry checks. The same function publishes the selected material into the slot after either acquisition.

The import validator uses the renderer's existing non-overlap interval only while the pool lock confirms its generation. It still checks the actual pool, buffer, offset, raw visibility and bounds. Invalid or missing interval proofs use the ordinary pool index.

Before issue, all bound descriptor members and source receipts still receive their individual checks. The existing texture lock now protects one batch lookup for the draw. Adjacent equal physical materials in the same draw share the image-map and use-ticket lookup. Each new draw, retry and recording batch establishes its own ownership and authority.

Run the standalone original-versus-candidate differential with `python build/triforce-match/cpu-sample-fast/tests/check.py`. The upload and reconstruction calls are stand-ins in that fixture. The test separately compares the original and candidate acquisition operation sequence before compiling. Route gains require a measured route comparison.

For one protected diagnostic, use the short existing Kokiri movement window first.

```powershell
python build/triforce-match/cpu-sample-fast/check_routes.py --record --scene kokiri
```

The route runs with binding shadow, CPU phase sampling and named history shadow. The CPU phase receipt samples one in 128 calls independently for the candidate gate, direct bind and before-issue validation. It separates selection, acquisition, view construction, and sampler and receipt handling, including refusals and upload or restore results. The repeated-source count compares the first 16 captured CPU members per sampled draw for source identity and freshness equality. Each acquisition still requires current authority.

Both movements completed with coherent entry and movement images. Acquisition occupied an estimated 2.94 ms per Field frame and 5.23 ms per Kokiri frame. Exact within-draw repeats accounted for 3.52% and 3.84% of sampled members. The shadow estimated roughly 0.38 and 0.36 ms per delivery for reusing proven mapping queries. These are diagnostic measurements. The published performance baseline remains WIP27. [Field capture](../runs/diagnostic-replay-prebuild-cpu-sample-90360100fd-probe-01/nx-field/cpu-sample-receipt.json) · [Kokiri capture](../runs/diagnostic-replay-prebuild-cpu-sample-90360100fd-probe-01/nx-kokiri/cpu-sample-receipt.json)
