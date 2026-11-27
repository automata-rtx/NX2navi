"""Check immutable descriptor history and continuation horizon selection without Vulkan."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from bind_recipe_check import function

cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
source = (ROOT / "runtime/vk_exec.c").read_text()
definition = source[source.index("static VkTextureRegistrationScope *cont_registration_resume("):]
work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="registration-history-", dir=work) as directory:
    out = Path(directory)
    (out / "registration_resume_under_test.h").write_text(function(definition, "cont_registration_resume"))
    exe = out / "check.exe"
    subprocess.run([str(cc), "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=all",
                    "-I", str(out), str(ROOT / "tests/texture_registration_history_check.c"), "-o", str(exe)],
                   env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
