"""Differentially check the two memory observers and the retained path with its real registry."""

import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
ROOT = MATCH.parents[1]
CANDIDATE = HERE.parent / "source/runtime"
OLD = MATCH / "draw-reuse"
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "tools")]
from bind_recipe_check import function
from check_content import GENERATED_MARKER


def write(path, body):
    path.write_text(f"// {GENERATED_MARKER}\n{body}", encoding="utf-8")


def extract(source, name):
    match = re.search(rf"^(?:[A-Za-z_]\w*[ \t]+)+\**{name}\([^;{{]*\)\s*{{", source, re.M)
    assert match, name
    return function(source[match.start():], name)


def main():
    output = HERE / "compiled"
    output.mkdir(exist_ok=True)
    manifest = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    clang = Path(json.loads(manifest.read_bytes())["compile"]["vk_exec_draw.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    if os.name == "nt":
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    source = (CANDIDATE / "vk_memory.c").read_text(encoding="utf-8")
    write(output / "cpu-snapshot-memory.h", "\n".join(extract(source, name) for name in
        ("vk_mem_observe_subresources", "vk_mem_reuse_clean_texture_snapshot")))
    sources = [HERE / "cpu-snapshot-memory.c"]

    source = (CANDIDATE / "vk_cpu_sample_source.inc").read_text(encoding="utf-8")
    symbols = ["cpu_sample_clean_snapshot", "cpu_sample_read_retained"]
    stats = source[source.index("static struct {\n    uint64_t candidates"):source.index("void vk_texture_source_read_counts_locked")]
    enum = source[source.index("enum { CPU_SNAPSHOT_REFUSED"):source.index("static int cpu_sample_clean_snapshot")]
    release = source[source.index("struct VkCpuSampleRetryHold {"):source.index("static int cpu_sample_replace_raw(")]
    retry = source[source.index("static int cpu_sample_read_matches("):]
    write(output / "retained-sample-functions.h", stats + enum + "\n".join(
        extract(source, name) for name in symbols) + "\n" + release + "\n" + retry)
    baseline_fixture = (OLD / "tests/retained-sample.c").read_text(encoding="utf-8")
    retained = baseline_fixture.replace("cpu_sample_read_retained(", "read_after_effects(")
    texture = (CANDIDATE / "vk_texture.c").read_text(encoding="utf-8")
    snapshot = re.search(r"    struct \{\n        TextureSourceStamp prior, clean;.*?\} cpu_sample_snapshot;", texture, re.S)
    assert snapshot
    retained = retained.replace("    TextureSourceStamp source_stamp, source_authority_stamp;",
                                f"    TextureSourceStamp source_stamp, source_authority_stamp;\n{snapshot[0]}")
    retained = retained.replace('#include "retained-sample-functions.h"',
        '#include "cpu-snapshot-retained.inc"')
    retained = retained.replace("observations == 999", "observations == 1 && snapshot_hits == 998")
    write(output / "cpu-snapshot-retained.c", retained)
    sources.append(output / "cpu-snapshot-retained.c")

    includes = [HERE, output, CANDIDATE, OLD / "source/runtime", MATCH / "texture-reuse/source/runtime",
                MATCH / "writer-growth/source/runtime", MATCH / "replay-suite/source/runtime"]
    for fixture in sources:
        exe = output / (fixture.stem + ".exe")
        subprocess.run([str(clang), "-std=gnu17", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
                        *(f"-I{path}" for path in includes), str(fixture), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
