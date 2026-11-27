from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json, os, subprocess
here=Path.cwd()/'build/resource-core-hybrid-finite-gpa-footprint'
p=here.parent/'resource-core-hybrid-finite-gpa-on-mirror'
original=p/'baseline-56a6df9d/runtime'
capture=json.loads((here.parent/'compatibility-9e33-current-allocator/input-manifest.json').read_text())
template=capture['compile']['vk_texture.c']
source=Path(template[-1]).parent
env=dict(os.environ,PATH=str(Path(template[0]).parent)+os.pathsep+os.environ['PATH'])
units_names=['vk_gpa.c']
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
updates={f.name:f for f in original.iterdir() if f.is_file()}
for root in (p/'inputs/runtime',here/'lane/runtime'):
 updates.update({f.name:f for f in root.iterdir() if f.is_file()})
verify('source-check',updates)

dest=here/'source-check'
f='vk_gpa.c'
overlay=dest/'overlay.json'
test=here/'host-check.c'
exe=dest/'host-gpa.exe'
args=capture['compile'].get(f,template).copy()
args[args.index('-ivfsoverlay')+1]=str(overlay)
args[args.index('-o')+1]=str(exe)
args.remove('-c')
args.remove('-w')
args += ['-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all',str(test)]
args[args.index(str(Path(template[-1]))) if str(Path(template[-1])) in args else args.index(str(Path(capture['compile'][f][-1])))]=str(source/f)
subprocess.run(args,cwd=dest,env=env,check=True)
p=subprocess.run([exe],cwd=dest,env=env,check=True,capture_output=True,text=True)
(dest/'host-check.log').write_text(p.stdout)
print(p.stdout,end='')

