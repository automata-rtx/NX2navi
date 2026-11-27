"""Create the next combined-checkpoint wrappers without capturing live sources."""
from pathlib import Path
import shutil
root=Path.cwd().resolve()
prior=root/"build/next-joint-foundation-native"
latest_modes=root/"build/diagnostic-next7-current-alias-preclobber"
out=root/"build/next-joint-bound-uniform-native"
out.mkdir(exist_ok=True)
for n in ("archive_verified_checkpoint.py","capture_live.py","check_generated_inputs.py","fg_companion.py",
          "resource-path-game-stage.json","run_correctness.py","verify_and_build.py","verify_mesh_transforms.py"):
    shutil.copy2(prior/n,out/n)
shutil.copy2(latest_modes/"run_probe.py",out/"run_probe.py")
source=(out/"run_probe.py").read_text()
assert "choices=range(1, 11)" in source and "--meshfb-task-pointer" in source
print(out)

