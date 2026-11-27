import json,runpy,subprocess,sys
from pathlib import Path
root=Path.cwd()
stage=root/'build/private-native-image-baseline'
rt=root/'runtime'
sys.path.insert(0,str(root/'tools'))
kit=runpy.run_path(str(root/'tools/make_game.py'))
msys=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc,cxx,env,vma=kit['toolchain'](msys)
hdr=Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
cache=Path('F:/Games/2X2Navi/build-cache')
vr=stage/'syntax-overlay.json'
vr.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':[{'type':'directory','name':rt.as_posix(),'contents':[
    {'type':'file','name':file,'external-contents':(stage/file).as_posix()} for file in ('vk_memory.c','vk.h')]}]}))
incs=['-ivfsoverlay',str(vr)]+[flag for path in (rt,hdr,hdr/'ui',rt/'third_party/imgui',cache/'lift',cache/'gen',vma)
    for flag in ('-I',str(path))]
args=kit['runtime_cmd'](cc,cxx,incs)(rt/'vk_memory.c',stage/'unused.o')
offset=args.index('-o')
del args[offset:offset+2]
args[args.index('-c')]='-fsyntax-only'
subprocess.run(args,env=env,check=True,cwd=root)
print('physical image baseline native Clang syntax PASS')
