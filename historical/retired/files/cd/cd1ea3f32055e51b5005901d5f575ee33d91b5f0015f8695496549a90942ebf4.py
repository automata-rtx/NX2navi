from pathlib import Path
from difflib import unified_diff

path=Path('docs/resource-core-design.md')
old=path.read_text(encoding='utf-8')
new=old.replace(
    "The verified integrated checkpoint `666e7a5d4234058dd5a7f8de2f893138a3599bc78165015faff7223bd8eb7fad` has source archive SHA-256 `6bd088ac01ccead0106700f93add9b079930a08de664b98e8bd53925e7d301db`. Subsequent overlay evidence applies to each recorded executable. [Joint verification](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-world/checkpoint-verification.json>)",
    "The verified integrated checkpoint `661be258f57d9ed283c2dcece7cb96b52591b9cb77a38c8f4b0513b5a67d05fa` has source archive SHA-256 `d70e51d20f2b25cd803531be4a9aaa2fbe803dae067566dd4d76a7b4ed62d3d0`. [Joint verification](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-foundation-native/checkpoint-verification.json>)")
start=new.index('Field overlay `3f52161d`')
end=new.index('\n\n',start)
new=new[:start]+("The joint matched Field run stops at scene 7 operation 380, where a required uniform has no valid snapshot or selected native provider after an ordered producer. "
    "The earlier `3f52161d` overlay verified execution of program 7147 with slots 11236, 11237 and 11238 before a later program 12602 stopped that route. "
    "Full Field and Kokiri gameplay and stock visual acceptance remain open. The archived ownership-33 runs are earlier matched references. "
    "[Joint Field log](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-foundation-native/diagnostic-runs/field-sync-stock-visuals/correctness-lines.log>) · "
    "[Finite Field overlay](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-finite-pool-broad-fallback/checkpoint-verification.json>)")+new[end:]
start=new.index('| Observation and producers |')
end=new.index('\n',start)
new=new[:start]+("| Observation and producers | Scoped read proofs, normalized buffer, image and GPA declarations, emitted results and settled visibility. "
    "Exact independently placed image writers supply the current cross-layout receiver. | `beade94e` preserved the original image before overwrite and composed 7,680 older pixels with 512 later pixels across two retained sources. "
    "`8b527335` exercised actual retained render targets with clears and 589 pixels drawn through LOAD, matching 8,192 receiver pixels. "
    "Host tests cover 24,001 compact readback gaps and 8,192 alternating native-image fragments. | Verify first-use new-shape attachment LOAD and its partial writes. Close remaining opaque producer and partial uniform coverage. |")+new[end:]
start=new.index('| Prepared, direct and bindless consumption |')
end=new.index('\n',start)
new=new[:start]+("| Prepared, direct and bindless consumption | Exact current material capture and restoration, retained buffer receipts and finite or conservative pool membership with binding ownership. "
    "| Current cross-layout aliases drew 8,192 exact pixels each through direct and finite bindless sampling on `485d8c60` and through per-invocation dynamic pool selection on joint `661be258`. "
    "Earlier ordinary direct sampling proved 1,024 expected pixels warm and after restoration. | Retire migrated compatibility discovery beneath bound descriptors. Verify integration in both full save routes. |")+new[end:]
new=new.replace('Native selected indirect, bindless and texture probes use actual completions. | Verify all active held/replay and transformed phases',
    'Native selected indirect, bindless and texture probes use actual completions. Device-only remaps produced 32 exact RGBA values per mapping in compute and 1,024 exact pixels per mapping in direct graphics. | Verify all active held/replay and transformed phases')
new=new.replace('Native sampled restoration and segmented transfer exercised required preparation.',
    'Native sampled restoration and segmented transfer exercised required preparation. `47c72763` verified an untouched copy hole, remapped clear and mirror authority.')
new=new.replace('[Compute pointer verification]', '[Direct alias log](../build/diagnostic-next7-current-alias-sampled-pixels/probe-vkexec-current-image-alias-3-without-ngx.log) · [Finite alias log](../build/diagnostic-next7-current-alias-sampled-pixels/probe-vkexec-current-image-alias-4-without-ngx.log) · [Dynamic alias log](../build/next-joint-foundation-native/probe-vkexec-current-image-alias-5-without-ngx.log) · [Retained render target log](../build/diagnostic-next7-current-alias-rtt/probe-vkexec-current-image-alias-7-without-ngx.log) · [Compute pointer verification]')
assert new != old and '`661be258f57' in new
for target in ('probe-vkexec-current-image-alias-3-without-ngx.log','probe-vkexec-current-image-alias-4-without-ngx.log'):
    assert (Path('build/diagnostic-next7-current-alias-sampled-pixels')/target).is_file(),target
assert Path('build/diagnostic-next7-current-alias-rtt/probe-vkexec-current-image-alias-7-without-ngx.log').is_file()
patch=''.join(unified_diff(old.splitlines(keepends=True),new.splitlines(keepends=True),'a/'+path.as_posix(),'b/'+path.as_posix()))
Path('build/private-mfb-disjoint/pass-tail/handoff.patch').write_bytes(patch.encode())
