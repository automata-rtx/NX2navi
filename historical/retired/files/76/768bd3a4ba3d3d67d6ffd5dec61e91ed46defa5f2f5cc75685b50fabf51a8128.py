import os, sys
from pathlib import Path
root=Path.cwd()
stage=root/'build/private-compute-descriptors/edit'
runtime=stage/'runtime'
if len(sys.argv)!=2: raise SystemExit("choose fixture")
name=sys.argv[1]
path=stage/'tests'/name
live=root/'tests'/name
sys.argv=[str(live)]
if name=='descriptor_grant_check.py':
    sys.argv.append(str(runtime/'vk_exec_draw.c'))
else:
    os.environ['NX2NAVI_TEST_RUNTIME']=str(runtime)
    (runtime/'vk.h').write_bytes((root/'runtime/vk.h').read_bytes())
source=path.read_text().replace('SOURCES = ROOT / "runtime"', 'SOURCES = Path(os.environ["NX2NAVI_TEST_RUNTIME"])')
exec(compile(source, str(live), 'exec'),{'__name__':'__main__','__file__':str(live)})

