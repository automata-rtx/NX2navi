import json, subprocess
from pathlib import Path
r=Path.cwd(); stage=r/'build/private-gpa-definite'
tests,rt=r/'tests',r/'runtime'
roots=[]
for x in (rt, tests):
    src=stage/'edit'/x.name
    roots.append({'type':'directory','name':x.as_posix(),'contents':[{'type':'file','name':f.name,
                  'external-contents':f.as_posix()} for f in src.iterdir()]})
overlay=stage/'gpa-test-overlay.json'
overlay.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':roots}))
folder=Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc=folder/'bin/clang.exe'
exe=stage/'gpa-provider-test.exe'
subprocess.run([cc,'-ivfsoverlay',overlay,'-std=gnu11','-O1','-Wall','-Wextra','-Werror',
    '-fno-strict-aliasing','-fsanitize=undefined','-fsanitize-trap=all','-DRC_BUDGET_TEST','-I',rt,'-I',folder/'include/vma',
    tests/'gpa_check.c',*[rt/name for name in ('vk_gpa.c','resource_core_registry.c','resource_host_write.c',
    'resource_core_vma.c','resource_core_budget.c')],'-o',exe],check=True)
subprocess.run([exe],check=True)
