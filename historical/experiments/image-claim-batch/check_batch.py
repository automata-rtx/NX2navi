"""Exercise the candidate in the actual WIP27 registry and claim functions."""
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
SOURCE = HERE / "source/runtime"
REGISTRY = MATCH / "registry-overlap/source/runtime/resource_core_registry.c"
WRITER = MATCH / "writer-growth/source/runtime"


def function(text, name):
    m = re.search(rf"(?m)^\w[^\n]*\b{re.escape(name)}\([^;{{]*{{", text)
    if not m:
        raise ValueError(name)
    depth = 1
    for i in range(m.end(), len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if not depth:
                return text[m.start():i+1]
    raise ValueError(name)


if __name__ == "__main__":
    manifest = json.loads((ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/"
                           "input-manifest.json").read_bytes())
    clang = next(Path(path) for path in manifest["toolchain"] if Path(path).name == "clang.exe")
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as location:
        work = Path(location)
        candidate = (SOURCE / REGISTRY.name).read_text()
        for name in ("lock_registry", "unlock_registry"):
            prefix = f"static void {name}(RcRegistry *r) {{"
            assert candidate.count(prefix) == 1
            candidate = candidate.replace(prefix, prefix + f"\n    fixture_{name}();")
        loop = "for (uint32_t i = 0; i < count; ++i) image_producer_add_locked(r, tickets[i], position);"
        assert candidate.count(loop) == 1
        candidate = candidate.replace(loop, "for (uint32_t i = 0; i < count; ++i) {\n"
            "        image_producer_add_locked(r, tickets[i], position);\n"
            "        if (i == 0) fixture_after_first_producer();\n    }")
        old = function(REGISTRY.read_text(), "rc_registry_image_producer_add")
        wip26 = MATCH / "replay-streamline/source/runtime/resource_core_registry.c"
        assert old == function(wip26.read_text(), "rc_registry_image_producer_add")
        (work / "registry_fixture.inc").write_text(candidate + "\n" +
            old.replace("rc_registry_image_producer_add(", "baseline_producer_add(", 1))
        effects = (SOURCE / "resource_command_effects.c").read_text()
        originals = ("shared_image_find", "shared_image_bucket", "shared_image_take_mapped", "interval_valid",
                     "contains", "add_intervals", "resource_effects_add_intervals")
        legacy = "\n".join(function(effects, name) for name in originals).replace(
            "rc_registry_image_producer_add(", "baseline_producer_add(")
        grouped = function(effects, "resource_effects_add_existing_images").replace("calloc(", "fixture_calloc(")
        (work / "effect_fixture.inc").write_text((legacy + "\n" + grouped).replace(
            "rc_registry_runtime()", "fixture_registry"))
        exe = work / "image_claim_batch.exe"
        subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=undefined", "-I", str(work),
                        "-I", str(SOURCE), "-I", str(WRITER), "-I", str(ROOT / ".worktrees/resource-path/runtime"),
                        str(HERE / "batch_cases.c"), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)
