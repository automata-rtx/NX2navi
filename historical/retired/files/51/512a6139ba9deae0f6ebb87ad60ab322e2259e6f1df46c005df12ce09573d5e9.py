"""Build an isolated current-candidate attribution executable; never launch."""
from pathlib import Path
import importlib.util,sys,json,subprocess
HERE=Path(__file__).resolve().parent
PROJECT=HERE.parents[2]
SUPPORT=HERE.parent
OUT=HERE/(sys.argv[1] if len(sys.argv)>1 else 'attribution')
OUT.mkdir(parents=True,exist_ok=True)
FLAGS=['-DNX2NAVI_REPLAY_PHASES=1','-DNX2NAVI_REPLAY_WORK=1','-DNX2NAVI_REPLAY_WORK_DESCRIPTORS=1',
       '-DNX2NAVI_REPLAY_WORK_POOL=1']
if '--chain' in sys.argv:
    FLAGS.append('-DNX2NAVI_REPLAY_WORK_CHAIN=1')
sys.path[:0]=[str(PROJECT/'.worktrees/resource-path/tools'),str(SUPPORT),str(PROJECT/'tools')]
import make_game as kit
original=kit.runtime_cmd
def runtime_cmd(*args,**kwargs):
 command=original(*args,**kwargs)
 return lambda src,obj: command(src,obj)+FLAGS
kit.runtime_cmd=runtime_cmd
def load(name,path):
 spec=importlib.util.spec_from_file_location(name,path);module=importlib.util.module_from_spec(spec)
 sys.modules[name]=module;spec.loader.exec_module(module);return module
builder=load('build',SUPPORT/'next-build.py')
builder.ROOT=OUT;builder.PROJECT=PROJECT
builder.BASE='3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6'
sys.argv=['next-build.py','candidate','--jobs','4'];builder.main()
diagnostic=load('build_diagnostic',SUPPORT/'build_diagnostic.py')
sys.argv=['build_diagnostic.py','candidate'];diagnostic.main()
for path in (OUT/'candidate/manifest.json',OUT/'candidate/diagnostic/manifest.json'):
 m=json.loads(path.read_text());m['attribution_flags']=FLAGS;m['diagnostic_only']=True
 m['required_runtime_settings']={'REPLAY_TIME':'0','LOCK_TIME':'0','GPU_TIMELINE':'2280','REPLAY_ASYNC':'0','FRAMEGEN':'off','DLSS':'performance'}
 m['behavior_boundary']='Same prepared execution path; REPLAY_TIME must remain off. Bounded timeline and sampled stages only.'
 path.write_text(json.dumps(m,indent=2)+'\n')
print('Attribution build ready; no game launch.')
