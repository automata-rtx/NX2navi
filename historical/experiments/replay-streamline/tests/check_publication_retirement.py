"""Differential checks for native/material publication retirement decisions."""

import ctypes
import os
from pathlib import Path
import runpy
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "address-index/tests"))
from check_selection import definition, generated


def main():
    lane = HERE.parent
    tools = runpy.run_path(str(lane / "build_candidate.py"))["TOOLS"]["TOOLS"]
    clang = Path(tools["data_inputs"]()["flags"]["compile"]["vk_exec_draw.c"][0])
    base = MATCH / "writer-growth/source/runtime"
    sources = lane / "source/runtime"
    old = (base / "vk_texture_uses.h").read_text()
    uses = (sources / "vk_texture_uses.h").read_text()
    native = (sources / "vk_native_custody_memory.inc").read_text()
    material = (sources / "vk_texture_material.h").read_text()
    for name in ("texture_publication_update_selected", "vk_texture_publication_add_and_use"):
        assert "publication->negative_native_retirement = 0;" in definition(uses, name)
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    query = "vk_texture_publication_has_retired"
    generated(out / "retirement_impl.h", "\n".join((
        *(definition(native, name) for name in ("vk_native_image_retirement_serial", "native_retirement_note",
          "vk_native_image_table_disuse", "native_image_detach", "vk_native_image_hold_retired")),
        definition(material, "texture_material_pending_insert"),
        "static int inspect_hold(const VkNativeImageHold *hold);",
        definition(old, query).replace(query, "original_has_retired", 1).replace("vk_native_image_hold_retired(", "inspect_hold("),
        definition(uses, "texture_publication_retirement_note"),
        definition(uses, query).replace("vk_native_image_hold_retired(", "inspect_hold("),
    )))
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"], "TEMP": str(out), "TMP": str(out)}
    exe = out / "publication_retirement.exe"
    subprocess.run([str(clang), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=undefined",
                    "-fsanitize-trap=all", "-I", str(out), str(HERE / "publication_retirement.c"),
                    "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
