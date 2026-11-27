"""Check the ordinary capture and qualified mapping cache with the same inputs."""

import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
RUNTIME = HERE.parent / "source/runtime"
HISTORY = runpy.run_path(str(MATCH / "named-proof-history/tests/check_history.py"))
BASE = HISTORY["BASE"]


def check():
    manifest = BASE["ROOT"] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    commands = json.loads(manifest.read_bytes())["compile"]["vk_exec.c"]
    compiler = Path(commands[0])
    virtual_runtime = Path(commands[-1]).parent
    with tempfile.TemporaryDirectory(dir=HERE) as directory:
        out = Path(directory)
        env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"], "TEMP": directory, "TMP": directory}
        overlay = json.loads((MATCH / "cpu-sample-fast/objects/overlay.json").read_bytes())
        rows = {row["name"]: row for row in overlay["roots"]}
        for file in RUNTIME.iterdir():
            name = (virtual_runtime / file.name).as_posix()
            rows[name] = {"type": "file", "name": name, "external-contents": file.as_posix()}
        vfs = out / "overlay.json"
        vfs.write_text(json.dumps(dict(overlay, roots=list(rows.values()))))
        includes = [item for item in commands if item.startswith("-I")]
        for unit in ("vk_exec_draw.c", "vk_texture.c"):
            subprocess.run([str(compiler), "-std=gnu11", "-fsyntax-only", "-w", "-ivfsoverlay", str(vfs),
                            *includes, str(virtual_runtime / unit)], env=env, check=True)

        HISTORY["prepare"](out)
        fixture = out / "fixture.c"
        text = fixture.read_text(encoding="utf-8")
        text = text.replace("static int vk_native_mapping_capture(", "static unsigned mapping_queries;\n"
                            "static int vk_native_mapping_capture(")
        text = text.replace("    const VkNativeMapping *m = &virtual_fixture_mapping;",
                            "    ++mapping_queries;\n    const VkNativeMapping *m = &virtual_fixture_mapping;")
        text = text.replace("static int vk_native_effect_topology_current(", "static int remap_after_lock;\n"
                            "static int vk_native_effect_topology_current(")
        text = text.replace("    ++topology_checks;", "    if (remap_after_lock) { ++topology_now; remap_after_lock = 0; }\n"
                            "    ++topology_checks;")
        text = text.replace("int main(void) {", '#include "cache_cases.inc"\n\nint main(void) {\n    cache_cases();')
        fixture.write_text(text, encoding="utf-8")
        include_paths = (out, HERE, RUNTIME, HISTORY["LIVE"], HISTORY["HERE"], BASE["HERE"], BASE["NATIVE"],
                         BASE["BASE"] / "source/runtime", MATCH / "named-custody/source/runtime")
        exe = out / "cache.exe"
        subprocess.run([str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-Wno-unused-variable", "-Wno-unused-but-set-global", "-fsanitize=undefined", "-fsanitize-trap=all",
                        "-DBASELINE_ONLY=0", *(f"-I{p}" for p in include_paths), str(fixture),
                        str(BASE["BASE"] / "source/runtime/fresh_deps.c"), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    check()
