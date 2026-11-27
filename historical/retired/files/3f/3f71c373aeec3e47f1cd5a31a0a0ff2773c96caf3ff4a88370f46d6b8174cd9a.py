"""Verify the actual 1290×540 R8 writer and original sampled reader in the protected saves."""

import argparse
import gzip
from hashlib import file_digest
import json
from pathlib import Path
import re


TAG = "{scene}-sync-no-pipe-prebuild-stock-visuals-image-producers-native-game-aa"
STAGE_PIN = "7b916239161c4d87943d892858413502b03b781bce78f4f0a95e5e06f3a6a8c9"
SHAPE = ("9", "1290", "540", "1", "0", "0")
IDENTITY = ("image", "owner", "birth", "mapping")
SHAPE_FIELDS = ("format", "width", "height", "aspect", "mip", "layer")
CUT = ("scene", "ordinal", "part")


def digest(path):
    with path.open("rb") as source:
        return file_digest(source, "sha256").hexdigest()


def load(directory, scene, executable):
    path = directory / "diagnostic-runs" / TAG.format(scene=scene)
    package = path / "run.json"
    log = path / "game.log.gz"
    run = json.loads(package.read_bytes())
    checked_scope = all(run[key] for key in ("save_inputs_unchanged", "player_save_unchanged", "player_ini_unchanged",
                                              "verified_executable_unchanged", "compressed_log_verified", "private_profile_removed"))
    isolation = run.get("test_desktop", {})
    if not (run["scene"] == scene and run["executable_sha256"] == executable and run["exit_code"] == 0 and
            run["world_loaded"] and run["settings"].get("COMPUTE_STORAGE_TRACE") == "1" and checked_scope and
            isolation.get("input_before") and isolation.get("input_samples") == [isolation.get("input_before")] and
            isolation.get("input_before") == isolation.get("input_after") and
            not isolation.get("isolated_desktop_became_input", True) and not isolation.get("monitor_error") and
            isolation.get("window_seen_on_test_desktop") is True and isolation.get("job_processes_after_cleanup") == 0):
        raise ValueError(f"Protected {scene} route lacks the expected executable, isolation or restoration receipt")

    writers, readers = [], []
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as source:
        for number, line in enumerate(source, 1):
            if "resource-core compute-storage issued " not in line:
                continue
            row = {"log_line": number, **dict(re.findall(r"(\w+)=([^\s]+)", line))}
            if tuple(row[key] for key in SHAPE_FIELDS) != SHAPE:
                continue
            if row["role"] == "storage-write":
                writers.append(row)
            elif row["role"] == "image-read":
                readers.append(row)

    joins = []
    for reader in readers:
        for writer in writers:
            if (all(reader[key] == writer[key] for key in IDENTITY) and
                all(reader[f"prior_{key}"] == writer[key] for key in CUT) and
                all(int(row[key], 16) for row in (writer, reader) for key in ("image", "view")) and
                all(int(row[key]) for row in (writer, reader) for key in ("registration", "owner", "birth", "mapping", "part")) and
                reader["registration"] != writer["registration"] and writer["log_line"] < reader["log_line"] and
                (reader["prior_completed"] == "1" or reader["part"] == writer["part"]) and
                (int(writer["scene"]), int(writer["ordinal"])) < (int(reader["scene"]), int(reader["ordinal"]))):
                joins.append({"writer": writer, "reader": reader})

    return {"run_sha256": digest(package), "log_sha256": digest(log),
            "original_writers": len(writers), "original_readers": len(readers),
            "joins": joins, "world_joins": sum(row["reader"]["world"] == "1" for row in joins),
            "startup_joins": sum(row["reader"]["world"] == "0" for row in joins)}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("gameplay", type=Path)
    cli.add_argument("output", type=Path)
    args = cli.parse_args()
    stage = args.gameplay.resolve()
    verified = json.loads((stage.parent / "verified-build.json").read_bytes())
    pair = json.loads((stage / "pair-launch.json").read_bytes())
    executable = verified["sha256"]
    if not (pair["candidate_executable_sha256"] == executable and pair["routes"] == {"field": 0, "kokiri": 0} and
            pair["protected_state_unchanged"] and pair["restored_shared_stage_executable_sha256"] == STAGE_PIN):
        raise ValueError("Protected pair receipt does not match the verified executable and restored stage")
    saves = {scene: load(stage, scene, executable) for scene in ("field", "kokiri")}
    passed = all(save["joins"] for save in saves.values())
    args.output.write_text(json.dumps({"executable_sha256": executable, "pair_sha256": digest(stage / "pair-launch.json"),
                                       "shape": [1290, 540], "vk_format": 9, "passed": passed,
                                       "saves": saves}, indent=2) + "\n", encoding="utf-8", newline="\n")
    if not passed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
