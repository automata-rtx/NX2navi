"""Build Legacy or its isolated resource candidate; never install or launch."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse, hashlib, json, subprocess, sys

ROOT = Path(__file__).resolve().parent
PROJECT = ROOT.parent.parent
BASE = 'e86ea45e5d7434c46da1af4fb3e8fc153970f16b'

def digest(p):
    with Path(p).open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('variant', choices=['baseline', 'candidate'])
    ap.add_argument('--jobs', type=int, default=4)
    a = ap.parse_args()
    repo = PROJECT / '.worktrees' / ('legacy-checkpoint' if a.variant == 'baseline' else 'resource-path')
    commit = subprocess.check_output(['git','-C',str(repo),'rev-parse','HEAD'],text=True).strip()
    assert commit == BASE, 'Review a changed source base before building'
    if a.variant == 'baseline':
        assert not subprocess.check_output(['git','-C',str(repo),'status','--porcelain']), 'Baseline must be clean'
    out = ROOT / a.variant
    out.mkdir(exist_ok=True)
    rt = repo / 'runtime'
    tracked = subprocess.check_output(['git','-C',str(repo),'ls-files','runtime','tools/make_game.py','tools/build_game.py','tools/build_shaders.py','VERSION'],text=True).splitlines()
    tracked += subprocess.check_output(['git','-C',str(repo),'ls-files','--others','--exclude-standard','runtime'],text=True).splitlines()
    input_hashes = {p:digest(repo/p) for p in sorted(set(tracked)) if (repo/p).is_file()}
    headers = PROJECT / 'build/save-thumbnail-test'
    prior = PROJECT / 'build/wip11-play'
    game = Path('F:/Games/2X2Navi')
    sys.path.insert(0,str(repo/'tools'))
    import make_game as kit, build_shaders
    tc = Path('C:/msys64/ucrt64')
    if not (tc/'bin/clang.exe').exists():
        tc = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
    cc,cxx,env,vma = kit.toolchain(tc)
    for src,h in build_shaders.sources(rt):
        old = headers/h.relative_to(rt)
        txt = build_shaders.read_text(old)
        assert txt and (txt == build_shaders.assembled_text(src) if src.suffix == '.py' else f'// source sha256 {build_shaders.source_hash(src)}' in txt), old
    # Generated game code is unchanged from the playable WIP11 build; reject lifter/patch/interface changes.
    for rel in ('recomp', 'include'):
        assert not subprocess.check_output(['git','-C',str(repo),'diff',BASE,'--',rel]), f'Generated-object compatibility changed: {rel}'
    incs = [rt,headers,headers/'ui',rt/'third_party/imgui',game/'build-cache/lift',game/'build-cache/gen',vma]
    command = kit.runtime_cmd(cc,cxx,['-I'+str(p) for p in incs],first=kit.vulkan_headers(cc,env))
    obj = out/'objects'; obj.mkdir(exist_ok=True)
    sources = kit.runtime_sources()+[(kit.modules_c(game/'build-cache/lift',game,obj),'modules.o')]
    source_before = {str(p):digest(p) for p,_ in sources}
    common = hashlib.sha256((repo/'VERSION').read_bytes())
    for p in sorted(rt.rglob('*')):
        if p.is_file() and p.suffix in ('.h','.inc'):
            common.update(p.relative_to(rt).as_posix().encode()); common.update(p.read_bytes())
    fingerprints = {}
    old = json.loads((out/'compiled.json').read_text()) if (out/'compiled.json').exists() else {}
    def compile(item):
        src,name = item; cmd = command(src,obj/name)
        sig = hashlib.sha256(src.read_bytes()+common.digest()+json.dumps(cmd).encode()).hexdigest()
        if old.get(name) != sig or not (obj/name).exists():
            subprocess.run(cmd,env=env,check=True)
        fingerprints[name]=sig
    print(f'Building {a.variant}: {len(sources)} runtime objects, at most {a.jobs} workers.',flush=True)
    try:
        with ThreadPoolExecutor(max_workers=min(max(a.jobs,1),4)) as pool:
            list(pool.map(compile,sources))
    finally:
        (out/'compiled.json').write_text(json.dumps(fingerprints,indent=2))
    assert all(digest(Path(p)) == h for p,h in source_before.items()), 'Sources changed during compilation; rerun after edits finish'
    (out/'compiled.json').write_text(json.dumps(fingerprints,indent=2))
    prior_paths = [Path(x.strip('"')) for x in (prior/'link.rsp').read_text().splitlines() if x]
    runtime_names = {name for _,name in sources}
    paths = [obj/p.name if p.name in runtime_names else p for p in prior_paths
             if not p.name.startswith('rt_') or p.name in runtime_names]
    added = runtime_names - {p.name for p in paths}
    paths.extend(obj/n for n in sorted(added))
    assert all(p.is_file() for p in paths)
    rsp=out/'link.rsp'; rsp.write_text('\n'.join('"'+p.as_posix()+'"' for p in paths))
    exe=out/'ocarina.exe'
    subprocess.run([cxx,'-Wl,--stack,16777216','-o',exe,'@'+str(rsp),'-L',tc/'lib',*kit.LINK_LIBS],env=env,check=True)
    assert all(digest(repo/p)==h for p,h in input_hashes.items()), 'Build inputs changed during build; rerun'
    manifest=dict(variant=a.variant,version=kit.kit_version(),base=commit,exe=str(exe),sha256=digest(exe),
                  source_diff=subprocess.check_output(['git','-C',str(repo),'diff',BASE],text=True),
                  runtime_objects=len(sources),compiler=str(cc),generated_objects={str(p):digest(p) for p in paths if p.parent != obj},
                  source_hashes={str(p.relative_to(repo)):digest(p) for p,_ in sources if p.is_relative_to(repo)},
                  input_hashes=input_hashes)
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2))
    print(f'BUILT {exe} SHA256 {manifest["sha256"]}',flush=True)

if __name__ == '__main__': main()
