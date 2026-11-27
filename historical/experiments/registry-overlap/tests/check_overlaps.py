"""Compare the real interval traversal and two bounded alternatives in isolation."""
import argparse
import ctypes
import json
import os
from pathlib import Path
from statistics import median
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
match = root / "build/triforce-match"
lane = match / "registry-overlap"
base = match / "replay-streamline/source/runtime"
candidate = lane / "source/runtime"
runtime = root / ".worktrees/resource-path/runtime"
guards = match / "writer-growth/source/runtime"
name = "resource_core_registry.c"
manifest = json.loads((runtime.parent / "build/resource-core-hybrid-player-fourfold-production/input-manifest.json").read_bytes())
clang = next(Path(n) for n in manifest["toolchain"] if Path(n).name == "clang.exe")
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)


def guest_bound(source):
    """One extra extent for the measured guest-compatibility key, for comparison only."""
    source = source.replace("order, priority, max_end;", "order, priority, max_end, guest_end;")
    end = "    if (b && b->max_end > n->max_end) n->max_end = b->max_end;"
    assert source.count(end) == 1
    source = source.replace(end, end + """
    n->guest_end = n->range.backing == RC_GUEST_COMPATIBILITY_BACKING ? n->range.offset + n->range.size : 0;
    if (a && a->guest_end > n->guest_end) n->guest_end = a->guest_end;
    if (b && b->guest_end > n->guest_end) n->guest_end = b->guest_end;""")
    needle = "    if (n->max_end <= range.offset) return 0;"
    return source.replace(needle, """    if ((range.backing == RC_GUEST_COMPATIBILITY_BACKING ? n->guest_end : n->max_end) <= range.offset) return 0;""")


def run(passes):
    exe = {}
    sources = {"base": (base / name).read_text(), "entry_bound": (candidate / name).read_text()}
    sources["guest_bound"] = guest_bound(sources["entry_bound"])
    with tempfile.TemporaryDirectory(dir=lane) as location:
        directory = Path(location)
        env.update(TEMP=location, TMP=location)
        flags = [str(clang), "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-I", str(directory), "-I", str(base), "-I", str(guards), "-I", str(runtime)]
        fixture = str(lane / "tests/check_overlaps.c")
        for key, source in sources.items():
            (directory / "registry_variant.c").write_text(source, encoding="utf-8")
            for debug in (False, True):
                target = directory / (key + ("-ubsan.exe" if debug else ".exe"))
                sanitizer = ["-fsanitize=undefined", "-fsanitize-trap=undefined"] if debug else []
                subprocess.run([*flags, *sanitizer, fixture, "-o", str(target)], env=env, check=True)
                if debug:
                    subprocess.run([str(target)], env=env, stdout=subprocess.DEVNULL, check=True)
                else:
                    exe[key] = target
        (directory / name).write_text(sources["entry_bound"], encoding="utf-8")
        suite = guards.parent / "tests/registry-suite.c"
        suite_local = directory / "registry-suite.c"
        suite_local.write_text(suite.read_text().replace('"../runtime/', '"'), encoding="utf-8")
        suite_exe = suite_local.with_suffix(".exe")
        subprocess.run([*flags, "-fsanitize=undefined", "-fsanitize-trap=undefined", str(suite_local),
                        "-o", str(suite_exe)], env=env, check=True)
        subprocess.run([str(suite_exe)], env=env, stdout=subprocess.DEVNULL, check=True)
        trials = {key: {} for key in exe}
        for i in range(passes):
            order = list(exe.keys())
            order = order[i % len(order):] + order[:i % len(order)]
            for key in order:
                rows = subprocess.check_output([str(exe[key])], env=env, text=True).splitlines()
                for row in rows:
                    shape, blocked, visits, query_ms, mutate_ms = row.split()
                    trials[key].setdefault(shape, []).append((int(blocked), int(visits), float(query_ms), float(mutate_ms)))
    result = {}
    for key, shapes in trials.items():
        result[key] = {}
        for shape, rows in shapes.items():
            blocked = rows[0][0]
            assert all(row[:2] == rows[0][:2] for row in rows)
            assert blocked == trials["base"][shape][0][0]
            result[key][shape] = {"blocked": blocked, "entry_visits": rows[0][1],
                "query_ms": median(row[2] for row in rows), "erase_insert_ms": median(row[3] for row in rows)}
    return result


if __name__ == "__main__":
    arguments = argparse.ArgumentParser(description=__doc__)
    arguments.add_argument("--repeats", default=7, type=int)
    print(json.dumps(run(arguments.parse_args().repeats), indent=2))
