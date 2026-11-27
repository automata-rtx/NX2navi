"""Capture one protected WIP29 route with CPU and named-history detail enabled."""
import argparse
import json
from pathlib import Path
import sys
from threading import Event, Thread


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path[:0] = [str(MATCH), str(MATCH / "ordered-successor"), str(MATCH / "player-cadence"), str(MATCH / "binding-shadow")]

from bench_formal import ARCHIVES, SHOTS, hashes, watch_attempt, write_new
from match_run import RUNS, run, verify_runtime
from match_score import need
from score import score as score_binding
from score_player import inspect
from score_phases import score as score_cpu


def check(scene):
    build = json.loads((HERE / "build.json").read_bytes())
    exe = verify_runtime("nx", cpu_sample_fast=True)
    for index in range(1, 7):
        label = f"diagnostic-replay-prebuild-cpu-sample-{build['sha256'][:10]}-probe-{index:02}"
        folder = RUNS / label / f"nx-{scene}"
        if (folder / "excluded.txt").is_file():
            continue
        if not folder.exists():
            stop = Event()
            watcher = Thread(target=watch_attempt, args=(folder, exe, stop), daemon=True)
            watcher.start()
            try:
                run(scene, "nx", label, field_prebuild=True, finish_prebuild=True, player_cadence="rich", cpu_sample_fast=True)
            finally:
                stop.set()
                watcher.join()
        result = inspect(folder)
        if result["status"] == "observed_compile_linked_hitch" or result["status"].startswith("unresolved_"):
            with (folder / "excluded.txt").open("x", encoding="utf-8") as f:
                f.write(result["status"] + "\n")
            continue
        need(result["status"] == "measured" and result["exe"] == build["sha256"], str(result))
        need(all((folder / name).is_file() for name in SHOTS), "Missing visual capture")
        receipt = json.loads((folder / "run.json").read_bytes())
        controls = receipt["control_environment"]
        for key, value in (("BINDING_SHADOW", "1"), ("CPU_SAMPLE_PHASES", "1"),
                           ("TEXTURE_TABLE_ADDRESS_HISTORY_SHADOW", "1"), ("TEXTURE_TABLE_ADDRESS_GROUPS", "0"),
                           ("TEXTURE_TABLE_ADDRESS_HISTORY", "0")):
            need(controls.get("NX2NAVI_" + key) == value, "Unexpected WIP29 control " + key)
        output = dict(state="visual_review_pending", route=result,
                      bindings=score_binding(folder), cpu_phases=score_cpu(folder, receipt["metrics"]),
                      files=hashes(folder, ARCHIVES + SHOTS))
        path = folder / "cpu-sample-receipt.json"
        if not path.exists():
            write_new(path, output)
        else:
            need(json.loads(path.read_bytes()) == output, "Diagnostic receipt was replaced")
        print(path, flush=True)
        return
    raise ValueError("Repeated compile-linked or unresolved stutter")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true", required=True)
    parser.add_argument("--scene", choices=("kokiri", "field"), required=True)
    args = parser.parse_args()
    check(args.scene)
