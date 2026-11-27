from pathlib import Path
import json,os,runpy,subprocess,sys
root=Path.cwd()
sys.path.insert(0,str(root/'tools'))
kit=runpy.run_path(str(root/'tools/make_game.py'))
msys=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc,cxx,env,vma=kit["toolchain"](msys)
rt=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-bound-feedback-proof/archived-input/runtime')
sr=root/'build/private-pool-index-input/combined/runtime'
hdr=Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
cache=Path('F:/Games/2X2Navi/build-cache')
overlay=sr.parent/'syntax-overlay.json'
overlay.write_text(json.dumps({"version":0,"case-sensitive":False,"roots":[
 {"type":"directory","name":rt.as_posix(),"contents":[
  {"type":"file","name":name,"external-contents":(sr/name).as_posix()}
  for name in ('vk_exec_draw.c','vk_exec.c','vk_exec.h','resource_core_registry.c','resource_core_registry.h','gfx.h','gfx_shader.c','shader_pool_indices.h')
 ]}]}))
inc=['-ivfsoverlay',str(overlay)]+[part for p in [rt,hdr,hdr/'ui',rt/'third_party/imgui',cache/'lift',cache/'gen',vma] for part in ['-I',str(p)]]
for source in ('vk_exec_draw.c','vk_exec.c','resource_core_registry.c','gfx_shader.c'):
    cmd=kit["runtime_cmd"](cc,cxx,inc)(rt/source,sr/'throwaway.o')
    at=cmd.index('-o')
    del cmd[at:at+2]
    cmd[cmd.index('-c')]='-fsyntax-only'
    if subprocess.run(cmd,env=env).returncode:
        sys.exit(1)
    print(source, 'syntax PASS')




