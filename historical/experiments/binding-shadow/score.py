"""Summarize complete movement windows from a qualified binding shadow capture."""
import argparse
from collections import Counter, defaultdict
import gzip
import json
from pathlib import Path
import re


PRIMARY = re.compile(r"binding shadow: window=(\d+) samples=(\d+) issued=(\d+) "
                     r"ns=(\S+) observer=(\S+) paths=(\S+) drops=(\S+)$")
DETAIL = re.compile(r"binding shadow detail: window=(\d+) gate_count/ns (.*?) producer_gate_count/ns (.*?) "
                    r"effects (.*?) slots_equal/changed (.*?) slots_changed_band_count/ns (.*?) "
                    r"offset/same_bytes/changed_bytes/unknown (.*?) phase_ns (.*?) proven_members (.*?)$")
PATHS = "live prepared stable memo".split()
OUTCOMES = "incomplete no_prior lifetime order shape special pool_unproven side_effects packet_shape".split()
GATES = "exact cpu_sample native_output plane substitute writable no_packed".split()
EFFECTS = "writes regular_buffer cpu_sample inline_uniform publication custody image_lifetime".split()
KINDS = "ubo ssbo image texel support".split()
PHASES = "ubo read_only_image image_fallback other authorization input_issue".split()
BANDS = "zero one two_to_four five_or_more".split()


def groups(s):
    return [tuple(map(int, x.split("/"))) for x in s.split()]


def accumulate(rows, names):
    return {key: list(map(sum, zip(*column, strict=True)))
            for key, column in zip(names, zip(*rows, strict=True), strict=True)}


def score(run):
    receipt = json.loads((run / "run.json").read_bytes())
    if receipt.get("timing_scored") is not True:
        raise ValueError("Timing has not qualified")
    metrics = receipt["metrics"]
    first, last = metrics["first_present"], metrics["last_present"]
    primary, detail = {}, {}
    for text in gzip.open(run / "game.log.gz", "rt", errors="replace"):
        line = text.rstrip()
        if m := PRIMARY.search(line):
            window, samples, issued = map(int, m.groups()[:3])
            if window in primary:
                raise ValueError(f"Duplicate primary window {window}")
            primary[window] = (samples, issued, *(groups(x) for x in m.groups()[3:]))
        elif m := DETAIL.search(line):
            window = int(m[1])
            if window in detail:
                raise ValueError(f"Duplicate detail window {window}")
            detail[window] = tuple(groups(x) for x in m.groups()[1:])
    if primary.keys() != detail.keys():
        raise ValueError("Primary and detail windows differ")
    windows = sorted(w for w in primary if w < 127 and first <= w * 60 and (w + 1) * 60 <= last)
    if not windows:
        raise ValueError("No complete movement windows")

    counts = Counter()
    vectors = defaultdict(list)
    for w in windows:
        samples, issued, ns, observer, paths, drops = primary[w]
        counts.update(samples=samples, issued=issued)
        for key, vector in zip(("ns", "observer", "paths"), (ns, observer, [(n,) for n in paths[0]]), strict=True):
            vectors[key].append(vector)
        for key, vect in zip(("outcomes", "gates", "effects", "slots", "changed_bands", "offsets",
                              "phases", "proven"), detail[w], strict=True):
            vectors[key].append(vect)
    timings = accumulate(vectors["ns"], ("ns",))["ns"]
    observer = accumulate(vectors["observer"], ("ns",))["ns"]
    before = max((w for w in primary if w < windows[0]), default=None)
    start_drops = primary[before][-1][0] if before is not None else (0, 0)
    end_drops = primary[windows[-1]][-1][0]
    producer, emit, pool = timings
    phases = {k: v[0] for k, v in accumulate(vectors["phases"], PHASES).items()}
    outcomes = accumulate(vectors["outcomes"], OUTCOMES)
    if sum(v[0] for v in outcomes.values()) != counts["samples"] or sum(v[1] for v in outcomes.values()) != producer:
        raise ValueError("Outcome coverage differs from paid producer totals")
    return {
        "scene": receipt["scene"], "coverage": {"first_window": windows[0], "last_window": windows[-1],
            "frames_in_reported_windows": 60 * len(windows), "holes": windows[-1] - windows[0] + 1 - len(windows),
            "scoped_samples": counts, "overflow_samples": primary.get(127, (0,))[0],
            "drops_window_bound": [x - y for x, y in zip(end_drops, start_drops, strict=True)]},
        "sampled_ns": {"producer": producer, "emit": emit, "pool": pool, "owner_observer": observer[0],
            "worker_observer": observer[1], "phases": phases,
            "other_unclassified_producer": producer - sum(v for k, v in phases.items() if k != "input_issue")},
        "proven_members": accumulate(vectors["proven"], KINDS),
        "observed_equal_changed": accumulate(vectors["slots"], KINDS),
        "offset_same_changed_unknown_bytes": accumulate(vectors["offsets"], ("ubo", "ssbo")),
        "binding_paths": accumulate(vectors["paths"], PATHS),
        "outcome_count_ns": outcomes,
        "changed_member_band_count_ns": accumulate(vectors["changed_bands"], BANDS),
        "producer_gate_count_ns": accumulate(vectors["gates"], GATES),
        "issue_effect_count": accumulate(vectors["effects"], EFFECTS),
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", nargs="+", type=Path)
    args = parser.parse_args()
    print(json.dumps([score(run) for run in args.run], indent=2))
