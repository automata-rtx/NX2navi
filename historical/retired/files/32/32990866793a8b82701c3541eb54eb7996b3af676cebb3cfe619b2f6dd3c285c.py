"""One standard-user compact-recorded Kakariko run; no desktop screenshots."""
from pathlib import Path
from types import SimpleNamespace
import argparse, ctypes, gzip, importlib.util, json, math, re, sys

ROOT=Path(__file__).resolve().parent
PROJECT=ROOT.parent.parent
sys.path.insert(0,str(PROJECT/'tools'))
import benchk
from frame_capture import read_frames

def camera(log):
    start=re.search(r'input: script frame (\d+) at ([\d.]+) ms: turn-start\b',log)
    settled=re.search(r'input: script frame (\d+) at ([\d.]+) ms: settled\b',log)
    release=re.search(r'benchmark: right stick released at ([\d.]+) degrees',log)
    if not (start and settled and release):raise ValueError('Missing turn/release/settled markers')
    pattern=r'mousetrace: cam t=[\d.]+ fwd=([-\d.]+),([-\d.]+),([-\d.]+) pos=([-\d.]+),([-\d.]+),([-\d.]+)'
    before=re.findall(pattern,log[:start.start()]);assert before
    samples=[before[-1]]+re.findall(pattern,log[start.end():settled.start()])
    yaw=[math.degrees(math.atan2(float(r[0]),float(r[2]))) for r in samples]
    delta=[math.remainder(b-a,360) for a,b in zip(yaw,yaw[1:])]
    result=dict(release_degrees=float(release[1]),settled_degrees=sum(delta),largest_step=max(map(abs,delta)),start_yaw=yaw[0],start_position=list(map(float,samples[0][3:])))
    result['accepted']=abs(abs(result['settled_degrees'])-360)<2 and result['largest_step']<30
    return result

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('variant',choices=['baseline','candidate']);ap.add_argument('repeat',type=int)
    a=ap.parse_args()
    if ctypes.windll.shell32.IsUserAnAdmin():raise SystemExit('Standard-user desktop only; Windows Administrator token refused')
    stage=ROOT/a.variant/'diagnostic/stage';manifest=json.loads((ROOT/a.variant/'diagnostic/manifest.json').read_text())
    exe=stage/'ocarina.exe';assert benchk.digest(exe)==manifest['sha256']
    folder=ROOT/'runs'/f'{a.variant}-{a.repeat:02}-kakariko';folder.parent.mkdir(exist_ok=True)
    args=SimpleNamespace(exe=exe,saves=PROJECT/'build/benchmark-saves',version=manifest['version'],out=ROOT/'runs')
    benchk.env_settings.update(MOUSE_TRACE='1',FLIGHT='0')
    lock=benchk.take_gpu_lock(ROOT)
    print('Starting',folder.name,'compact recorder, full overlay, DLSS Performance, FG off, replay ahead off',flush=True)
    try:
        meta=benchk.run_route(args,folder,'kakariko',None)
        log=gzip.open(folder/'game.log.gz','rt',errors='replace').read()
        meta.update(variant=a.variant,base=manifest['base'],exe_sha256=manifest['sha256'],production_sha256=manifest['production_sha256'],overlay_sha256=manifest['overlay_sha256'],diagnostic_only=True)
        meta['camera']=camera(log)
        meta['route_integrity_passed']=bool(meta.get('recording_integrity_passed') and meta['camera']['accepted'])
        data=list(read_frames(folder/'frames.bin'))
        meta['walk']=benchk.frame_metrics([r for r in data if 5_000_000<r.world_us<=20_000_000])
        meta['opening10']=benchk.frame_metrics([r for r in data if 5_000_000<r.world_us<=15_000_000])
        meta['accepted']=bool(meta.get('comparable_fully_warm') and meta['route_integrity_passed'])
        benchk.write_json(folder/'run.json',meta)
        print(json.dumps({k:meta[k] for k in ('route','walk','opening10','camera','startup_terminal_status','route_integrity_passed','comparable_fully_warm','accepted')},indent=2),flush=True)
    finally:benchk.release_gpu_lock(lock)

if __name__=='__main__':main()
