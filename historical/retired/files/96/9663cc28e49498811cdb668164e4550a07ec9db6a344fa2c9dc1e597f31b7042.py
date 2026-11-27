from pathlib import Path
import ctypes as C, importlib.util, os, json, subprocess, tempfile, _ctypes
ROOT=Path(r'E:\OOT Remake Recomp Project\.worktrees\resource-path')
HERE=Path(__file__).parent
CC=Path(r'C:\Users\Andrew\AppData\Local\Programs\2NX2Navi\toolchain\msys64\ucrt64\bin\clang.exe')
spec=importlib.util.spec_from_file_location('capsules',ROOT/'tests/resource_core_effects_capsule.py');m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
files=sorted(HERE.parent.joinpath('next7-workflow/effect-inputs/attempt-08').glob('*.effect'))
with tempfile.TemporaryDirectory(prefix='scoped-proof-',dir=HERE) as tmp:
 dll=Path(tmp)/'effects.dll'
 subprocess.run([str(CC),'-std=c11','-O2','-Wall','-Wextra','-Werror','-shared','-Wl,--export-all-symbols','-I'+str(ROOT/'runtime'),str(ROOT/'runtime/resource_core_effects.c'),'-o',str(dll)],check=True)
 lib=C.CDLL(str(dll));m.configure(lib)
 try:
  rows=[]
  for path in files:
   row=m.replay(lib,m.capsule(path));rows.append(row)
   print(path.name[:10],row['status'],len(row.get('ranges',[])),round(row['compile_ms'],2),round(row.get('evaluate_ms_with_python_callbacks',0),3),flush=True)
 finally:
  _ctypes.FreeLibrary(lib._handle);lib._handle=0
(HERE.parent/'effect-attempt08-enabled-recipes.json').write_text(json.dumps({'boundary':'Exact enabled runtime source; immutable captured inputs only, no route or performance acceptance.','capsules':rows},indent=2))
