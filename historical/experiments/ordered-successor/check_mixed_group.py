"""Compare the WIP25 and WIP26 live UBO paths in the same checked fixture."""
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
ROOT = MATCH.parents[1]
PRIOR = MATCH / "mixed-live/source/runtime"
SOURCE = HERE / "source/runtime"


def function(path, name):
    text = path.read_text()
    start = re.search(rf"(?m)^[a-zA-Z_][^\n]*\b{re.escape(name)}\([^;{{]*\{{", text)
    if not start:
        raise ValueError(name)
    depth = 1
    for end in range(start.end(), len(text)):
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
            if not depth:
                return text[start.start() : end + 1]
    raise ValueError(name)


def build_fixture():
    fixture = (MATCH / "mixed-live/tests/mixed_live.c").read_text()
    fixture = fixture[:fixture.index("int main(void)")]
    scope = (SOURCE / "vk_mixed_uniform_snapshot.h").read_text()
    fixture = fixture.replace("typedef struct { uint64_t lo", scope + "\ntypedef struct { uint64_t lo", 1)
    fixture = fixture.replace("int on, nreg;", "int on, nreg, proofs; uint64_t proof_serial;", 1)
    fixture = fixture.replace("static uint64_t epoch,", "static int submit_owner;\nstatic uint64_t epoch,", 1)
    fixture = fixture.replace("return epoch; }\n/* SEARCH */", "return submit_owner ? UINT64_MAX : epoch; }\n/* SEARCH */", 1)
    fixture = fixture.replace("U.reg[0].dropped = epoch;", "U.reg[0].dropped = epoch, U.proof_serial += 2;")
    fixture = fixture.replace("U.reg[0].dropped = epoch + 1;", "U.reg[0].dropped = epoch + 1; U.proof_serial += 2;")
    fixture = fixture.replace("uint32_t hints[18] = {0};", 
        "uint32_t hints[18] = {0};\n    uint32_t old_hints[18] = {0};\n    VkMixedUniformGroup group = {0};", 1)
    fixture = fixture.replace("U.on = 1;\n    U.capture", "U.on = 1; U.proofs = 1; U.proof_serial = 0;\n    U.capture", 1)
    fixture = fixture.replace("ubo_info_with_hint(&ex, 0, slot, &hints[slot - 3])",
        "ubo_info_with_hint(&ex, 0, slot, &hints[slot - 3], &group, NULL)")
    fixture = fixture.replace("base_ubo_info(&ex, 0, slot)", "base_ubo_info(&ex, 0, slot, &old_hints[slot - 3])")
    for key, text in {
        "SEARCH": function(SOURCE / "vk_usnap.c", "first_above").replace("    int lo", "    ++searches;\n    int lo"),
        "BASE_LOOKUP": "\n".join((
            function(PRIOR / "vk_usnap.c", "hint_contains"),
            function(PRIOR / "vk_usnap.c", "usnap_find_lease").replace("usnap_find_lease(", "base_find_impl("),
            function(PRIOR / "vk_usnap.c", "vk_usnap_find_lease").replace("vk_usnap_find_lease(", "base_find(")
                .replace("return usnap_find_lease(", "return base_find_impl("),
            function(PRIOR / "vk_usnap.c", "vk_usnap_find_lease_hinted").replace("vk_usnap_find_lease_hinted(", "base_hint(")
                .replace("return usnap_find_lease(", "return base_find_impl("),
        )),
        "CANDIDATE_LOOKUP": "static _Thread_local uint32_t snapshot_region_hint;\n" + "\n".join(
            function(SOURCE / "vk_usnap.c", name) for name in
            ("usnap_find_lease", "vk_usnap_find_lease", "vk_usnap_find_lease_hinted", "vk_usnap_find_lease_grouped")),
        "BASE_SUBMIT": function(PRIOR / "vk_regular_buffer_draw.inc", "regular_submit_snapshot")
            .replace("regular_submit_snapshot(", "base_submit("),
        "CANDIDATE_SUBMIT": function(PRIOR / "vk_regular_buffer_draw.inc", "regular_submit_snapshot"),
        "BASE_UBO": function(MATCH / "ordered-draw/source/runtime/vk_exec_draw.c", "ubo_info_with_hint")
            .replace("ubo_info_with_hint(", "base_ubo_info(").replace("vk_usnap_find_lease_hinted(", "base_hint(")
            .replace("vk_usnap_find_lease(", "base_find(").replace("regular_submit_snapshot(", "base_submit("),
        "CANDIDATE_UBO": "typedef struct { uint64_t ns; unsigned outcome; } MixedLookupTiming;\n" +
            function(SOURCE / "vk_exec_draw.c", "ubo_info_with_hint"),
    }.items():
        fixture = fixture.replace(f"/* {key} */", text)
    return fixture + (HERE / "mixed_group_cases.inc").read_text()


if __name__ == "__main__":
    manifest = json.loads((ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/"
                           "input-manifest.json").read_bytes())
    clang = next(Path(path) for path in manifest["toolchain"] if Path(path).name == "clang.exe")
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    with tempfile.TemporaryDirectory(dir=HERE) as directory:
        source = Path(directory) / "mixed_group.c"
        exe = source.with_suffix(".exe")
        source.write_text(build_fixture())
        subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", str(source), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)
