import concurrent.futures
import os
from pathlib import Path
import subprocess
import sys
repo = Path.cwd()
private=repo/"build/private-historical-texture-owner"
fixture=Path((private/"fixture-root.txt").read_text())
tests=("texture_registration_history_check.py", "flat3d_lifetime_check.py", "direct_compute_samples_check.py",
       "ordered_graphics_feedback_check.py", "ordered_sample_restore_check.py", "projected_texture_sample_check.py",
       "texture_resource_check.py", "published_sample_schedule_check.py", "bind_recipe_check.py",
       "pool_publication_lifetime_check.py")
env=dict(os.environ,CC=r"C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe",
         PYTHONPATH=str(repo/"tools"))
def test(name):
    logfile=private/(Path(name).stem+".log")
    output=subprocess.run([sys.executable,"-B",str(fixture/"tests"/name)],cwd=fixture,env=env,text=True,
                          encoding="utf-8",errors="replace",stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    logfile.write_text(output.stdout,encoding="utf-8")
    return name,output.returncode,output.stdout
with concurrent.futures.ThreadPoolExecutor(3) as executor:
    checks=list(executor.map(test,tests))
for name,status,output in checks:
    print(name,status,flush=True)
    if status:
        print("\n".join(output.splitlines()[:20]),flush=True)
    else:
        print("\n".join(output.splitlines()[-2:]),flush=True)
raise SystemExit(any(status for _,status,_ in checks))
