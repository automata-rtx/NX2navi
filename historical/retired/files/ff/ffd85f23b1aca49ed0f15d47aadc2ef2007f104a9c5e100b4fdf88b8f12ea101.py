"""Compile the real common effects and registry source with mocked native recording fates."""
from hashlib import sha256
import json,os
from pathlib import Path
import subprocess

HERE=Path(__file__).resolve().parent
BUILD=HERE.parent
LANE=HERE/'lane/runtime'
PARENT=BUILD/'resource-core-hybrid-bound-buffer-on-footprint'
FROZEN=PARENT/'baseline-011d4401/runtime'
SCOPE=BUILD/'resource-core-hybrid-native-copy-domain/physical-scopes-on-011d/0f0ad2069a080c43/runtime'
SOURCE=BUILD/'resource-core-hybrid-canonical-frontier-on-12g/host-command-effects.c'
compiler=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe')
env=dict(os.environ,PATH=str(compiler.parent)+os.pathsep+os.environ['PATH'])
data=SOURCE.read_text()
prefix=data.split('typedef struct EffectBufferPreservation',1)[0]
prefix='\n'.join(x for x in prefix.split('\n') if not x.startswith('static int nvn_gpu_only('))
selected=(LANE/'resource_command_effects.c').read_text().split('typedef struct EffectBufferPreservation',1)[1]
fixture=HERE/'host-effects.c'
fixture.write_text(prefix+'typedef struct EffectBufferPreservation'+selected+
    '\nint vk_regular_buffer_trace(void){return 0;}\n'+(HERE/'control.c').read_text(encoding='utf-8-sig'))
exe=HERE/'host-effects.exe'
cmd=[str(compiler),'-std=gnu11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all',
     '-DRC_REGISTRY_SINGLE_THREADED','-I',str(LANE),'-I',str(SCOPE),'-I',str(PARENT/'inputs/runtime'),
     '-I',str(FROZEN),str(fixture),str(SCOPE/'resource_core_registry.c'),'-o',str(exe)]
subprocess.run(cmd,env=env,check=True)
result=subprocess.run([str(exe)],env=env,check=True,capture_output=True,text=True)
(HERE/'host-check.json').write_text(json.dumps({'passed':True,'cases':12,'result':result.stdout.rstrip(),
    'resource_command_effects_sha256':sha256((LANE/'resource_command_effects.c').read_bytes()).hexdigest(),
    'registry_sha256':sha256((SCOPE/'resource_core_registry.c').read_bytes()).hexdigest()},indent=2)+'\n')
print(result.stdout,end='')

