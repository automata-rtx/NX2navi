from pathlib import Path
import os,sys
root=Path.cwd(); a=root/'build/private-bindless-bootstrap/edit'; name='bindless_bootstrap_check.py'
path=a/'tests'/name; live=root/'tests'/name
sys.argv=[str(live),str(a/'runtime/vk_exec_draw.c')]
exec(compile(path.read_bytes(), str(live), 'exec'),{'__name__':'__main__','__file__':str(live)})
