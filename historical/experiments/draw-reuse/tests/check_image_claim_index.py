"""Exercise the production shared claim lookup and ordered registry without a Vulkan device."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
RUNTIME = HERE.parent / "source/runtime"
BASE = MATCH / "writer-growth/source/runtime"
ROOT = MATCH.parents[1]
MANIFEST = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
sys.path.insert(0, str(ROOT / "tools"))
from check_content import GENERATED_MARKER


def main():
    source = (RUNTIME / "resource_command_effects.c").read_text()
    first = source[source.index("typedef struct EffectBufferPreservation"):source.index("typedef struct EffectPartDisposition")]
    start = source.index("static RcRegistryResult shared_image_take_mapped")
    mapped = source[start:source.index("ResourceCommandEffects *resource_effects_create", start)]
    compiler = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"]}
    with tempfile.TemporaryDirectory(prefix="image-claims-", dir=HERE) as directory:
        directory = Path(directory)
        source_file = directory / "check.c"
        source_file.write_text(f"// {GENERATED_MARKER}\n" + STUBS + first + mapped + (HERE / "image-claim-index.c").read_text())
        executable = directory / "check.exe"
        subprocess.run(
            [str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
             "-fsanitize-trap=all", "-DRC_REGISTRY_SINGLE_THREADED", "-I", str(RUNTIME), "-I", str(BASE),
             str(source_file), str(RUNTIME / "resource_core_registry.c"), "-o", str(executable)],
            env=env,
            check=True,
        )
        subprocess.run([str(executable)], env=env, check=True)


STUBS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_command_effects.h"

static RcRegistry *registry;
#define rc_registry_runtime() registry
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
static void plat_mutex_lock(PlatMutex *p) { assert(!*p); *p = 1; }
static void plat_mutex_unlock(PlatMutex *p) { assert(*p); *p = 0; }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
'''


if __name__ == "__main__":
    main()
