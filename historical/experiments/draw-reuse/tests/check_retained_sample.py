"""Exercise the production retained CPU sample path with controlled memory and the real registry."""

import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
MATCH = HERE.parents[1]
SOURCE = HERE.parent / "source/runtime"
sys.path[:0] = [str(PROJECT / "tests"), str(PROJECT / "tools")]
from bind_recipe_check import function
from check_content import GENERATED_MARKER


def main():
    manifest = PROJECT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    clang = Path(json.loads(manifest.read_bytes())["compile"]["vk_exec_draw.c"][0])
    env = dict(os.environ)
    env["PATH"] = str(clang.parent) + os.pathsep + env["PATH"]
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    source = (SOURCE / "vk_cpu_sample_source.inc").read_text(encoding="utf-8")
    parts = source[source.index("static struct {\n    uint64_t candidates"):source.index("void vk_texture_source_read_counts_locked")]
    body = function(source[source.index("static int cpu_sample_read_retained("):], "cpu_sample_read_retained")
    release = source[source.index("struct VkCpuSampleRetryHold {"):source.index("static int cpu_sample_replace_raw(")]
    retry = source[source.index("static int cpu_sample_read_matches("):]
    (out / "retained-sample-functions.h").write_text(
        f"// {GENERATED_MARKER}\n{parts}\n{body}\n{release}\n{retry}\n", encoding="utf-8")
    exe = out / "retained-sample.exe"
    includes = [out, SOURCE, MATCH / "texture-reuse/source/runtime", MATCH / "writer-growth/source/runtime",
                MATCH / "replay-suite/source/runtime"]
    subprocess.run([str(clang), "-std=gnu17", "-O2", *(f"-I{path}" for path in includes),
                    str(HERE / "retained-sample.c"), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
