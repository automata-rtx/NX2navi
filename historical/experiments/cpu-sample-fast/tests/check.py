"""Compare the real retained publication and raw-import selectors with the WIP28 sources."""
import ctypes
import json
import os
from pathlib import Path
import statistics
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
LANE = HERE.parent
MATCH = LANE.parent
ROOT = MATCH.parents[1]
SOURCE = LANE / "source/runtime"
OLD_BIND = MATCH / "ordered-draw/source/runtime/vk_cpu_sample_source.inc"
OLD_MEMORY = MATCH / "attachment-span/source/runtime/vk_memory.c"


def source(path):
    return path.read_text(encoding="utf-8")


def part(text, begin, end):
    at = text.index(begin)
    return text[at:text.index(end, at)]


def retained_fixture():
    old = part(source(OLD_BIND), "static int cpu_sample_prepare_slot_locked(", "\nint vk_cpu_sample_prepare_selected_locked(")
    candidate = part(source(SOURCE / OLD_BIND.name), "static int cpu_sample_defer(", "\nint vk_cpu_sample_prepare_selected_locked(")
    slow = part(old, "    RcRegistryReadObservation prepared;", "material_ready:")
    actual = part(candidate, "    RcRegistryReadObservation prepared;", "    if (cpu_sample_publish(slot,")
    assert actual == slow.replace("    material = entry->material;", "    TextureMaterial *material = entry->material;", 1).replace(
        "read, &observation, &authority, &stripes,", "read, &observation, &authority, stripes,")
    # Use the same injected acquisition transition on both sides. The real entrance, retained path and publication
    # remain intact. Compare the surrounding acquisition operation sequence separately above.
    old = old.replace(slow, """    if (!setup_acquire(&entry, &frozen, read)) goto deferred;
    material = entry->material;
""").replace("    RcSourceRange range = {1, read->address, read->size};\n", "")
    old = old.replace("static int cpu_sample_prepare_slot_locked", "static __attribute__((noinline)) int old_prepare")
    new = candidate.replace(actual, """    (void)position;
    (void)range;
    (void)registry;
    (void)stripes;
    if (vk_exec_turn_due()) goto deferred;
    if (!setup_acquire(&entry, &frozen, read)) goto deferred;
    TextureMaterial *material = entry->material;
""").replace("    RcRegistryResult registry_result;\n    CpuSampleReason reason;", "    RcRegistryResult registry_result = RC_REGISTRY_INVALID;")
    cold_fallback = """compatibility:
    cpu_sample_reason(read, reason, registry_result);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_FALLBACK;
"""
    assert new.count(cold_fallback) == 1
    new = new.replace(cold_fallback, "", 1)
    new = new.replace("\nunavailable:\n", "\n", 1)
    return source(HERE / "retained_support.c") + "\n" + old + new + source(HERE / "retained_cases.c")


def pool_fixture():
    start, end = "static const PoolRec *cpu_import_pool_locked(", '\n#include "vk_regular_device_readback.inc"'
    old = part(source(OLD_MEMORY), start, end).replace("cpu_import_pool_locked(", "old_cpu_import_pool_locked(")
    new = part(source(SOURCE / OLD_MEMORY.name), start, end)
    return source(HERE / "pool_support.c") + "\n" + old + new + source(HERE / "pool_cases.c")


def issue_fixture():
    start, end = "static int cpu_sample_read_matches", "\nint vk_cpu_sample_retry_pin_locked("
    old = part(source(OLD_BIND), start, end).replace("cpu_sample_read_matches(", "old_cpu_sample_read_matches(")
    new = part(source(SOURCE / OLD_BIND.name), start, end)
    return source(HERE / "issue_support.c") + "\n" + old + new + source(HERE / "issue_cases.c")


def run():
    path = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    manifest = json.loads(path.read_bytes())
    clang = next(Path(p) for p in manifest["toolchain"] if Path(p).name == "clang.exe")
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        env.update(TEMP=tmp, TMP=tmp)
        for name, generate in (("retained", retained_fixture), ("pool", pool_fixture), ("issue", issue_fixture)):
            c, exe = (Path(tmp) / (name + ext) for ext in (".c", ".exe"))
            c.write_text(generate(), encoding="utf-8")
            args = [clang, "-std=c17", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", MATCH / "writer-growth/source/runtime", c, "-o", exe]
            subprocess.run(args + ["-fsanitize=undefined", "-fsanitize-trap=undefined"], env=env, check=True)
            subprocess.run([exe], env=env, check=True, stdout=subprocess.DEVNULL)
            subprocess.run(args, env=env, check=True)
            lines = subprocess.check_output([exe], env=env, text=True).splitlines()
            timed = [tuple(map(float, row.split()[1:])) for row in lines if row.startswith(name + " ")]
            if timed:
                print(name, "old/new fixture median ms", *(statistics.median(c) for c in zip(*timed, strict=True)))
            else:
                print(name, "fixture passed")
            for row in lines:
                if not row.startswith(name + " "):
                    print(row)


if __name__ == "__main__":
    run()
