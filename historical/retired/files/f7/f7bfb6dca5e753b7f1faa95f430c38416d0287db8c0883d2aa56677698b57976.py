from pathlib import Path
import hashlib,json,os,subprocess,tempfile
ROOT=Path(r'E:\OOT Remake Recomp Project\.worktrees\resource-path')
HERE=Path(__file__).parent
CC=Path(r'C:\Users\Andrew\AppData\Local\Programs\2NX2Navi\toolchain\msys64\ucrt64\bin\clang.exe')
sources=['runtime/resource_core_effects.c','runtime/resource_core_effects.h','runtime/resource_core_effect_recipes.inc','tests/resource_core_effects_check.c','tests/resource_effect_recipe_adversarial.c']
identity={name:hashlib.sha256((ROOT/name).read_bytes()).hexdigest() for name in sources}
text=(HERE.parent/'effect-native-envelope.c').read_text().replace('#include "resource_core_effects.h"','#include "'+(ROOT/'runtime/resource_core_effects.c').as_posix()+'"')
text=text.replace('RcEffectMemo *memo=', r'printf("{\"recipe_enabled\":%d,\"original_writes\":%zu,\"variants\":%u,\"nodes\":%u}\n",p->recipes,rc_effect_write_count(p),p->neffect,p->nnode);'+'\n RcEffectMemo *memo=')
files=sorted(HERE.parent.joinpath('next7-workflow/effect-inputs/attempt-08').glob('*-0-worker.effect'))
with tempfile.TemporaryDirectory(prefix='native-proof-',dir=HERE) as tmp:
 source=Path(tmp)/'native.c';source.write_text(text);exe=Path(tmp)/'native.exe'
 subprocess.run([str(CC),'-std=c11','-O2','-Wall','-Wextra','-Werror','-I'+str(ROOT/'runtime'),str(source),'-o',str(exe)],check=True)
 rows=[]
 for path in files:
  lines=subprocess.check_output([str(exe),str(path)],text=True).splitlines();row={'capsule':path.name,'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),**json.loads(lines[0]),**json.loads(lines[1])};rows.append(row)
  print(path.name[:8],row,flush=True)
out={'boundary':'Native host callbacks copy exact captured bytes; renderer descriptor lookup cost and live-input availability are not measured. No route or performance acceptance.','source_sha256':identity,'clang':subprocess.check_output([str(CC),'--version'],text=True).splitlines()[0],'flags':['-std=c11','-O2','-Wall','-Wextra','-Werror'],'families':rows}
(HERE.parent/'effect-enabled-native-evidence.json').write_text(json.dumps(out,indent=2))
