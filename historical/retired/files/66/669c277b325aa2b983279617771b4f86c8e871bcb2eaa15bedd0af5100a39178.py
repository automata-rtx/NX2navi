"""Run one standard-user attribution capture using the reviewed isolated-save route."""
from pathlib import Path
import importlib.util, sys
HERE=Path(__file__).resolve().parent
spec=importlib.util.spec_from_file_location('workflow',HERE.parent/'next7-workflow.py')
workflow=importlib.util.module_from_spec(spec);spec.loader.exec_module(workflow)
workflow.OUT=HERE/(sys.argv[2] if len(sys.argv)>2 else 'attribution')
original_load=workflow.load
def load(name,file):
    module=original_load(name,file)
    if name=='run_scene':
        module.benchk.env_settings.update(REPLAY_TIME='0',LOCK_TIME='1' if locks else '0',GPU_TIMELINE='2280',REPLAY_ASYNC='0')
        if check_deps: module.benchk.env_settings['RESOURCE_DEPS']='check'
    return module
workflow.load=load
visual='--visual' in sys.argv
locks='--locks' in sys.argv
check_deps='--check-deps' in sys.argv
scene='field' if '--field' in sys.argv else 'kokiri'
sys.argv=['next7-workflow.py',scene,'--attempt',sys.argv[1] if len(sys.argv)>1 else '1']
if visual:sys.argv.append('--visual')
workflow.main()
