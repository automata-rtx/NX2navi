import json, runpy, subprocess, sys
from pathlib import Path
from zipfile import ZipFile

root=Path.cwd()
stage=root/'build/private-mfb-disjoint/pass-tail'
rt=root/'runtime'
exact=stage/'exact-661be258/runtime'
sys.path.insert(0,str(root/'tools'))
kit=runpy.run_path(str(root/'tools/make_game.py'))
msys=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc,cxx,env,vma=kit['toolchain'](msys)
hdr=Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
cache=Path('F:/Games/2X2Navi/build-cache')
vr=stage/'syntax-overlay.json'
vr.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':[{'type':'directory','name':rt.as_posix(),'contents':[
    {'type':'file','name':name,'external-contents':(exact/name).as_posix()} for name in ('vk_exec.c','vk_exec.h','vk_exec_draw.c')
]}]}))
incs=['-ivfsoverlay',str(vr)]+[flag for path in (rt,hdr,hdr/'ui',rt/'third_party/imgui',cache/'lift',cache/'gen',vma)
    for flag in ('-I',str(path))]
for source in ('vk_exec.c','vk_exec_draw.c'):
    c=kit['runtime_cmd'](cc,cxx,incs)(rt/source,stage/'unused.o')
    index=c.index('-o')
    del c[index:index+2]
    c[c.index('-c')]='-fsyntax-only'
    subprocess.run(c,env=env,check=True,cwd=root)
    print(source,'syntax PASS')
