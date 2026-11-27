"""Validate the WIP27 caller overlay and the actual native proof classifier."""
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
PARENT = MATCH / "resource-lookup"
SOURCES = (HERE / "source/runtime", MATCH / "submission-fixture/source/runtime")


def check():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    build = runpy.run_path(str(PARENT / "build_candidate.py"))
    pinned = build["pinned"]
    manifest = json.loads((PARENT / "build.json").read_bytes())
    vfs = PARENT / "objects/overlay.json"
    pinned(vfs, manifest["overlay_sha256"])
    pinned(PARENT / "ocarina-resource-lookup.exe", manifest["sha256"])
    lineage = build
    for _ in range(3):
        lineage = lineage["PREV"]
    _, manifests, original, _, _, _, _, _ = lineage["inputs"]()
    overlay = json.loads(vfs.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    for directory in SOURCES:
        for path in directory.iterdir():
            virtual = (original / "runtime" / path.name).as_posix()
            rows[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        env.update(TEMP=tmp, TMP=tmp)
        over = Path(tmp) / "overlay.json"
        over.write_text(json.dumps(dict(overlay, roots=list(rows.values()))), encoding="utf-8")
        for name in ("vk_exec.c", "vk_exec_draw.c"):
            args = list(commands.get(name, commands["vk_exec.c"]))
            args[args.index("-ivfsoverlay") + 1] = str(over)
            args[-1] = str(original / "runtime" / name)
            for flag in ("-o", "-MF", "-MT"):
                if flag in args:
                    i = args.index(flag)
                    del args[i:i + 2]
            args = [arg for arg in args if arg not in ("-MMD", "-MD", "-MP", "-c")]
            subprocess.run([*args, "-fsyntax-only"], env=env, check=True)
        production = (SOURCES[0] / "submission_output.inc").read_text()
        at = production.index("static unsigned sub_output_proof(")
        end = production.index("\n}", at) + 2
        source = Path(tmp) / "classifier.c"
        source.write_text(
            "#include <assert.h>\n#include <stdint.h>\n"
            "enum { SO_PHYSICAL = 1, SO_PLANE, SO_LAST_EFFECT };\n"
            "typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;\n"
            "typedef struct { unsigned physical_version, fate; RcRegistryPosition physical_output, "
            "plane_output, last_effect; } VkTransferPlaneFact;\n"
            + production[at:end] + "\n"
            "int main(void) {\n"
            " VkTransferPlaneFact f = {1, 3, {11, 9}, {10, 7}, {9, 2}}; RcRegistryPosition w;\n"
            " assert(sub_output_proof(&f, &w) == SO_PHYSICAL && w.scene == 11 && w.ordinal == 9);\n"
            " f.fate = 5; assert(sub_output_proof(&f, &w) == SO_LAST_EFFECT && w.scene == 9);\n"
            " f.physical_version = 0; f.fate = 4; "
            "assert(sub_output_proof(&f, &w) == SO_PLANE && w.scene == 10);\n"
            " f.plane_output.scene = f.last_effect.scene = 0; "
            "assert(sub_output_proof(&f, &w) == SO_LAST_EFFECT && !w.scene);\n"
            " return 0; }\n", encoding="utf-8")
        fixture = Path(tmp) / "classifier.exe"
        subprocess.run([clang, "-std=c17", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", source, "-o", fixture], env=env, check=True)
        subprocess.run([fixture], env=env, check=True)
    print("WIP27 replay/draw syntax and extracted output proof classifier passed")


if __name__ == "__main__":
    check()
