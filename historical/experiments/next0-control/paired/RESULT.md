# Paired Kokiri capture

Both instrumented runs completed the protected route with every native presentation return. Entry and movement images show Link in Kokiri Forest moving along the village path. The earlier executable delivered 77.71 FPS average / 52.51 FPS at the 1% low during this diagnostic. WIP27 delivered 12.85 / 9.29. The accepted WIP27 baseline remains 13.22 / 9.52 and the Triforce baseline is 82.80 / 41.45. The diagnostics include recorder overhead.

The two runs shared disjoint portions of original draw sequences in 17 paired submissions. 18,527 indexed draws matched on ordinary graphics shader, attachment description, geometry and relative opcode positions, and agreed on recorded issue count. WIP27 prepared all on the submitting thread and offloaded final Vulkan emission for 1,509. NEXT0 used ordinary workers for 10,950. Individual mesh shader identity, exact selected resource contents and complete parked continuations remain outside that comparison. The narrower whole-submission matcher returned zero.

Restoring ordinary workers for all named-pool draws would bypass selection and ordering obligations. In the matched work, only 835 draws fell into stretches long enough for existing groups under an optimistic pool-independent filter. Their total binding time was 1.59 ms across the stretches, before proving their eligibility.

One uninstrumented WIP27 candidate combines the exact empty-writer-range cache and an optional early indirect-root refusal. The registry and pool differential tests passed. Set `NX2NAVI_INDIRECT_REFUSAL_PREFLIGHT=1` to include the pool change in a future authorized test. Neither change has a measured delivery gain. Neither addresses the full cost of performing ordered resource selection on the submitting thread. The desktop version remains the accepted build.

Evidence is in `prefix-comparison.json`, `optimization-workers/worker-admission-audit.json`, `optimization-registry/headless-receipt.json`, `optimization-pool/RESULT.md` and `optimization-candidate/build-receipt.json`.
