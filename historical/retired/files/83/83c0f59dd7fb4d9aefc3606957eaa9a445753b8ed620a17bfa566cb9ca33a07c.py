"""Run one private diagnostic area tour only with --launch; never elevate Windows."""
from pathlib import Path
from types import SimpleNamespace
import argparse, ctypes, json, sys

ROOT=Path(__file__).resolve().parent
PROJECT=ROOT.parent.parent
sys.path.insert(0,str(PROJECT/'tools'))
sys.path.insert(0,str(ROOT/'tour_tools'))
import session
from benchmark_roundtrip import benchmark
from analyze import audit
from control import write_json
from frame_capture import read_frames
import benchk

VISITS=(("KokiriForest_Child","EntrancePos"),("DeathMountainTrail_Child","MountainTrail_KakarikoSide"))

def compact_audit(root,result):
    try:frames=list(read_frames(root/'frames.bin'))
    except Exception as exc:
        result['errors'].append('Unreadable compact recorder: '+str(exc))
        result['accepted']=result['route_integrity_passed']=False
        write_json(root/'analysis.json',result)
        return result
    if any(b.frame!=a.frame+1 or b.world_us<a.world_us for a,b in zip(frames,frames[1:])):
        result['errors'].append('Discontinuous compact recorder')
    marks=result.get('markers',{})
    if all(k in marks for k in ('movement-start','walk-end','movement-end')):
        first,end=marks['movement-start']['frame'],marks['movement-end']['frame']
        route=[f for f in frames if first<f.frame<=end]
        if len(route)!=end-first:result['errors'].append('Incomplete compact route')
        else:
            origin=marks['movement-start']['world_us']
            result['compact']=dict(whole=benchk.frame_metrics(route),
                walk=benchk.frame_metrics([f for f in route if f.frame<=marks['walk-end']['frame']]),
                opening10=benchk.frame_metrics([f for f in route if f.world_us<=origin+10_000_000]))
    result['accepted']=not result['errors']
    result['route_integrity_passed']=bool(result.get('route_integrity_passed') and
        not [e for e in result['errors'] if e!='Not a fully warmed pipeline reuse launch'])
    write_json(root/'analysis.json',result)
    return result

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('variant',choices=('baseline','candidate'));ap.add_argument('repeat',type=int)
    ap.add_argument('--launch',action='store_true')
    a=ap.parse_args()
    if ctypes.windll.shell32.IsUserAnAdmin():raise SystemExit('Standard-user desktop only')
    session.BUILD=ROOT/a.variant/'area-history'
    if not a.launch:
        print('Prepared adapter only. Compile build_area_history.py VARIANT --build, stage.py VARIANT --area-history, then explicitly add --launch.');return
    root=session.prepare(f'{a.variant}-{a.repeat:02}-three-areas')
    manifest=json.loads((session.BUILD/'manifest.json').read_text())
    write_json(root/'build.json',manifest)
    session.calibrate=lambda client,path:benchmark(client,path,extra_visits=VISITS)
    print('Starting standard-user three-area tour:',root,flush=True)
    # Bounds the whole launch, including shader startup; no implicit repeats.
    session.launch(root,SimpleNamespace(condition='calibrate',reference=root/'reference.json',max_wall_seconds=360))
    result=compact_audit(root,audit(root))
    print(json.dumps({k:result.get(k) for k in ('accepted','route_integrity_passed','comparable_fully_warm','startup_terminal_status','errors','compact','whole','walk','opening10','turn_degrees','textures')},indent=2),flush=True)
    if not result['accepted']:raise SystemExit(1)

if __name__=='__main__':main()
