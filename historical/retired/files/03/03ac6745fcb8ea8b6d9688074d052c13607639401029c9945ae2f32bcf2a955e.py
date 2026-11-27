"""Prepare protected bundle benches and parsers for compact publication joins."""
from pathlib import Path
import json


OUT=Path(__file__).resolve().parents[1]
BUILD=OUT.parent
PRECISION=BUILD/"resource-core-hybrid-player-precision-graph"
FOLLOWUP=("capture_no_projection","capture_pool_changed","capture_texture_epoch","capture_scene",
          "capture_ordinal","capture_authored_journal","capture_epoch_race","capture_empty",
          "indirect_subject","indirect_eligible","indirect_ready","indirect_admitted",
          "indirect_fallback","indirect_prefix_or_unready","indirect_driver_writes")
schema=json.loads((PRECISION/"offline/schema.json").read_bytes())
(OUT/"offline/schema.json").write_text(json.dumps(schema+list(FOLLOWUP),indent=2)+"\n",encoding="utf-8")
scorer=(PRECISION/"offline/score_precision.py").read_text(encoding="utf-8")
scorer=scorer.replace('APP[b"NX2CAD4\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")',
                      'APP[b"NX2CAD4\\0"] = struct.Struct(f"<QQq{24+36}Q")\n'
                      'APP[b"NX2CAD5\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")')
scorer=scorer.replace('header == b"NX2CAD4\\0"','header in (b"NX2CAD4\\0", b"NX2CAD5\\0")')
scorer=scorer.replace('blob[:8] == b"NX2CAD4\\0"','blob[:8] in (b"NX2CAD4\\0", b"NX2CAD5\\0")')
scorer=scorer.replace('        columns = ("frame", "guest_us") + EXTRA + PRECISION',
                      '        columns = ("frame", "guest_us") + EXTRA + PRECISION[:len(apps[0])-27]')
scorer=scorer.replace('    info["observer_windows"] = observer_windows',
'''    info["observer_windows"] = observer_windows
    info["waits_complete"] = info.get("waits_complete")''')
scorer=scorer.replace('            elif "gfx: window " in line and " swapchain " in line:',
'''            elif "route waits: attempted=" in line:
                info["waits_complete"] = "complete=1" in line
            elif "resource-core texture-indirect" in line:
                observer_windows.append(line.strip())
            elif "gfx: window " in line and " swapchain " in line:''')
scorer=scorer.replace('    result=dict(cadence=report,receipt=info,profile=rankings,inputs=captures)',
'''    if info["settings"].get("ROUTE_CADENCE_WAITS"):
        need(info.get("waits_complete"), "missing or incomplete wait capture footer")
        waits = run/"waits.bin"
        if not waits.exists(): waits = waits.with_suffix(".bin.gz")
        scored_waits = runpy.run_path(str(ROOT / "offline/score_waits.py"))
        raw_waits = read_bytes(waits)
        info["publication_joins"] = scored_waits["score"](raw_waits, apps, hosts)
        captures[waits.name] = {"sha256_uncompressed": sha256(raw_waits).hexdigest(), "bytes": len(raw_waits),
                                "packed_bytes": compact(waits,raw_waits).stat().st_size}
    result=dict(cadence=report,receipt=info,profile=rankings,inputs=captures)''')
compile(scorer,"score_bundle.py","exec")
(OUT/"offline/score_bundle.py").write_text(scorer,encoding="utf-8")
bench=(PRECISION/"benchmark.ps1").read_text(encoding="utf-8")
bench=bench.replace('[switch] $ScoreOnly','[switch] $ScoreOnly,\n    [switch] $Observe')
bench=bench.replace('        & $python -B $checker $stage $hash --save $Scene --foreground "--full-$Scene" --table-delta 1 --cadence --clean-stack --cadence-visual',
'''        $options = @('--save', $Scene, '--foreground', "--full-$Scene", '--table-delta', '1',
                     '--cadence', '--clean-stack', '--cadence-visual')
        if ($Observe) { $options += '--heap-observe' }
        & $python -B $checker $stage $hash @options''')
bench=bench.replace('offline/score_precision.py','offline/score_bundle.py')
(OUT/"benchmark.ps1").write_text(bench,encoding="utf-8")

protected=BUILD/"resource-core-hybrid-combined-on-cadence/gameplay"
checker=protected/"check_basics.py"
runner=protected/"run_field_foreground.py"
s=checker.read_text(encoding="utf-8")
if "--heap-observe" not in s:
    s=s.replace("clean_stack=False):","clean_stack=False, heap_observe=False):")
    s=s.replace("basics_clean_stack=clean_stack)","basics_clean_stack=clean_stack, basics_heap_observe=heap_observe)")
    s=s.replace('    args = cli.parse_args()','''    cli.add_argument('--heap-observe', action='store_true', help='Collect bounded publication and extended outcome observations')
    args = cli.parse_args()
    if args.heap_observe and not args.clean_stack:
        cli.error('--heap-observe requires clean full-route capture')''')
    s=s.replace("clean_stack=args.clean_stack)", "clean_stack=args.clean_stack, heap_observe=args.heap_observe)")
    compile(s,str(checker),"exec")
    checker.write_text(s,encoding="utf-8")
s=runner.read_text(encoding="utf-8")
if "basics_heap_observe" not in s:
    s=s.replace("basics_clean_stack=False):","basics_clean_stack=False, basics_heap_observe=False):")
    s=s.replace('    seconds = 21 if basics_full_kokiri', '''        if basics_heap_observe:
            settings.update(ROUTE_CADENCE_GPU="1", ROUTE_CADENCE_WORK="1", NAMED_WORKER_COVERAGE="1",
                            REUPLOAD_PROOF="1", ROUTE_CADENCE_WAITS=str(root / "waits.bin"))
    seconds = 21 if basics_full_kokiri''')
    compile(s,str(runner),"exec")
    runner.write_text(s,encoding="utf-8")
