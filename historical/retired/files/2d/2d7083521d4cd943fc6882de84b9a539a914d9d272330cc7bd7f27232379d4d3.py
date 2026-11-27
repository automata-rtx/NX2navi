import json,os,subprocess
from pathlib import Path

root=Path('build').resolve()
r=root/'resource-core-hybrid-player-table-delta-flush'
prior=root/'resource-core-hybrid-player-table-delta'
source=prior/'baseline-0065207b'
lane=r/'integrated-inputs/ebe1bb52679de822/lane'
overlay=r/'offline/source-overlay.json'
templates=json.loads((prior/'input-manifest.json').read_text())['compile']
archived=Path(templates['vk_exec_draw.c'][-1]).parent.parent
entries={}
for row in json.loads((prior/'overlay.json').read_text())['roots']:
    relative=Path(row['name']).relative_to(archived)
    entries[relative]=Path(row['external-contents'])
for p in lane.rglob('*'):
    if p.is_file():
        entries[p.relative_to(lane)]=p
roots=[{'type':'file','name':(source/p).as_posix(),'external-contents':target.as_posix()} for p,target in entries.items()]
overlay.write_text(json.dumps({'version':0,'use-external-names':False,'case-sensitive':False,'roots':roots}))
for name in ('vk_exec_draw.c','vk_pipeline.c'):
    stem=templates.get(name,templates['vk_exec_draw.c'])
    cmd=stem[:1]+['-ivfsoverlay',str(overlay),'-fsyntax-only']
    for arg in stem[stem.index('-std=gnu11'):stem.index('-o')]:
        cmd.append(arg.replace(str(archived),str(source)))
    env=os.environ.copy()
    env['PATH']=str(Path(cmd[0]).parent)+os.pathsep+env['PATH']
    subprocess.run([*cmd,str(source/'runtime'/name)],env=env,check=True)
    print('Clang syntax passed',name)
