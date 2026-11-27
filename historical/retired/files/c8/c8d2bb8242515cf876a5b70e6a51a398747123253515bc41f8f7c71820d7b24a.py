import os
from pathlib import Path
import sys
import tempfile
import subprocess

root = Path.cwd()
private = root / "build/private-present-writer-version"
overlaid = private / "edited"
code = overlaid / "tests/present_source_check.py"
scope = {"__file__": str(root / "tests/present_source_check.py"), "__name__": "staged_present_source"}
exec(compile(code.read_text(), str(code), "exec"), scope)
scope["read"] = lambda name: ((overlaid if (overlaid / "runtime" / name).is_file() else root) / "runtime" / name).read_text()
tool = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
env = dict(os.environ, PATH=str(tool / "bin") + os.pathsep + os.getenv("PATH", ""))
with tempfile.TemporaryDirectory(prefix="present-writer-", dir=private) as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test.exe"
    c.write_text(scope["fixture"]())
    args = [str(tool/"bin/clang.exe"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", 
        "-fsanitize=undefined", "-fsanitize-trap=undefined", "-ivfsoverlay", str(private/"overlay.json"),
        "-I"+str(root/"runtime"), "-I"+str(tool/"include/vma"), str(c), "-o", str(exe)]
    subprocess.run(args, env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
