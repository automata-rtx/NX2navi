"""Headless range-certificate experiment using archived UBO requests."""
import gzip
import json
import os
from pathlib import Path
import re
from statistics import median
import subprocess


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[2]
ROOT = MATCH.parents[1]
PINNED = MATCH / "registry-overlap/source/runtime/resource_core_registry.c"
COMPILER = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")


def replace(source, before, after):
    assert source.count(before) == 1
    return source.replace(before, after)


def variant(source):
    source = replace(source, "    Tree registrations, authority;\n",
        """    Tree registrations, authority;
    // These guest ranges had no overlapping writer at the recorded authority epoch.
    struct { uint64_t offset, size, epoch; } negative_reads[32];
""")
    start = source.index("RcRegistryResult rc_registry_read_range_at(")
    stop = source.index("\nstatic int device_buffer_read_blocker", start)
    original = source[start:stop]
    changed = replace(original,
        "    int blocked = authority_overlaps(r, range, ordered_read_blocker, &read);",
        """    const uint64_t epoch = __atomic_load_n(&r->authority_epoch, __ATOMIC_RELAXED);
    if (range.backing == RC_GUEST_COMPATIBILITY_BACKING && epoch) {
        const size_t index = mixed((range.offset >> 4) ^ range.size) &
            (sizeof r->negative_reads / sizeof r->negative_reads[0] - 1);
        typeof(r->negative_reads[0]) *cached = &r->negative_reads[index];
        if (cached->epoch == epoch && cached->offset == range.offset && cached->size == range.size) {
            rc_registry_read_cohort_range(r, range);
            r->stats.ordered_observations++;
            unlock_registry(r);
            return RC_REGISTRY_OK;
        }
        const int blocked = authority_overlaps(r, range, ordered_read_blocker, &read);
        // The guest backing uses only the interval tree. A future pending writer lets this read
        // proceed but cannot establish absence of writers at another cut.
        if (!blocked && !rc_registry_position_valid(read.next_write))
            *cached = (typeof(*cached)){range.offset, range.size, epoch};
        if (blocked) r->stats.ordered_blocked++;
        else r->stats.ordered_observations++;
        unlock_registry(r);
        return blocked ? RC_REGISTRY_BLOCKED : RC_REGISTRY_OK;
    }
    int blocked = authority_overlaps(r, range, ordered_read_blocker, &read);""")
    return source[:start] + changed + source[stop:]


def archive():
    captures = {}
    for scene in ("field", "kokiri"):
        run = MATCH / "runs/scored-wip27-7d0295a4a3-01" / ("nx-" + scene)
        metrics = json.loads((run / "run.json").read_bytes())["metrics"]
        start, end = metrics["first_present"], metrics["last_present"]
        requests, occupancy, shadow = set(), [], [0, 0]
        frame = 0
        with gzip.open(run / "game.log.gz", "rt", errors="replace") as log:
            for line in log:
                if row := re.search(r"resource effects: frame (\d+)", line):
                    frame = int(row[1])
                if row := re.search(r"regular-buffer issued role=ubo provider=submit-snapshot .*? frame=(\d+).*? address=(0x[0-9a-f]+) bytes=(\d+)", line):
                    if start <= int(row[1]) <= end:
                        requests.add((int(row[2], 16), int(row[3])))
                if row := re.search(r"registry records \d+ writers (\d+).* writers pending (\d+) submitted (\d+) holds (\d+) foreign (\d+)", line):
                    if start + 60 <= frame <= end:
                        occupancy.append(tuple(map(int, row.groups())))
                if "UBO capture shadow" in line:
                    row = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
                    if start + 60 <= row["frame"] <= end:
                        shadow[0] += row["checks"]
                        shadow[1] += row["stable_same_cut"]
        assert len(requests) == 4 and occupancy and shadow[0]
        captures[scene] = (sorted(requests), int(median(row[0] for row in occupancy)),
                           round(100 * shadow[1] / shadow[0]))
    return captures


def bench():
    sources = {"baseline": PINNED.read_text(), "certificate": variant(PINNED.read_text())}
    trials = {}
    for name, source in sources.items():
        directory = HERE / name
        directory.mkdir(exist_ok=True)
        (directory / "registry_variant.c").write_text(source, encoding="utf-8")
        env = dict(os.environ, PATH=str(COMPILER.parent) + os.pathsep + os.environ["PATH"],
                   TEMP=str(directory), TMP=str(directory))
        flags = [str(COMPILER), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-I", str(directory), "-I", str(MATCH / "replay-streamline/source/runtime"),
                 "-I", str(MATCH / "writer-growth/source/runtime"), str(HERE / "probe_negative.c")]
        exe = directory / "probe.exe"
        subprocess.run([*flags, "-o", str(exe)], env=env, check=True)
        checks = directory / "differential.exe"
        subprocess.run([*flags, "-fsanitize=undefined", "-fsanitize-trap=undefined", "-o", str(checks)],
                       env=env, check=True)
        subprocess.run([str(checks)], env=env, check=True)
        suite = MATCH / "writer-growth/source/tests/registry-suite.c"
        local = directory / "registry-suite.c"
        local.write_text(suite.read_text().replace('"../runtime/resource_core_registry.c"', '"registry_variant.c"')
                         .replace('"../runtime/', '"'), encoding="utf-8")
        suite_exe = directory / "registry-suite.exe"
        subprocess.run([*flags[:-1], "-fsanitize=undefined", "-fsanitize-trap=undefined", str(local),
                        "-o", str(suite_exe)], env=env, check=True)
        subprocess.run([str(suite_exe)], env=env, check=True)
        trials[name] = (exe, env)
    results = {}
    for scene, (extents, occupancy, repeat) in archive().items():
        for topology in ("spread", "dense", "foreign"):
            for edits in (1, 4, 8):
                sample = {name: [] for name in trials}
                for attempt in range(5):
                    for name in list(trials)[::(-1 if attempt % 2 else 1)]:
                        exe, env = trials[name]
                        args = [topology, occupancy, repeat, edits, *(v for pair in extents for v in pair)]
                        values = subprocess.check_output([str(exe), *map(str, args)], env=env, text=True).split()
                        sample[name].append((int(values[0]), int(values[1]), float(values[2])))
                assert len({x[0] for runs in sample.values() for x in runs}) == 1
                results[f"{scene}/{topology}/{edits}"] = {
                    name: {"blocked": runs[0][0], "visited": runs[0][1], "ms": median(r[2] for r in runs)}
                    for name, runs in sample.items()
                }
    (HERE / "headless-receipt.json").write_text(json.dumps(results, indent=2) + "\n")
    candidate = HERE / "source/runtime"
    candidate.mkdir(parents=True, exist_ok=True)
    (candidate / PINNED.name).write_text(sources["certificate"], encoding="utf-8", newline="\n")
    print(json.dumps(results))


if __name__ == "__main__":
    bench()
