# Named recording schedule comparison

Both arms use the WIP25 executable and the 512 retained compute warm-up jobs. The diagnostic sets `NX2NAVI_NAMED_RECORD_WORKERS=0` only for the serial arm. In `vk_exec.c` `group_start`, a named texture-pool recording then stays in the ordered owner walk. The non-named worker path, resource declarations, descriptor prefix submission, and deferred-operation retry keep their existing entry points. The compiler and pipeline selection policy remain the same.

The normal path requests a full barrier at both tape boundaries and invalidates command-buffer bind state at each switch. In the capped WIP25 Field archive, 18,447 of 21,111 named recording runs were interrupted across the complete movement windows from 2100 to 3240. The 34,739 segments account for 60.9 boundary calls per present, while measured owner joins cost 0.781 ms per present. Kokiri recorded 3,938 interruptions across 4,336 runs in the complete 2280–2460 window, 67.4 boundary calls per present and 1.116 ms per present in joins. These are call and elapsed counts. They do not separate time spent inside an emitted barrier from state rebinds or work that now moves onto the owner. The candidate count accumulates each scan and can revisit a draw after an interruption. The interruption count does not identify which call ended a run. Source paths include tone mapping, a real part split, an earlier descriptor or writer prefix, and signaled events.

The scorer checks the actual executable, all recorded runtime controls, captured delivery and waits, route and entry visual review. It scores complete named-recording windows and requires the disabled arm to emit no tape receipts. The cap, route, and remaining controls are kept fixed in both arms. Independent starting cache equality is unverified. This is a diagnostic comparison.

## WIP26 scheduling

The retained WIP25 ablation raised Field delivery from 17.51 to 18.04 FPS and lowered application p99 from 105.58 to 95.64 ms. Kokiri moved from 12.22 to 12.52 FPS delivered and from 119.39 to 106.32 ms application p99. WIP26 tests a narrower policy. With the setting unset or `auto`, an interrupted tape leaves the rest of its validated immutable command range on the ordered owner. The following range can use workers. The interruption endpoint belongs to that invocation of the command walk. Nested continuations and raw recordings do not borrow it. `1` selects the previous behavior and `0` disables named tapes. The existing non-named worker policy applies throughout.

The `named recording schedule` diagnostic counts serial tails and draw attempts in them. The headless fixture compares all three modes and exercises nested walks, retries inside the original range, later groups, and refusal of out-of-range endpoints. `check_runtime.ps1` also syntax-checks the altered replay unit with the actual WIP25 overlay and compiler flags.

```powershell
python -B build/triforce-match/replay-streamline/check_routes.py --build ordered --limit-compute --named-serial field kokiri
python -B build/triforce-match/named-record-schedule/score_pair.py --scene both
& 'build/triforce-match/named-record-schedule/check_runtime.ps1'
```
