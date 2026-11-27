import os
from pathlib import Path
import runpy, sys
root=Path.cwd()
orig=Path.read_text
types={'vk_texture.c','texture_resource.h'}
overlay=root/'build/private-required-image-failure-report/edited/runtime'
def read(path,*a,**kw):
    return orig(overlay/path.name if path.parent==root/"runtime" and path.name in types else path,*a,**kw)
Path.read_text=read
sys.path.insert(0,str(root/'tests'))
runpy.run_path(str(root/'tests'/sys.argv[1]),run_name='__main__')

