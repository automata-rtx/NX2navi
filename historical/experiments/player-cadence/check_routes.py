"""Run and archive the protected same-binary Field comparison."""

import argparse
import json
from pathlib import Path
import threading

from score_player import HERE, MATCH, compare, inspect
from match_run import run
from visual_check import watch


def check(mode, digest):
    for attempt in range(1, 7):
        label = f"diagnostic-replay-prebuild-player-{digest[:10]}-{mode}-{attempt:02}"
        folder = MATCH / "runs" / label / "nx-field"
        if not folder.exists():
            run("field", "nx", label, field_prebuild=True, finish_prebuild=True, player_cadence=mode)
        report = inspect(folder)
        if report["status"] == "observed_compile_linked_hitch":
            (folder / "excluded.txt").write_text("Compilation hitch observed during movement.\n")
            continue
        if report["status"] != "measured" or report["exe"] != digest or report["mode"] != mode:
            raise ValueError(f"Unusable {mode} cadence receipt: {report}")
        print(mode, folder, report["stutter"]["state"], report["cache"], flush=True)
        return report
    raise ValueError(f"Repeated compile-linked hitches in {mode} mode")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true", required=True)
    parser.parse_args()
    digest = json.loads((HERE / "build.json").read_bytes())["sha256"]
    threading.Thread(target=watch, daemon=True).start()
    rich = check("rich", digest)
    player = check("player", digest)
    result = compare(rich, player)
    output = Path(player["run"]) / "player-comparison.json"
    output.write_text(json.dumps(result, indent=2))
    print(result["status"], result.get("failures"), output, flush=True)
