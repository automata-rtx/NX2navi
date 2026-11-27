from pathlib import Path
from difflib import unified_diff
path=Path('docs/resource-core-design.md'); data=path.read_bytes()
before=data.decode().replace('\r\n','\n'); after=before

def text_replace(old,new):
    global after
    assert after.count(old)==1,(old,after.count(old))
    after=after.replace(old,new)

text_replace('''The verified integrated baseline `170aa6c3c3e46bf450a0c656151fb928a58984e0775bc255954f8744fd6d0190` has source archive SHA-256 `86dc76479ffe82ffdc9a1165262ca7227158185e18a220450e74eb6126f622d3`. The paired GPA donor and selected ordinary compute and transformed mesh descriptor grants landed after this capture. [Joint verification](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-foundation-wide/checkpoint-verification.json>)''',
'''The latest verified joint `43b213e5484d0f6ca324463320ad61d58692ec29cd544b764f5a083a89451f65` has source archive SHA-256 `0c10117387f9f981854c34fedec4baaa524af85bde516bdebe99eda4ae9f74e1`. It includes the paired GPA donor, selected descriptor grants and composite compute UBO. Bindless ring admission and teardown landed after that capture. [Joint verification](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-position-qualified-native/checkpoint-verification.json>)''')
text_replace('''The image owner is connecting their real write position and lifetime to the shared registry. Field and Kokiri have yet to reach controllable gameplay in the verified integrated builds. [Field proof]''',
'''On `43b213e5`, the matched Field and Kokiri routes each completed an actual GPA prefix for a uniform read. Later DrawIndexed operations stopped at Field `13532/7462` and Kokiri `14653/22644`, before controllable gameplay. Their exact causes remain open. [Field proof]''')
text_replace('''[Stock references](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119/native-save-route-evidence.json>)''',
'''[Latest Field](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-position-qualified-native/diagnostic-runs/field-sync-stock-visuals/correctness-lines.log>) ? [Latest Kokiri](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-position-qualified-native/diagnostic-runs/kokiri-sync-stock-visuals/correctness-lines.log>) ? [Stock references](<D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119/native-save-route-evidence.json>)''')
text_replace('''Connect legacy image holds to the actual output position for the Field read above. Verify overlapping GPA donor and ordinary compute composite UBO together.''',
'''Confirm the positioned legacy image handoff in the affected sample and classify the current later stops. Verify overlapping GPA donor and ordinary compute composite UBO together.''')
text_replace('''Finish that compute input and verify all required phases through normal sync, async and guest-held work.''',
'''Verify the integrated compute input with the real overlapping writer. Exercise all required phases through normal sync, async and guest-held work.''')
text_replace('''and temporal cohorts. Output-sized tonemap images use joint admission and real frame/fence ownership.''',
'''and temporal cohorts. Output-sized tonemap images and the persistent bindless ring use shared admission and actual completion ownership.''')
text_replace('''Complete active presentation and SDK accounting where direct VMA still competes. Verify pressure recovery through area return and coherent resolution changes.''',
'''Verify the ring on hardware and complete active presentation/SDK accounting where direct VMA still competes. Verify area-return recovery and coherent resolution changes.''')
payload=(after.replace('\n','\r\n') if b'\r\n' in data else after).encode()
patch=''.join(unified_diff(data.decode().splitlines(True),payload.decode().splitlines(True),'a/'+path.as_posix(),'b/'+path.as_posix()))
Path('build/private-bindless-bootstrap/handoff.patch').write_bytes(patch.encode())
