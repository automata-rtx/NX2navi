# WIP27 desktop handoff

WIP27 `7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324` is the staged WIP26 child. The read-only handoff check matched its x64 PE imports to the build receipt and the installed player dependencies. It verified the current `43768105…` freeze, the existing save slot files, and the player asset roots. The existing Latest Build uses its own settings and profile. Its game anti-aliasing, 60 FPS cap, and startup cache policy differ from the formal DLSS Quality profile.

`player_handoff.py` only reads the current launcher state and the staged build. `--formal` also reopens the six required formal scores, their compressed captures and visual reviews, and reports a canonical SHA-256 of that evidence. The SHA-256 is an integrity seal. This workflow has no external signing key. The publish command below independently reopens the evidence instead of relying on a separately supplied report or a legacy short-check receipt.

## Commands

Use the existing benchmark Python from the project root. The first two commands are offline. The smoke tests launch the game and need the separately authorized foreground window. Publication requires authorization to change the existing Latest Build shortcut.

```powershell
$benchPython = 'C:/Users/Andrew/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe'
& $benchPython -B build/triforce-match/resource-lookup/player_handoff.py
& $benchPython -B build/triforce-match/resource-lookup/player_handoff.py --formal
& $benchPython -B build/triforce-match/resource-lookup/player_smoke.py kokiri
& $benchPython -B build/triforce-match/resource-lookup/player_smoke.py field
& $benchPython -B build/latest-player/publish.py --formal-resource-lookup --advance-frozen 7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324
& $benchPython -B build/latest-player/publish.py --verify-only
```

The smoke layout keeps a private `ocarina.exe`, the existing player INI, imported libraries, shader translator support and local logs. ExeFS, RomFS, mods and controller assets use the same resolved targets as the current release. The layout privately copies the approximately 4.75 GB shader pack and the pipeline seed files. Both existing save payloads match the protected fixtures. The test uses disposable copies with the current player's account and options files, and checks the real profile and INI for changes. The launch only overrides test input, sparse position logging and cache locations. Route cadence, wait, owner, descriptor, table and other benchmark recording modes use opt-in runtime controls in the linked executable and are disabled for this test. The exact game executable is the same PE as the formal candidate.

The publisher requires the first three qualifying formal scores per save, both visual reviews for every score, a positive median successful-host-call average FPS change for both saves against the pinned full replay, and both protected smoke receipts. The formal gain applies to the matched profile. The smoke tests check gameplay and the existing player configuration. Neither measures a performance gain for that ordinary player configuration. The publisher uses the existing versioned packaging and atomic shortcut replacement, then pins the new shortcut and executable. It carries over the player INI and uses the persistent profile and existing player assets. It leaves the benchmark configuration in the benchmark layout.
