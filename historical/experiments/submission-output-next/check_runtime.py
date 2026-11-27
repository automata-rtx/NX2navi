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
SOURCES = (HERE / "source/runtime", MATCH / "submission-fixture-next/source/runtime")


def check():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    build = runpy.run_path(str(PARENT / "build_candidate.py"))
    pinned = build["pinned"]
    fixture = MATCH / "submission-fixture"
    manifest = json.loads((fixture / "build.json").read_bytes())
    vfs = fixture / "objects/overlay.json"
    pinned(vfs, manifest["overlay_sha256"])
    pinned(fixture / "ocarina-submission-fixture.exe", manifest["sha256"])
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
        for name in ("vk_exec.c", "vk_exec_draw.c", "vk_texture.c"):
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
        mark_begin = production.index("void submission_mark_issue(")
        mark_end = production.index("static unsigned sub_output_writer_bucket(", mark_begin)
        mark_header = (SOURCES[0] / "submission_mark_output.h").read_text().split(
            "enum { SUB_MARK_SET", 1)[0].replace("#pragma once", "")
        source.write_text(
            "#include <assert.h>\n#include <stdint.h>\n"
            "typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;\n"
            "typedef struct { unsigned window; uint64_t guest_submit; } Token;\n"
            "typedef struct { Token token; int ended; uint64_t fence; unsigned mark_issues[3]; } SubOutputScene;\n"
            "enum { SO_SCENES=3, SO_MARK_ROWS=128, SUB_MARK_SET=1, SUB_MARK_ROOT };\n"
            "static SubOutputScene sub_output_scene_data[3] = { {.token={0,4},.fence=20}, {.token={1,5},.fence=40} };\n"
            "static int sub_output_lock;\n"
            "static unsigned sub_output_mark_rows, sub_output_mark_quota[2][3];\n"
            "static unsigned sub_output_find_scene(uint64_t f) { return f == 20 ? 0 : f == 40 ? 1 : SO_SCENES; }\n"
            "static int submission_fixture_enabled(void) { return 1; }\n"
            "static int rc_registry_position_valid(RcRegistryPosition at) { return at.scene != 0; }\n"
            "static void plat_mutex_lock(int *p) { assert(!(*p)++); }\n"
            "static void plat_mutex_unlock(int *p) { assert((*p)-- == 1); }\n"
            "static uint64_t kern_now_ns(void) { return 17; }\n"
            + mark_header + production[mark_begin:mark_end]
            + """
int main(void) {
    SubmissionMarkScope scope = {0};
    submission_mark_issue(&scope, (RcRegistryPosition){19, 8}, 19, SUB_MARK_ROOT, 1);
    submission_mark_issue(&scope, (RcRegistryPosition){20, 8}, 20, SUB_MARK_ROOT, 1);
    submission_mark_issue(&scope, (RcRegistryPosition){40, 4}, 40, SUB_MARK_ROOT, 1);
    SubmissionMarkHarvest a = submission_mark_harvest_begin(&scope, SUB_MARK_ROOT, 5, 1);
    assert(a.scope.issued == 3 && a.scope.selected == 2 && a.scope.windows == 3);
    assert(a.scope.by_window[0] == 1 && a.scope.by_window[1] == 1 && !scope.issued && a.scope.op == 8);
    submission_mark_issue(&scope, (RcRegistryPosition){40, 6}, 40, SUB_MARK_ROOT, 1);
    SubmissionMarkHarvest b = submission_mark_harvest_begin(&scope, SUB_MARK_ROOT, 5, 1);
    assert(b.scope.issued == 1 && b.scope.selected == 1 && b.scope.eligible && b.scope.op == 6);
    submission_mark_issue(&scope, (RcRegistryPosition){40, 7}, 40, SUB_MARK_SET, 0);
    SubmissionMarkHarvest c = submission_mark_harvest_begin(&scope, SUB_MARK_SET, 6, 1);
    assert(c.scope.selected == 1 && !c.scope.eligible);
    assert(sub_output_scene_data[1].mark_issues[SUB_MARK_ROOT] == 2);
    return 0;
}
""", encoding="utf-8")
        subprocess.run([clang, "-std=c17", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", source, "-o", fixture], env=env, check=True)
        subprocess.run([fixture], env=env, check=True)
    print("WIP32 replay/draw/texture syntax and extracted output/mark lifecycle fixtures passed")


if __name__ == "__main__":
    check()
