from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
from subprocess import run
import tempfile
from types import SimpleNamespace

root = Path.cwd()
private = root / "build/private-present-writer-version"
tool = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
env = dict(os.environ, PATH=str(tool / "bin") + os.pathsep + os.getenv("PATH", ""))
overlay = ("-ivfsoverlay", str(private / "overlay.json"))

def binding():
    test = root / "tests/binding_manifest_check.py"
    body = (private / "edited/tests/binding_manifest_check.py").read_text()
    scope = {"__file__": str(test), "__name__": "staged_binding_manifest"}
    exec(compile(body, str(test), "exec"), scope)
    old_read = Path.read_text
    def read_text(self, *args, **kwargs):
        if self.absolute() == root / "runtime/vk_texture.c":
            return old_read(private / "edited/runtime/vk_texture.c", *args, **kwargs)
        return old_read(self, *args, **kwargs)
    Path.read_text = read_text
    try:
        scope["subprocess"] = SimpleNamespace(run=lambda cmd, **kwargs: run([cmd[0], *overlay, *cmd[1:]], **kwargs))
        scope["main"]()
    finally:
        Path.read_text = old_read
    return "binding_manifest_check.py passed"

def scene():
    with tempfile.TemporaryDirectory(prefix="scene-", dir=private) as tmp:
        exe = Path(tmp) / "scene.exe"
        flags = ("-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=all")
        run([str(tool/"bin/clang.exe"), *overlay, *flags, str(root/"tests/resource_core_scene_check.c"), "-o", str(exe)],
            env=env, check=True)
        run([str(exe)], env=env, check=True)
    return "resource_core_scene_check.c passed"

with ThreadPoolExecutor(2) as ex:
    for result in ex.map(lambda fn:fn(), (scene, binding)):
        print(result)
