"""Apply the same existing compact-recorder/360-controller overlay to each build."""
from pathlib import Path
import argparse, hashlib, json, shutil, subprocess, sys
from build import ROOT, PROJECT, digest

def main():
    ap=argparse.ArgumentParser(description=__doc__);ap.add_argument('variant',choices=['baseline','candidate']);a=ap.parse_args()
    repo=PROJECT/'.worktrees'/('legacy-checkpoint' if a.variant=='baseline' else 'resource-path')
    base=ROOT/a.variant;out=base/'diagnostic';out.mkdir(exist_ok=True)
    source=base/'diagnostic-source';rt=repo/'runtime'
    patch=PROJECT/'build/kakariko-wip7/benchmark-instrumentation.patch'
    original={}
    for name in ('input.c','perf.c','vk_dlaa.c'):
        dst=source/'runtime'/name;dst.parent.mkdir(parents=True,exist_ok=True)
        shutil.copyfile(rt/name,dst);original[name]=digest(rt/name)
    # The overlay modifies three copied current-source units only, never old full runtime files.
    args=['git','apply','--ignore-space-change','--ignore-whitespace','--directory='+source.relative_to(PROJECT).as_posix(),str(patch)]
    subprocess.run(args[:2]+['--check']+args[2:],cwd=PROJECT,check=True)
    subprocess.run(args,cwd=PROJECT,check=True)
    sys.path.insert(0,str(repo/'tools'));import make_game as kit
    tc=Path('C:/msys64/ucrt64')
    if not (tc/'bin/clang.exe').exists():tc=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
    cc,cxx,env,vma=kit.toolchain(tc);headers=PROJECT/'build/save-thumbnail-test';game=Path('F:/Games/2X2Navi')
    incs=[rt,headers,headers/'ui',rt/'third_party/imgui',game/'build-cache/lift',game/'build-cache/gen',vma]
    cmd=kit.runtime_cmd(cc,cxx,['-I'+str(p) for p in incs],first=kit.vulkan_headers(cc,env))
    replaced={}
    for name in original:
        obj=out/('rt_'+Path(name).stem+'.o')
        subprocess.run(cmd(source/'runtime'/name,obj),env=env,check=True);replaced[obj.name]=obj
        assert digest(rt/name)==original[name], 'Source changed during diagnostic build; rebuild base first'
    paths=[Path(x.strip('"')) for x in (base/'link.rsp').read_text().splitlines() if x]
    paths=[replaced.get(p.name,p) for p in paths]
    rsp=out/'link.rsp';rsp.write_text('\n'.join('"'+p.as_posix()+'"' for p in paths))
    exe=out/'ocarina.exe';subprocess.run([cxx,'-Wl,--stack,16777216','-o',exe,'@'+str(rsp),'-L',tc/'lib',*kit.LINK_LIBS],env=env,check=True)
    m=json.loads((base/'manifest.json').read_text());m.update(exe=str(exe),sha256=digest(exe),diagnostic_only=True,
        production_sha256=m['sha256'],overlay_patch=str(patch),overlay_sha256=digest(patch),
        overlay_sources={name:digest(source/'runtime'/name) for name in original},overlay_originals=original)
    (out/'manifest.json').write_text(json.dumps(m,indent=2));print('DIAGNOSTIC BUILT',exe,m['sha256'],flush=True)

if __name__=='__main__':main()
