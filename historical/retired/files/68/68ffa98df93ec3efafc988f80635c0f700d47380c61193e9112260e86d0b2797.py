from pathlib import Path
import os,sys,subprocess
root=Path.cwd()
sys.path.insert(0,str(root/'tests'))
from bind_recipe_check import function
stage=root/'build/history-flat3d-provider'
source=(stage/'runtime/vk_exec.c').read_text()
texture=(stage/'runtime/vk_texture.c').read_text()
definition=source[source.index("static void cont_registration_defer("):]
pool=texture[texture.index("static void texture_pool_close_slot("):]
selected=[function(definition,name) for name in ("cont_registration_defer","cont_registration_resume")]
selected.extend(function(pool,name) for name in ("texture_pool_close_slot","texture_pool_needs_replay",
   "vk_texture_pool_release_ordered","vk_texture_pool_release"))
(stage/'registration_resume_under_test.h').write_text("\n".join(selected))
cc=Path(os.environ["CC"])
env=dict(os.environ,PATH=str(cc.parent)+os.pathsep+os.environ.get('PATH',''))
original=stage/'tests/texture_registration_history_check.c'
c=stage/'registration-history.c'
data=original.read_text()
for name in ("resource_core_registry.c","nvn_hmap.h","vk_texture_pool_names.h","vk_texture_registrations.h"):
    rt=stage/'runtime' if name=="vk_texture_registrations.h" else root/'runtime'
    data=data.replace(f'../runtime/{name}',(rt/name).as_posix())
c.write_text(data)
exe=c.with_suffix('.exe')
subprocess.run([str(cc),'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all',
 '-I',str(stage),str(c),'-o',str(exe)],check=True,env=env)
subprocess.run([str(exe)],check=True,env=env)
