"""Compile the original CPU resolver and the candidate address predicate with controlled backing."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
ROOT = MATCH.parents[1]
BASELINE = MATCH / "writer-growth/source/runtime"
CANDIDATE = HERE.parent / "source/runtime"
REPLAY = MATCH / "replay-suite/source/runtime"
CUSTODY = MATCH / "texture-reuse/source/runtime"
MANIFEST = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
CHANGES = {0xA00: 179, 0x000: 8, 0xE00: 1, 0x180: 1}

sys.path.insert(0, str(ROOT / "tests"))
from bind_recipe_check import function

sys.path.insert(0, str(ROOT / "tools"))
from check_content import GENERATED_MARKER


def generated(path, source):
    path.write_text(f"// {GENERATED_MARKER}\n{source}", encoding="utf-8")


def definition(source, name):
    start = re.search(rf"^(?:[A-Za-z_]\w*[ \t]+)+\**{name}\([^;{{]*\)\s*{{", source, re.M)
    if not start:
        raise ValueError(f"Missing production definition {name}")
    return function(source[start.start():], name)


def audit_records():
    diagnostic = MATCH / "binding-audit"
    sys.path.insert(0, str(diagnostic))
    from score_probe import BUNDLE, HEADER, decode

    build = json.loads((diagnostic / "build.json").read_bytes())
    run = MATCH / "runs" / f"diagnostic-replay-prebuild-binding-{build['sha256'][:10]}-01/nx-field"
    report = json.loads((run / "cost-summary.json").read_bytes())
    metrics = json.loads((run / "run.json").read_bytes())["metrics"]
    _, host, _ = BUNDLE["read_capture"](run / "cadence.bin.gz")
    times = [t for f, t, ok, *_ in host if metrics["first_present"] <= f <= metrics["last_present"] and ok]
    data = BUNDLE["read_bytes"](run / "binding-audit.bin.gz")
    raw = list(decode(data, capped_prefix=True))
    _, _, attempted, cap = HEADER.unpack_from(data)
    if attempted > cap:
        first = min(r[0] for r in raw)
        ends = {}
        for r in raw:
            ends[r[6]] = max(r[1], ends.get(r[6], 0))
        times = [t for t in times if first <= t <= min(ends.values())]
    points, _, _ = BUNDLE["point_rows"](run / "replay.profile.gz", diagnostic / "ocarina-binding-audit.exe")
    owner_tids = {tid for t, _, tid, _ in points if times[0] <= t <= times[-1]}
    assert owner_tids
    rows = []
    for begin, end, scene, ordinal, _, frame, tid, site, flags, cell, result in raw:
        if not (times[0] <= begin and times[0] < end <= times[-1] and tid in owner_tids):
            continue
        if site == 1 and flags & 1 and not flags & 6 and flags & 64 and not result:
            rows.append((scene, ordinal, frame, cell, flags & 0xF80))
    changes = Counter(r[-1] for r in rows if r[-1] != 0xF80)
    assert changes == CHANGES, changes
    equal = sum(r[-1] == 0xF80 for r in rows)
    assert equal == report["address_outcomes"]["equal"], equal
    return rows, changes, equal


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, default=CANDIDATE)
    parser.add_argument("--skip-audit", action="store_true")
    parser.add_argument("--baseline-only", action="store_true")
    args = parser.parse_args()
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    baseline = (BASELINE / "vk_texture.c").read_text(encoding="utf-8")
    resident = (BASELINE / "native_sample_origin.inc").read_text(encoding="utf-8")
    resolver = [
        (baseline, "make_key"), (baseline, "same_but_swizzle"), (baseline, "follow_size_matches"),
        (baseline, "follow_size_ok"), (baseline, "mirror_refused"), (baseline, "tex_mirrored"),
        (baseline, "from_storage"), (baseline, "alias_has_gpu_content"), (baseline, "stale_kept"),
        (baseline, "slot_storage_readable"), (baseline, "slot_result_view"),
        (baseline, "native_texture_mapping_matches"),
        (resident, "slot_resident_choice"), (baseline, "slot_resolve"),
    ]
    generated(out / "original_resolver.h", "static uint64_t n_follow_refused;\n" +
              "\n".join(definition(src, name) for src, name in resolver))
    if not args.baseline_only:
        candidate = (args.runtime / "texture_table_sample.inc").read_text(encoding="utf-8")
        callback = (args.runtime / "texture_table_draw.inc").read_text(encoding="utf-8")
        custody = (CUSTODY / "vk_native_custody_memory.inc").read_text(encoding="utf-8")
        watch = (args.runtime / "texture_table_watch.h").read_text(encoding="utf-8")
        types = (args.runtime / "vk_texture_table.h").read_text(encoding="utf-8")
        batch = re.search(r"typedef struct \{[^{}]+\} VkTextureTableAddressBatch;", types)
        assert batch
        generated(out / "candidate_batch.h", batch.group())
        native_functions = ("native_image_link", "native_image_lock", "vk_native_image_hold_matches",
                            "vk_native_image_hold_retired", "vk_native_image_hold_current")
        generated(out / "candidate_custody.h", "\n".join(definition(custody, name) for name in native_functions))
        generated(out / "original_touch.h", definition(baseline, "touch"))
        generated(out / "candidate_selection.h",
                  "\n".join(definition(candidate, name) for name in (
                      "named_table_touch_native", "named_table_same_native_choice",
                      "vk_texture_table_selection_unchanged_locked")))
        generated(out / "candidate_callback.h", definition(callback, "named_table_address_affected"))
        generated(out / "candidate_watch.h", definition(watch, "texture_table_watch_address"))
    rows, changes, equal = ([], {}, 0) if args.skip_audit else audit_records()
    records = ["static const AuditRecord audit_records[] = {"]
    records.extend(f"    {{{scene}, {ordinal}, {frame}, {cell}, {flags:#x}}},"
                   for scene, ordinal, frame, cell, flags in rows)
    generated(out / "audit_records.h", "\n".join(records + ["};"]))
    exe = out / "check_selection.exe"
    clang = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    index_sources = [] if args.baseline_only else [str(args.runtime / "fresh_deps.c")]
    subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fsanitize=undefined", "-fsanitize-trap=all",
                    f"-DBASELINE_ONLY={int(args.baseline_only)}", "-I", str(out),
                    "-I", str(args.runtime), "-I", str(REPLAY), str(HERE / "check_selection.c"),
                    *index_sources, "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
    if rows:
        print(f"Field audit equality records: {equal} equal, {sum(changes.values())} changed, "
              f"masks {dict((hex(k), v) for k, v in sorted(changes.items()))}")


if __name__ == "__main__":
    main()
