# Exact mirror-word producer observations

The WIP18 Field capture found zero source-qualified draws among 3,003 movement samples. All 2,430 mirror refusals were fragment storage-buffer words on retained device mirrors. Those rows accounted for 48.270 of 59.613 ms of sampled named planning. The leading class was original binding 17, guest slot 3, at 24.881 ms. WIP18's normal retention path did not inspect the supplying copy, so an open ordered read window and a physical carrier established neither the producing command nor host byte visibility.

WIP19 looks up the copy for the first refused four-byte interval only. The source adapter uses the same retained buffer input, original descriptor, aligned guest base and requested ordinal that the draw actually packed. It leaves mirror words refused. The copy probe can attach an opaque interval ID and a ticket to the refusal. Later graphics-queue bookkeeping records if the exact import or snapshot copy was still awaiting recording, recorded, handed, completed, discarded, partial or superseded. The exit writer joins only the same ticket, interval ID and draw-time origin status. A matched receipt can still have no identified copy.

The `mirror_status` column describes the draw-time classification. The `copy_*` columns describe the matching producer receipt when archived. Ready means the renderer's mirror tracking had established device-side readiness. Later import and snapshot refer to recorded producers after a pending observation. A matching generation means a repeated tracked copy. The opaque word ID groups one exact four-byte interval within a capture and follows that interval across draws and submits while its backing and mirror incarnation still match.

Run the scorer on the archived `nx-field` directory. It checks the normal movement endpoints and capture completion, verifies the mirror receipt totals, and ranks failures by both named planning and pending resolution time. Every sampled planning attempt stays in the denominator. The block interval describes time-share sensitivity across world seconds, and the repeat table reports draw positions, submits and tracked producer identities without logging address or word data.

```powershell
$lane = 'build/triforce-match/finite-mirror'
python -B "$lane/score_mirror.py" $fieldRun --output "$fieldRun/finite-mirror-score.json"
python -B "$lane/test_score_mirror.py"
```

A later import observed over the same four-byte interval identifies a candidate producer to study. It still requires an immutable host-byte witness at the draw's own ordering point. Device-ready words, unknown history and unmatched receipts require their own proof. WIP18 also showed that the mesh samples and their immediate same-cut successors accounted for 50,762 and 146 planned cells respectively. Measure the entire movement interval to determine whether a change saves planning work or moves it to a later draw.
