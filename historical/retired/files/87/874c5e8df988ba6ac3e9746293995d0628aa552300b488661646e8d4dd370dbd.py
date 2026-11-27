from pathlib import Path
import json, runpy, subprocess
root=Path.cwd()
stage=root/'build/private-gpa-definite/native-attribution'
checkpoints=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints')
frozen=checkpoints/'next-joint-foundation-wide/worktree-frozen'
base=checkpoints/'diagnostic-next7-ordered-ubo-gpa-material/archived-input'
runtime=frozen/'runtime'
overlay=stage/'attribution-overlay.json'
names={f.name:f for f in (base/'runtime').iterdir() if f.is_file()}
names.update({f.name:f for f in (stage/'runtime').iterdir()})
overlay.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':[{'type':'directory','name':runtime.as_posix(),
  'contents':[{'type':'file','name':name,'external-contents':p.as_posix()} for name,p in names.items()]}]}))
kit=runpy.run_path(str(root/'tools/make_game.py'))
folder=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc,cxx,env,vma=kit['toolchain'](folder)
hdr=Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
cache=Path('F:/Games/2X2Navi/build-cache')
incs=['-ivfsoverlay',str(overlay)]+[flag for path in (runtime,hdr,hdr/'ui',runtime/'third_party/imgui',cache/'lift',cache/'gen',vma)
  for flag in ('-I',str(path))]
for name in ('vk_exec_draw.c','vk_gpa.c'):
    command=kit['runtime_cmd'](cc,cxx,incs)(runtime/name,stage/'unused.o')
    del command[command.index('-o'):command.index('-o')+2]
    command[command.index('-c')]='-fsyntax-only'
    subprocess.run(command, env=env, cwd=root, check=True)
    print(name,'exact qualified-source diagnostic syntax passed')
