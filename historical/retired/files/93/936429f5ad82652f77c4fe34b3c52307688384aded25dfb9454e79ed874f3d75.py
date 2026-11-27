from pathlib import Path
import difflib
import hashlib
import json
import subprocess
import sys

work=Path(__file__).resolve().parent
root=work.parents[1]
for script in ('stage.py','stage-phase-draw.py','stage-phase-read.py','stage-phase-probe.py','stage-phase-check.py'):
    subprocess.run([sys.executable,str(work/script)],cwd=root,check=True)

files={
    'runtime/vk.h':'edit',
    'runtime/vk_texture.c':'edit',
    'runtime/vk_exec_draw.c':'phase-draw',
    'runtime/vk_exec.c':'phase-read',
    'runtime/vk_exec.h':'phase-read',
    'runtime/mesh_fb_probe.c':'phase-probe',
    'runtime/shaders/meshfb_task_pointer_probe_task.task':'phase-probe',
    'runtime/shaders/meshfb_task_pointer_probe_mesh.mesh':'phase-probe',
    'tests/device_pointer_readback_check.py':'phase-read',
    'tests/graphics_device_pointer_check.py':'phase-check',
}
hashes,patch={},[]
for path,where in files.items():
    current=root/path
    target=work/where/path
    old=current.read_bytes() if current.exists() else b''
    new=target.read_bytes()
    hashes[path]=[hashlib.sha256(old).hexdigest(),hashlib.sha256(new).hexdigest()]
    before=old.decode('utf-8').replace('\r\n','\n').splitlines(keepends=True)
    after=new.decode('utf-8').replace('\r\n','\n').splitlines(keepends=True)
    patch.extend(difflib.unified_diff(before,after,
        'a/'+path if current.exists() else '/dev/null','b/'+path))
out=work/'joint-phase.patch'
out.write_text(''.join(patch),encoding='utf-8',newline='\n')
hashes['patch']=hashlib.sha256(out.read_bytes()).hexdigest()
(work/'joint-phase-hashes.json').write_text(json.dumps(hashes,indent=2)+'\n',encoding='utf-8')
subprocess.run(['git','apply','--check','--',str(out)],cwd=root,check=True)
print(hashes['patch'])
