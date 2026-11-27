from pathlib import Path
import difflib, hashlib, json
stage=Path("build/private-graphics-device-pointer")
pair=Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/pool-modern-joint/pair")
dest=stage/"live"
dest.mkdir(exist_ok=True)
for filename in ("vk_exec_draw.c","vk_exec.c"):
    assert Path("runtime",filename).read_bytes()==(pair/filename).read_bytes(), filename
fixture=(stage/"fixture.c").read_text()
fragment_path=(stage/"mfb-prephase/vk_exec_draw.c")
draw=fragment_path.read_text()
a=draw.index("typedef enum {\n    DEVICE_POINTER_COMPUTE")
j=draw.index("static VkExecGraphicsResult device_shader_pointers_prepare(",a)
b=draw.rindex("static VkExecGraphicsResult device_shader_pointers_prepare(")
c=draw.index("static VkExecGraphicsResult dispatch_device_pointers_prepare(",b)
u=draw.index("static VkExecGraphicsResult mfb_device_pointers_prepare(")
v=draw.index("static VkExecGraphicsResult mfb_dependencies_ready(",u)
fixture=fixture.replace(draw[a:j]+draw[b:c],"__DEVICE_POINTER_SELECT__").replace(draw[u:v],"__MFB_POINTER_PHASE__")
assert fixture.count("__DEVICE_POINTER_SELECT__")==fixture.count("__MFB_POINTER_PHASE__")==1
mixed=(stage/"mixed-check.c").read_text()
mixed=mixed.replace('#include "../private-pool-index-input/batch-copy.h"',"__NATIVE_COPY_API__")
mixed=mixed.replace('#include "copy-with-scalars.c"', "__NATIVE_COPY_IMPL__")
python='''"""Check real graphics pointer selection, transformed phase limits and shared native copy ownership."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
draw = (root / "runtime/vk_exec_draw.c").read_text()
replay = (root / "runtime/vk_exec.c").read_text()
header = (root / "runtime/vk_exec.h").read_text()

def between(source, begin, end, final=False):
    at = source.rindex(begin) if final else source.index(begin)
    return source[at:source.index(end, at)]

mode = between(draw, "typedef enum {\\n    DEVICE_POINTER_COMPUTE", "static VkExecGraphicsResult device_shader_pointers_prepare(")
selection = between(draw, "static VkExecGraphicsResult device_shader_pointers_prepare(",
                    "static VkExecGraphicsResult dispatch_device_pointers_prepare(", final=True)
phase = between(draw, "static VkExecGraphicsResult mfb_device_pointers_prepare(",
                "static VkExecGraphicsResult mfb_dependencies_ready(")
copy_api = between(header, "typedef void (*VkExecNativeInputCopyRecord)", "// A copied queue/chunk state becomes")
copy_impl = between(replay, "VkSyncProgressResult vk_exec_copy_native_inputs(", "VkMemMirrorInputPolicy vk_exec_mirror_input_policy(")
copy_impl = copy_impl.replace("device_pointer_current(", "pool_native_read_current(")

'''+f'SELECTION_FIXTURE = r\'\'\'{fixture}\'\'\'\n\nMIXED_FIXTURE = r\'\'\'{mixed}\'\'\'\n'+'''
def main():
    cc = Path(os.environ["CC"])
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="graphics-pointers-") as tmp:
        tests = {
            "selection": SELECTION_FIXTURE.replace("__DEVICE_POINTER_SELECT__", mode + selection)
                .replace("__MFB_POINTER_PHASE__", phase),
            "mixed": MIXED_FIXTURE.replace("__NATIVE_COPY_API__", copy_api)
                .replace("__NATIVE_COPY_IMPL__", copy_impl),
        }
        for name, text in tests.items():
            path = Path(tmp) / (name + ".c")
            path.write_text(text)
            exe = path.with_suffix(".exe")
            subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            "-fsanitize-trap=all", str(path), "-o", str(exe)], env=env, check=True)
            subprocess.run([str(exe)], env=env, check=True)
if __name__ == "__main__":
    main()
'''
linked={
    "runtime/vk_exec.c":(stage/"paired-batch/vk_exec.c").read_text(),
    "runtime/vk_exec_draw.c":draw,
    "runtime/vk_exec_probe.c":(stage/"vk_exec_probe.c").read_text(),
    "runtime/shaders/device_pointer_draw.frag":(stage/"device_pointer_draw.frag").read_text(),
    "tests/graphics_device_pointer_check.py":python,
}
diff=[]
info={}
for name,text in linked.items():
    old=Path(name)
    present=old.exists()
    before=old.read_text() if present else ""
    file=dest/name
    file.parent.mkdir(exist_ok=True,parents=True)
    file.write_text(text,newline="\n")
    info[name]={"input":hashlib.sha256(old.read_bytes()).hexdigest() if present else None,
                "output":hashlib.sha256(file.read_bytes()).hexdigest()}
    diff.extend(difflib.unified_diff(before.splitlines(keepends=True),text.splitlines(keepends=True),
                                   "a/"+name if present else "/dev/null","b/"+name))
patch=''.join(diff).encode()
(dest/"reviewed.patch").write_bytes(patch)
(dest/"hashes.json").write_text(json.dumps({"patch":hashlib.sha256(patch).hexdigest(),"sources":info},indent=2)+"\n")
