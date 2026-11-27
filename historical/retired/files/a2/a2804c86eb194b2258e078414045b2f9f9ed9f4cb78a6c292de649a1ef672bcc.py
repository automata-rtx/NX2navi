from pathlib import Path
import sys
root=Path.cwd()
stage=root/'build/flat3d-resource-owner'
sys.path.insert(0,str(root/'tests'))
for name in sys.argv[1:]:
    file=stage/'tests'/name
    src=file.read_text()
    for header in ['vk_texture.c','vk_exec_draw.c','texture_resource.h','vk_exec.h']:
        src=src.replace(f'ROOT / "runtime/{header}"',f'(ROOT / "build/flat3d-resource-owner/runtime/{header}")')
        src=src.replace(f'ROOT/"runtime/{header}"',f'(ROOT/"build/flat3d-resource-owner/runtime/{header}")')
    print(name,flush=True)
    exec(compile(src,str(file),'exec'),{'__name__':'__main__','__file__':str(root/'tests'/name)})
