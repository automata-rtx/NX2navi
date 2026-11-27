"""Measure the two fixed routes with the same recorder and the pinned parent."""
import argparse
import json
from pathlib import Path
import runpy
import sys
import threading

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))
from match_run import run
from visual_check import watch

score = runpy.run_path(str(MATCH / "draw-reuse/score_run.py"))


SUITES = {"player": "player-cadence", "streamline": "replay-streamline", "reuse": "renderer-reuse", "ordered": "ordered-draw", "successor": "ordered-successor", "lookup": "resource-lookup"}


def route(scene, name, *, limit_compute=False, named_serial=False, owner_profile=False):
    suite = MATCH / SUITES[name]
    digest = json.loads((suite / "build.json").read_bytes())["sha256"]
    for i in range(1, 7):
        variant = "owner" if owner_profile else "compute512-namedserial" if named_serial else "compute512" if limit_compute else "rich"
        label = f"diagnostic-replay-prebuild-{name}-{digest[:10]}-{variant}-{i:02}"
        folder = MATCH / "runs" / label / ("nx-" + scene)
        if not folder.exists():
            run(scene, "nx", label, field_prebuild=True, finish_prebuild=True,
                player_cadence="rich", replay_streamline=name == "streamline", renderer_reuse=name == "reuse",
                ordered_draw=name == "ordered", limit_compute=limit_compute, named_serial=named_serial,
                ordered_successor=name == "successor", owner_profile=owner_profile, lookup_build=name == "lookup")
        row = score["summarize"](folder)
        if row["exe"] != digest or row["status"] != "measured":
            raise ValueError(f"{folder}: {row.get('reason',row['status'])}")
        if row["stutter"]["state"] == "observed_compile_linked_hitch":
            (folder / "excluded.txt").write_text("Compilation hitch in movement. Exclude this attempt.\n")
            continue
        failed = [key for key, passed in row["checks"].items() if not passed]
        if failed:
            raise ValueError(f"{folder}: {failed}")
        return row
    raise ValueError(f"Compilation stutter persists on {scene}; inspect cache before retrying.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", nargs="+", choices=("field", "kokiri"))
    parser.add_argument("--parent-only", action="store_true")
    parser.add_argument("--owner-profile", action="store_true")
    parser.add_argument("--limit-compute", action="store_true")
    parser.add_argument("--named-serial", action="store_true")
    parser.add_argument("--build", choices=("streamline","reuse","ordered","successor","lookup"), default="streamline")
    args = parser.parse_args()
    if args.owner_profile and (args.build not in ("successor","lookup") or args.parent_only or args.limit_compute or args.named_serial):
        parser.error("Owner-cost capture requires the successor diagnostic")
    if args.limit_compute and args.build != "ordered":
        parser.error("Compute warmup comparison requires the ordered build")
    if args.named_serial and (not args.limit_compute or args.parent_only):
        parser.error("Named-recording comparison requires --build ordered --limit-compute")
    threading.Thread(target=watch, daemon=True).start()
    for scene in args.scene:
        if args.owner_profile:
            candidate = route(scene, args.build, owner_profile=True)
            print(scene, "diagnostic only", candidate["delivered"], flush=True)
            continue
        if args.limit_compute:
            candidate = route(scene, "ordered", limit_compute=True, named_serial=args.named_serial)
            print(scene, candidate["delivered"], flush=True)
            continue
        baseline = route(scene, {"lookup":"successor","successor":"ordered","ordered":"reuse","reuse":"streamline","streamline":"player"}[args.build])
        print(scene, "parent", baseline["delivered"], flush=True)
        if not args.parent_only:
            candidate = route(scene, args.build)
            comparison = score["compare"](baseline, candidate, MATCH / SUITES[args.build] / "build.json")
            (Path(candidate["run"]) / f"{args.build}-comparison.json").write_text(json.dumps(comparison, indent=2))
            print(scene, comparison["status"], comparison.get("failures"), candidate["delivered"], flush=True)
