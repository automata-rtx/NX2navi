"""Compile the named-table and registry headless checks against this suite's source."""
import json
import os
from pathlib import Path
import subprocess


def main():
    tests = Path(__file__).resolve().parent
    suite = tests.parent
    runtime = suite / "source/runtime"
    baseline = suite.with_name("writer-growth") / "source/runtime"
    resource_path = suite.parents[2] / ".worktrees/resource-path"
    manifest = resource_path / "build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    compiler = Path(json.loads(manifest.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"]}
    original_checks = ("resource_schedule_certificate_check.c", "resource_core_registry_check.c")
    compiled = tests / "texture-checks"
    compiled.mkdir(exist_ok=True)

    sources = [
        (suite / "source/tests/texture-table-frontier.c", []),
        (tests / "texture-rechecks.c", [runtime / "fresh_deps.c"]),
    ]
    for name in original_checks:
        # The original checks include their neighboring registry directly. Keep the
        # check bodies identical and point the include at this suite's registry.
        original = (resource_path / "tests" / name).read_text()
        copied = compiled / name
        copied.write_text(original.replace("../runtime/resource_core_registry.c", "resource_core_registry.c"))
        sources.append((copied, []))

    for source, extra in sources:
        exe = compiled / source.with_suffix(".exe").name
        subprocess.run(
            [str(compiler), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
             "-I", str(runtime), "-I", str(baseline), str(source), *map(str, extra), "-o", str(exe)],
            env=env,
            check=True,
        )
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
