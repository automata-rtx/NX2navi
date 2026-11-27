import json,os,subprocess
from pathlib import Path

r=Path('build/resource-core-hybrid-renderer-fallbacks').resolve()
source=r/'baseline-5e70ed1e'
lane=r/'integrated-inputs/440c0c98b84466dd/lane'
overlay=r/'offline/local-source-overlay.json'
root=[{'type':'file','name':(source/p.relative_to(lane)).as_posix(),'external-contents':p.as_posix()}
      for p in lane.rglob('*') if p.is_file()]
overlay.write_text(json.dumps({'version':0,'use-external-names':False,'case-sensitive':False,'roots':root}))
prior=r.parent/'resource-core-hybrid-mesh-finite-writes-trace'
templates=json.loads((prior/'input-manifest.json').read_text())['compile']
stem=templates['vk_exec_draw.c']
old_root=Path(stem[-1]).parent.parent
cmd=stem[:1]+['-ivfsoverlay',str(overlay),'-fsyntax-only']
for arg in stem[stem.index('-std=gnu11'):stem.index('-o')]:
    cmd.append(arg.replace(str(old_root),str(source)))
env=os.environ.copy()
env['PATH']=str(Path(cmd[0]).parent)+os.pathsep+env['PATH']
for name in ('vk_exec_draw.c','vk_exec_xfer.c','vk_texture.c','vk_memory.c'):
    print('Clang syntax',name,flush=True)
    subprocess.run([*cmd,str(source/'runtime'/name)],env=env,check=True)
