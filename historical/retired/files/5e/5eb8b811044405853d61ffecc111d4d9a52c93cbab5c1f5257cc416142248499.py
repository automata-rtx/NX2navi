from pathlib import Path
from difflib import unified_diff
path=Path('docs/resource-core-design.md')
data=path.read_bytes()
source=data.decode().replace('\r\n','\n')
text=source
a=text.index('Resume in `.worktrees/resource-path`')
b=text.index('\n| Foundation responsibility',a)
text=text[:a]+'''Resume in `.worktrees/resource-path` on `NEXT`. The latest verified source capture built `170aa6c3c3e46bf450a0c656151fb928a58984e0775bc255954f8744fd6d0190` with source archive SHA-256 `86dc76479ffe82ffdc9a1165262ca7227158185e18a220450e74eb6126f622d3`. The paired GPA producer and retained mirror donor landed after this capture. [Joint verification](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-foundation-wide/checkpoint-verification.json>)

The separated GPA witness `341c71f9` verified 4,096 original uniform bytes, both unrelated 4-byte GPU stores and all 256 guards through a real prefix. Its overlapping sibling correctly refused the outdated uniform capture after the earlier producer completed. The live paired-store migration can now retain the proven native primary and donate exact fragments at the original uniform read. Host tests cover unchanged and replaced projections, disjoint remaps and cancellation. Native overlapping bytes through this new path still need verification. The latest reported matched `48fb126b` run stopped before gameplay at a DrawIndexed input failure, earlier than the prior inherited GPA uniform failure. Field and Kokiri gameplay and stock visual acceptance remain open. [Disjoint native proof](../build/diagnostic-next7-ordered-ubo-native-gpa-disjoint/probe-vkexec-ordered-ubo-gpa-disjoint-without-ngx.log) ? [Stock references](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119/native-save-route-evidence.json>)
'''+text[b:]
old='''Host checks cover normalized aliases and latest clipped buffer fragments through settlement and cancellation. | Secondary verifies the live transfer-produced buffer fragments through the mixed uniform binder on hardware. The earlier inline-update merge has native coverage. A genuine GPA overlap requires the actual native result or another exact provider. Unknown authority stays excluded.'''
new='''`97c115f4` verified existing mixed attachment LOAD with 247 drawn and 8,192 exact current pixels. `62a7c8d1` verified two mixed uniform rounds of 65,536 output bytes, 128 preserved stripe pixels and two exact native donor legs each. Host checks cover normalized aliases and latest clipped buffer fragments through settlement and cancellation. | Verify the overlapping GPA mirror donor on hardware. Unqualified shaders, remapped providers and unknown authority still need actual settled contents before use.'''
assert text.count(old)==1
text=text.replace(old,new)
after=(text.replace('\n','\r\n') if b'\r\n' in data else text).encode()
patch=''.join(unified_diff(data.decode().splitlines(True),after.decode().splitlines(True),'a/'+path.as_posix(),'b/'+path.as_posix()))
Path('build/private-gpa-definite/handoff.patch').write_bytes(patch.encode())
