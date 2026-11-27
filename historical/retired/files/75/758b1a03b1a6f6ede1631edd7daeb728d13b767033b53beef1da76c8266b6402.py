"""Private NEXT tour counter observer. Preparation does not compile or launch."""
from pathlib import Path
import argparse, hashlib, importlib.util, json, shutil, subprocess, sys

HERE=Path(__file__).resolve().parent
PROJECT=HERE.parent.parent
OUT=HERE/'next-counters'
BASE=HERE/'next5-workflow/candidate'
REPO=PROJECT/'.worktrees/resource-path'
sys.path.insert(0,str(HERE));sys.path.insert(0,str(PROJECT/'tools'))

def digest(path):
    with Path(path).open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()

def load(name,path):
    spec=importlib.util.spec_from_file_location(name,path)
    module=importlib.util.module_from_spec(spec);sys.modules[name]=module;spec.loader.exec_module(module);return module

def prepare():
    original=BASE/'area-history';manifest=json.loads((original/'manifest.json').read_text())
    assert manifest['version'].startswith('NEXT - ') and manifest['version'][7:].isdigit() and manifest['diagnostic_only']
    assert digest(original/'ocarina.exe')==manifest['sha256']
    for name,h in manifest['input_hashes'].items():assert digest(REPO/name)==h, 'Rebuild candidate tour before observing: '+name
    parent_source=BASE/'area-history-source/runtime/vk_texture.c'
    assert digest(parent_source)==manifest['overlay']['sources']['vk_texture.c'], 'Parent diagnostic texture source changed'
    source=OUT/'candidate/source/runtime/vk_texture.c';source.parent.mkdir(parents=True,exist_ok=True)
    overlay=HERE/'next5-counter-overlay.py';observer=load('next_counter_overlay',overlay)
    source.write_text(observer.apply(parent_source.read_text()))
    out=OUT/'candidate/area-history';out.mkdir(parents=True,exist_ok=True)
    prep=dict(schema=1,source=str(source),source_sha256=digest(source),parent_source_sha256=digest(parent_source),
              parent_exe_sha256=manifest['sha256'],overlay_sha256=digest(overlay),compiled=False,
              version=manifest['version'],base=manifest['base'],normal_sha256=manifest['normal_sha256'],
              note='Cumulative material/reclaim counters; instantaneous pending/deficit gauges. One snapshot per60frames. TRACE remains empty.')
    (out/'preparation.json').write_text(json.dumps(prep,indent=2))
    print('PREPARED counter observer only:',source,flush=True)
    return source,out,manifest,prep

def build():
    source,out,manifest,prep=prepare()
    sys.path.insert(0,str(REPO/'tools'));import make_game as kit
    tc=Path('C:/msys64/ucrt64')
    if not (tc/'bin/clang.exe').exists():tc=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
    cc,cxx,env,vma=kit.toolchain(tc);rt=REPO/'runtime';headers=PROJECT/'build/save-thumbnail-test';game=Path('F:/Games/2X2Navi')
    incs=[source.parent,rt,headers,headers/'ui',rt/'third_party/imgui',game/'build-cache/lift',game/'build-cache/gen',vma]
    command=kit.runtime_cmd(cc,cxx,['-I'+str(p) for p in incs],first=kit.vulkan_headers(cc,env))
    obj=out/'rt_vk_texture.o';args=command(source,obj);args[1:1]=['-DAREA_HISTORY_DIAGNOSTIC=1']
    subprocess.run(args,env=env,check=True)
    paths=[Path(line.strip('"')) for line in (BASE/'area-history/link.rsp').read_text().splitlines() if line]
    assert sum(p.name==obj.name for p in paths)==1
    paths=[obj if p.name==obj.name else p for p in paths]
    rsp=out/'link.rsp';rsp.write_text('\n'.join('"'+p.as_posix()+'"' for p in paths))
    exe=out/'ocarina.exe';subprocess.run([cxx,'-Wl,--stack,16777216','-o',exe,'@'+str(rsp),'-L',tc/'lib',*kit.LINK_LIBS],env=env,check=True)
    for name,h in manifest['input_hashes'].items():assert digest(REPO/name)==h, 'Source changed during observer build'
    assert digest(source)==prep['source_sha256']
    prep['compiled']=True;manifest.update(exe=str(exe),sha256=digest(exe),counter_observer=prep)
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2));(out/'preparation.json').write_text(json.dumps(prep,indent=2))
    print('BUILT COUNTER OBSERVER',exe,manifest['sha256'],flush=True)

def stage():
    module=load('stage',HERE/'stage.py');module.ROOT=OUT
    sys.argv=['stage.py','candidate','--area-history'];module.main()
    dest=OUT/'candidate/area-history/stage';reference=BASE/'area-history/stage'
    old=json.loads((reference/'stage.json').read_text());new=json.loads((dest/'stage.json').read_text())
    assert old['dll_hashes']==new['dll_hashes'], 'Changed runtime dependencies'
    shutil.copyfile(reference/'nx2navi.ini',dest/'nx2navi.ini')

def run(repeat):
    assert repeat>0
    module=load('run_tour',HERE/'run_tour.py');module.ROOT=OUT
    import session,control,benchmark_roundtrip
    manifest=json.loads((OUT/'candidate/area-history/manifest.json').read_text())
    assert manifest['counter_observer']['compiled']
    session.RUNS=OUT/'tour-runs';session.BASE=control.BASE=benchmark_roundtrip.BASE=manifest['base']
    sys.argv=['run_tour.py','candidate',str(repeat),'--launch'];module.main()

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('command',choices=('prepare','build','stage','run'));p.add_argument('--repeat',type=int,default=1)
    a=p.parse_args()
    # Preserve the previous observer executable, stage and results when the parent candidate advances.
    global OUT
    version=json.loads((BASE/'area-history/manifest.json').read_text())['version']
    assert version.startswith('NEXT - ') and version[7:].isdigit(), 'Unexpected candidate version'
    iteration=int(version[7:])
    assert iteration>=2
    OUT=HERE/('next-counters' if iteration==2 else 'next-counters-'+str(iteration))
    if a.command=='prepare':prepare()
    elif a.command=='build':build()
    elif a.command=='stage':stage()
    else:run(a.repeat)

if __name__=='__main__':main()
