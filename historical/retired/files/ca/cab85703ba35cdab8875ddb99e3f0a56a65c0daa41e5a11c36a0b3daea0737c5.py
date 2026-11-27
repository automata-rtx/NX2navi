"""One standard-user Kokiri or Field compact-recorded run, without screenshots."""
from pathlib import Path
from types import SimpleNamespace
import argparse, ctypes, json, sys

ROOT=Path(__file__).resolve().parent
PROJECT=ROOT.parent.parent
sys.path.insert(0,str(PROJECT/'tools'))
import benchk

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('variant',choices=['baseline','candidate'])
    ap.add_argument('scene',choices=['kokiri','field'])
    ap.add_argument('repeat',type=int)
    a=ap.parse_args()
    if ctypes.windll.shell32.IsUserAnAdmin():raise SystemExit('Standard-user desktop only; Windows Administrator token refused')
    if a.repeat<1:raise SystemExit('Repeat must be positive')
    manifest=json.loads((ROOT/a.variant/'diagnostic/manifest.json').read_text())
    exe=ROOT/a.variant/'diagnostic/stage/ocarina.exe'
    if benchk.digest(exe)!=manifest['sha256']:raise SystemExit('Staged executable identity mismatch')
    folder=ROOT/'runs'/f'{a.variant}-{a.repeat:02}-{a.scene}'
    folder.parent.mkdir(exist_ok=True)
    args=SimpleNamespace(exe=exe,saves=PROJECT/'build/benchmark-saves',version=manifest['version'],out=ROOT/'runs')
    benchk.env_settings.update(MOUSE_TRACE='0')
    benchk.env_settings.setdefault('FLIGHT','0')
    lock=benchk.take_gpu_lock(ROOT)
    print('Starting',folder.name,'full overlay, DLSS Performance, FG off, unlimited, replay ahead off',flush=True)
    try:
        meta=benchk.run_route(args,folder,a.scene,None)
        meta.update(variant=a.variant,base=manifest['base'],exe_sha256=manifest['sha256'],
            production_sha256=manifest['production_sha256'],overlay_sha256=manifest['overlay_sha256'],
            diagnostic_only=True,accepted=bool(meta.get('comparable_fully_warm') and meta.get('route_integrity_passed')),
            stress_world_seconds=[1,8] if a.scene=='kokiri' else [24,32])
        benchk.write_json(folder/'run.json',meta)
        print(json.dumps({k:meta[k] for k in ('scene','route','stress','stress_world_seconds','startup_terminal_status','route_integrity_passed','comparable_fully_warm','accepted')},indent=2),flush=True)
    finally:benchk.release_gpu_lock(lock)

if __name__=='__main__':main()
