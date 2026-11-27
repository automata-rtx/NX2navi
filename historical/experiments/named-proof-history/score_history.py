"""Score address history and mapping-query observations over complete movement intervals."""

import argparse
import json
from pathlib import Path
import re
import runpy


MATCH = Path(__file__).resolve().parents[1]
TOOLS = runpy.run_path(str(MATCH / "ordered-successor/score_named_resources.py"))
HISTORY = ("visits", "sampled", "last_hits", "full_lookups", "history_hits", "agrees", "differs", "invalidated",
           "used", "search_ns", "record_ns", "agree_full_ns", "observe_ns")
MAPPING = ("visits", "queries", "ready", "matches", "changed", "unstable", "query_ns", "repeat_ns", "bookkeeping_ns")


def report(folder):
    receipt, bounds, app, delivery, log = TOOLS["read_run"](folder)
    env = receipt["control_environment"]
    shadow = env.get("NX2NAVI_TEXTURE_TABLE_ADDRESS_HISTORY_SHADOW") == "1"
    use = env.get("NX2NAVI_TEXTURE_TABLE_ADDRESS_HISTORY") == "1"
    if shadow == use or env.get("NX2NAVI_TEXTURE_TABLE_ADDRESS_GROUPS", "0") != "0":
        raise ValueError("Expected exactly one address history mode and ordinary address indexing")
    mode = "shadow" if shadow else "use"
    markers = re.findall(r"resource-core address history frame=\d+ mode=(\w+)", log)
    if not markers or set(markers) != {mode}:
        raise ValueError("Address history log and runtime controls differ")
    parse = TOOLS["parse_rows"]
    history = parse(log, "resource-core address history", HISTORY, bounds, cumulative=True)
    mapping = parse(log, "resource-core address mapping", MAPPING, bounds, cumulative=True)
    frames = sorted(history.keys() & mapping.keys()) if shadow else sorted(history)
    if len(frames) < 2:
        return dict(scene=receipt["scene"], executable=receipt["exe_sha256"], mode=mode, status="missing interior observations")

    diff, cadence = TOOLS["cumul_delta"], TOOLS["cadence_span"]
    windows = []
    for first, last in zip(frames, frames[1:]):
        span = cadence(app, delivery, (first, last))
        rows = diff(history, (first, last))
        if not (0 < rows["sampled"] <= rows["visits"] and rows["agrees"] + rows["differs"] <= rows["history_hits"] <= rows["full_lookups"]):
            raise ValueError(f"Incomplete history accounting at {first}–{last}")
        window = {**span, "history": rows, "incremental_proof_share": rows["history_hits"] / max(1, rows["full_lookups"])}
        if shadow:
            maps = diff(mapping, (first, last))
            if not (maps["visits"] == rows["sampled"] and maps["matches"] <= maps["ready"] <= maps["queries"] and
                    maps["repeat_ns"] <= maps["query_ns"]):
                raise ValueError(f"Incomplete mapping accounting at {first}–{last}")
            per_delivery = rows["visits"] / rows["sampled"] / span["successful_delivery_intervals"] / 1e6
            eligible_ns = rows["agree_full_ns"]
            observer_ns = sum(rows[key] for key in ("search_ns", "record_ns", "observe_ns"))
            window.update(mapping=maps, shadow_history_net_ms_per_delivery=(eligible_ns - observer_ns) * per_delivery,
                          shadow_mapping_net_ms_per_delivery=(maps["repeat_ns"] - maps["bookkeeping_ns"]) * per_delivery)
        windows.append(window)
    return dict(scene=receipt["scene"], executable=receipt["exe_sha256"], mode=mode,
                estimate="Sampled opportunity minus measured search and maintenance costs. No live frame saving implied.",
                windows=windows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    print(json.dumps(report(parser.parse_args().run), indent=2))
