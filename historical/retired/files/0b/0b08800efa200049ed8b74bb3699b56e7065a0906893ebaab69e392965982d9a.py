"""Build the NEXT6 resource lifecycle candidate without staging or launching it."""
from pathlib import Path
import importlib.util
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('next_build_six', HERE / 'next-build.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
module.ROOT = HERE / 'next6-workflow'
module.ROOT.mkdir(exist_ok=True)
module.PROJECT = HERE.parent.parent
module.BASE = '3404fc6'  # Resolve the reviewed base exactly before the builder's source gate.
import subprocess
module.BASE = subprocess.check_output(['git', '-C', str(module.PROJECT / '.worktrees/resource-path'),
                                      'rev-parse', module.BASE], text=True).strip()
sys.argv = [str(HERE / 'next-build.py'), 'candidate', '--jobs', '4']
module.main()
