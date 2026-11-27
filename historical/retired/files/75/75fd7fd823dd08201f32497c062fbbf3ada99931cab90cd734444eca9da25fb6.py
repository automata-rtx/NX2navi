from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
root = Path.cwd()
private = root / 'build/private-widen-index-refusal'
runtime = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-retained-argument-mirror/worktree-frozen/runtime')
tool = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cache = Path('F:/Games/2X2Navi/build-cache')
headers = Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
sources = sorted((private/'overlay/runtime').glob('*'))
overlay = private/'overlay.json'
overlay.write_text(json.dumps(dict(version=0, **{'case-sensitive':False, 'use-external-names':False}, roots=[dict(type='file',name=(runtime/path.name).as_posix(), **{'external-contents':path.as_posix()}) for path in sources])))
includes = [runtime, headers, headers/'ui', runtime/'third_party/imgui', cache/'lift', cache/'gen', tool/'include/vma']
env = dict(os.environ,PATH=str(tool/'bin')+os.pathsep+os.environ['PATH'])
def run(path):
    subprocess.run([str(tool/'bin/clang.exe'),'-fsyntax-only','-std=gnu11','-fno-strict-aliasing','-ivfsoverlay',str(overlay), *['-I'+str(p) for p in includes],str(runtime/path.name)],env=env,check=True)
    return path.name
with ThreadPoolExecutor(2) as executor:
    for name in executor.map(run, [path for path in sources if path.suffix=='.c']):
        print('Syntax passed',name)
