from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json, os, subprocess
here=Path.cwd()/'build/resource-core-hybrid-native-effect-origin'
p=here.parent/'resource-core-hybrid-bound-buffer-on-footprint'
original=p/'baseline-011d4401/runtime'
capture=json.loads((here.parent/'compatibility-9e33-current-allocator/input-manifest.json').read_text())
template=capture['compile']['vk_texture.c']
source=Path(template[-1]).parent
env=dict(os.environ,PATH=str(Path(template[0]).parent)+os.pathsep+os.environ['PATH'])
def verify(name, updates):
 dest=here/name
 dest.mkdir(exist_ok=True)
 roots=[{'type':'file','name':str(source/f.name),'external-contents':str(f)} for f in sorted(updates.values())]
 overlay=dest/'overlay.json'
 overlay.write_text(json.dumps({'version':0,'use-external-names':False,'case-sensitive':False,'roots':roots}))
 units=sorted({f for f in updates if f.endswith('.c') and Path(f) in set(Path(x) for x in units_names)})
 def run(f):
  args=capture['compile'].get(f,template).copy()
  args[args.index('-ivfsoverlay')+1]=str(overlay)
  i=args.index('-o')
  args[i:i+2]=['-fsyntax-only']
  args.remove('-c')
  args[-1]=str(source/f)
  subprocess.run(args,cwd=dest,env=env,check=True)
 with ThreadPoolExecutor(max_workers=2) as pool: list(pool.map(run,units))
 report={'status':'syntax passed','units':units,'source_hashes':{k:sha256(v.read_bytes()).hexdigest() for k,v in updates.items() if (here in v.parents)}}
 if name.endswith('companion-stub'): report['status']='syntax passed with declaration-compatible sampler stub only'
 (dest/'source-check.json').write_text(json.dumps(report,indent=2)+'\n')
 print(name,units,flush=True)
units_names='vk_gpa.c vk_memory.c vk_texture.c vk_exec_draw.c vk_exec.c vk_exec_xfer.c vk_sync.c vk_backend.c vk_exec_probe.c resource_command_effects.c resource_core_registry.c'.split()
updates={f.name:f for f in original.iterdir() if f.is_file()}
for root in (p/'inputs/runtime',here/'lane/runtime'):
 updates.update({f.name:f for f in root.iterdir() if f.is_file()})
scope=here.parent/'resource-core-hybrid-native-copy-domain/physical-scopes-on-011d/0f0ad2069a080c43/runtime'
updates.update({f.name:f for f in scope.iterdir() if f.is_file()})
verify('source-check', updates)
fixture = {f.name:f for f in (here/'focused-native/fixture/runtime').iterdir() if f.is_file()}
if fixture:
 verify('source-check-fixture', {**updates, **fixture})
