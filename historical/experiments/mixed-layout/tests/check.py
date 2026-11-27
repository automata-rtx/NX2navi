"""Compare the two production live walkers with deterministic ordered resource providers."""
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys


def function(source, name):
    m = re.search(r"^static [^\n]*\b" + name + r"\(", source, re.M)
    if not m:
        raise ValueError(f"Missing production function {name}")
    body = source.index("{", m.end())
    end, depth = body + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[m.start():end]


def main():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    here = Path(__file__).resolve().parent
    lane = here.parent
    match = lane.parent
    work = here / "compiled"
    work.mkdir(exist_ok=True)
    parent = json.loads((match / "resource-lookup/objects/overlay.json").read_bytes())
    rows = {Path(row["name"]).name: row for row in parent["roots"]
            if Path(row["name"]).parent.name == "runtime"}
    runtime = Path(rows["vk_exec_draw.c"]["name"]).parent
    for name in ("vk_bind_recipe.c", "vk_bind_recipe.h", "vk_exec_draw.c"):
        rows[name]["external-contents"] = (lane / "source/runtime" / name).as_posix()
    vfs = work / "overlay.json"
    vfs.write_text(json.dumps(parent))
    draw = Path(rows["vk_exec_draw.c"]["external-contents"]).read_text()
    prepared = Path(rows["vk_bind_prepared.h"]["external-contents"]).read_text()
    cpu_sample = Path(rows["vk_cpu_sample_draw.inc"]["external-contents"]).read_text()
    source = [
        function(prepared, "prepared_handle"),
        function(cpu_sample, "cpu_sample_binding"),
        *(function(draw, name) for name in ("live_binding_kind", "live_write_shape",
           "mixed_layout_write_shapes", "resolve_live_bindings")),
    ]
    sys.path.insert(0, str(match.parents[1] / "tools"))
    from check_content import GENERATED_MARKER
    marker = GENERATED_MARKER.decode() if isinstance(GENERATED_MARKER, bytes) else GENERATED_MARKER
    (work / "live_bindings_under_test.h").write_text(f"// {marker}\n" + "\n\n".join(source))
    clang = Path(sys.argv[1]).resolve()
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"], TEMP=str(work), TMP=str(work))
    exe = work / "mixed_layout_check.exe"
    args = [str(clang), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
            "-I", str(runtime), "-I", str(work), "-I", str(clang.parent.parent / "include/vma"),
            "-ivfsoverlay", str(vfs), str(here / "mixed_layout_check.c"),
            str(runtime / "vk_bind_recipe.c"), "-o", str(exe)]
    subprocess.run(args, env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
