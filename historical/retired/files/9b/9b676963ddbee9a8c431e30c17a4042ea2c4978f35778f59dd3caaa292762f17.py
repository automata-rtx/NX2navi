"""Create private runnable dependencies; never launch or touch personal saves."""
from pathlib import Path
import argparse, hashlib, json, os, shutil, subprocess

ROOT = Path(__file__).resolve().parent
PLAY = Path('F:/Games/2NX2Navi - WIP 11')

def digest(p):
    with p.open('rb') as f: return hashlib.file_digest(f,'sha256').hexdigest()

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('variant',choices=['baseline','candidate'])
    ap.add_argument('--diagnostic', action='store_true')
    ap.add_argument('--area-history', action='store_true')
    a=ap.parse_args(); out=ROOT/a.variant
    if a.diagnostic: out=out/'diagnostic'
    if a.area_history:
        assert not a.diagnostic
        out=out/'area-history'
    dest=out/'stage'
    m=json.loads((out/'manifest.json').read_text())
    assert digest(out/'ocarina.exe')==m['sha256']
    assert not dest.exists(), 'Stage exists; do not overwrite a potentially running executable'
    dest.mkdir(); files=[]; links=[]; copied=0
    # Executable is a private copy so incremental linking cannot alter a running staged image.
    shutil.copyfile(out/'ocarina.exe',dest/'ocarina.exe');files.append('ocarina.exe')
    for src in PLAY.iterdir():
        if src.is_dir() and (src.name in ('exefs','romfs','mods','shader-cache') or src.name.startswith('romfs-patches-')):
            env=dict(os.environ,RESOURCE_LINK=str(dest/src.name),RESOURCE_SOURCE=str(src))
            subprocess.run(['powershell.exe','-NoProfile','-NonInteractive','-Command',
                "$ErrorActionPreference='Stop'; New-Item -ItemType Junction -Path $env:RESOURCE_LINK -Target $env:RESOURCE_SOURCE | Out-Null"],env=env,check=True)
            links.append(src.name)
        elif src.suffix.lower()=='.dll' or src.name in ('nx2navi_xlate.exe','nx2navi_xlate.id','romfs-index.bin','romfs-check.json'):
            try:
                os.symlink(src,dest/src.name);links.append(src.name)
            except OSError:
                copied+=src.stat().st_size
                if copied>256*1024*1024: raise RuntimeError('Dependency copy cap reached; use symlink-capable staging')
                shutil.copyfile(src,dest/src.name);files.append(src.name)
    shutil.copyfile(PLAY/'nx2navi.ini',dest/'nx2navi.ini');files.append('nx2navi.ini')
    # No profile link: every run creates and owns only a disposable benchmark-save copy.
    record=dict(exe_sha256=m['sha256'],files=files,links=links,copied_dependency_bytes=copied,
                dll_hashes={p.name:digest(p) for p in dest.glob('*.dll')},source=str(PLAY))
    (dest/'stage.json').write_text(json.dumps(record,indent=2))
    print(dest)

if __name__=='__main__':main()
