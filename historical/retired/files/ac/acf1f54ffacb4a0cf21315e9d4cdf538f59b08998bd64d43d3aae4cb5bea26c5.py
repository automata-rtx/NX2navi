"""Compare a matching protected route to exact frozen 43768105 1% lows."""
import argparse
import gzip
from hashlib import file_digest
import json
from math import dist
from pathlib import Path


OUT = Path(__file__).resolve().parent
STOCK = OUT.parents[1] / "resource-core-hybrid-player-partial-prefix"
WATCHED = ("whole", "rolling_1s", "rolling_5s")
SETTINGS = ("AA", "RENDER_SCALE", "GAME_RES", "VK_PRESENT", "FULLSCREEN", "UPSCALER", "FPS_LIMIT",
            "FRAMEGEN", "WINDOW_SIZE", "REPLAY_ASYNC", "REPLAY_PIPE", "REPLAY_WORKERS", "TAA", "DLAA",
            "DYN_RES", "SHADER_CACHE", "TEXTURE_TABLE_DELTA")


def require(claim, detail):
    if not claim:
        raise ValueError(detail)


def run(stage, scene):
    directory, = (stage / "gameplay/basics").glob(f"{scene}-*-clean-stack")
    receipt = json.loads((directory / "basics.json").read_bytes())
    summary = json.loads(gzip.decompress((directory / "clean-cadence-summary.json.gz").read_bytes()))
    with (stage / "ocarina.exe").open("rb") as executable:
        actual = file_digest(executable, "sha256").hexdigest()
    require(receipt["passed"] and receipt["graphics_sanity"]["passed"] and receipt["protected_state_unchanged"],
            f"Protected route or startup image failed at {directory}")
    require(actual == summary["receipt"]["executable_sha256"] == receipt["executable_sha256"],
            f"Application identity differs at {directory}")
    return directory, summary, receipt


def score(candidate, scene, output=None):
    _, reference, a = run(STOCK, scene)
    home, trial, b = run(candidate, scene)
    expected, observed = reference["receipt"], trial["receipt"]
    for key in ("route_sha256", "saved_inputs", "startup_warmth", "swapchain"):
        require(expected[key] == observed[key], f"Mismatched route control {key}")
    for key in SETTINGS:
        require(expected["settings"].get(key) == observed["settings"].get(key), f"Mismatched setting {key}")
    require(a["movement"]["spawn_xyz"] == b["movement"]["spawn_xyz"], "Mismatched saved spawn")
    terminal = {key:item["movement"]["terminal_xyz"] for key,item in (("baseline",a),("candidate",b))}
    result = {"scene": scene, "baseline": a["executable_sha256"], "candidate": b["executable_sha256"],
              "baseline_missing_host_ids": len(reference["cadence"]["missed_app_ids"]),
              "candidate_missing_host_ids": len(trial["cadence"]["missed_app_ids"]),
              "terminal_positions": terminal, "terminal_position_delta": dist(terminal["baseline"],terminal["candidate"])}
    for stream in ("application", "successful_host_call"):
        result[stream] = {}
        for window in WATCHED:
            old, new = (item["cadence"][stream][window] for item in (reference, trial))
            if window != "whole":
                old, new = old["worst"], new["worst"]
            threshold = old["p99_ns"] / 4
            result[stream][window] = {"threshold_ns": threshold, "base_p99_ns": old["p99_ns"],
                                      "measured_p99_ns": new["p99_ns"], "samples": new["samples"],
                                      "low_samples": new["low_sample_count"],
                                      "improvement": old["p99_ns"] / new["p99_ns"],
                                      "p99_reduction_pct": 100 * (1 - new["p99_ns"] / old["p99_ns"]),
                                      "one_percent_low_gain_pct": 100 * (old["p99_ns"] / new["p99_ns"] - 1),
                                      "passed_fourfold": new["p99_ns"] <= threshold}
    if output or candidate.resolve() != STOCK.resolve():
        target = output or home / "fourfold-comparison.json"
        target.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    for stream in ("application", "successful_host_call"):
        print(scene, stream, " / ".join(f"{result[stream][w]['improvement']:.3f}x "
              f"({result[stream][w]['p99_reduction_pct']:+.1f}% p99 time reduction)" for w in WATCHED))
    return result


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("candidate", type=Path)
    cli.add_argument("--scene", choices=("kokiri", "field"), required=True)
    cli.add_argument("--output", type=Path)
    args = cli.parse_args()
    result = score(args.candidate, args.scene, args.output)
    return 0 if result["application"]["whole"]["passed_fourfold"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
