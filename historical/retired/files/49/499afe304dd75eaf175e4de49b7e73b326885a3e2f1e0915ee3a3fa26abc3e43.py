"""Verify retained area-travel evidence and prepare the protected route inputs without launching."""
from hashlib import sha256
from pathlib import Path
import json

HERE = Path(__file__).resolve().parent
WORKTREE = HERE.parents[1]
PROJECT = WORKTREE.parents[1]
ROUTES = PROJECT / "build/benchmark-saves"
HISTORY = PROJECT / "build/area-history-diagnostic-runs"
ARCHIVE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119/area-return")


def file_ref(path):
    return {"path": str(path), "sha256": sha256(path.read_bytes()).hexdigest()}


def archive_commands(folder):
    path = HISTORY / folder / "commands.jsonl"
    rows = [json.loads(line) for line in path.read_text(encoding="utf8").splitlines()]
    assert rows and all("command" in row and "response" in row for row in rows)
    return path, rows


def warp_result(rows, area, entrance):
    want = f" warp {area} {entrance}"
    found = [r for r in rows if r["command"].endswith(want)]
    assert len(found) == 1
    returned = found[0]["response"]
    assert returned["ok"] and returned["reason"] == "arrived" and returned["area"] == area
    return {"area": area, "entrance": entrance, "world_us": returned["world_us"],
            "frame": returned["frame"], "position": returned["player"]}


def prove_history():
    single, simple = archive_commands("roundtrip-benchmark-04")
    expanded, tour = archive_commands("three-area-benchmark-01")
    assert simple[0]["response"]["area"] == "KakarikoVillage_Child"
    outward = warp_result(simple, "HyruleField_Child", "HyruleField_FrontOfLostWoodBridge")
    returning = warp_result(simple, "KakarikoVillage_Child", "KakarikoVillage_Entrance")
    assert outward["world_us"] < returning["world_us"]
    movement = next(r["response"] for r in simple if " measure correctness " in r["command"])
    assert movement["ok"] and movement["reason"] == "measurement_complete"
    assert movement["area"] == "KakarikoVillage_Child" and movement["world_us"] > returning["world_us"]
    assert movement["samples"] and movement["player"] != returning["position"]

    selected = json.loads((ARCHIVE / "plan.json").read_bytes())
    forest = warp_result(tour, "KokiriForest_Child", "EntrancePos")
    for stage, real in zip(selected["stages"][1:], (forest, outward)):
        assert stage["activeArea"] == real["area"] and stage["entrance"] == real["entrance"]
        assert max(abs(x-y) for x,y in zip(stage["referencePosition"], real["position"])) < 0.05

    menu = (ARCHIVE/"entry-menu.txt").read_text(encoding="utf8").splitlines()
    stock = (ROUTES/"field-route.txt").read_text(encoding="utf8").splitlines()
    presses = [command for command in menu if command and not command.startswith("@")]
    assert presses == stock[:len(presses)]
    # Preserve the original before/after arrival checks. Stock rendering and cadence settings come from the
    # candidate's existing protected harness, separate from the old experiment's DLSS and presentation setup.
    return {"completed_older_same_process_route": {"commands": file_ref(single), "outward": outward,
                    "return": returning, "returned_control": {key: movement[key] for key in (
                        "player", "area", "frame", "world_us", "samples", "turn_degrees")}},
            "current_profile_recipe": {"archive": file_ref(ARCHIVE/"plan.json"),
                    "entry_menu": file_ref(ARCHIVE/"entry-menu.txt"),
                    "alternate_arrival_proof":file_ref(expanded),
                    "input_profile_source": str(ROUTES/"field"),
                    "account_identity_source": file_ref(ROUTES/"account.uid"),
                    "debug_script": selected["settings"]["DBG_TEST"],
                    "native_settings": "Stock protected Field with original AA; use only the archived DBG_TEST override.",
                    "initial_phases": selected["stages"], "archived_seconds": selected["seconds"],
                    "before_after_ref": file_ref(ARCHIVE/"sparse-route.json")},
            "what_each_proof_covers": {
                "named_transitions": "Stock debug request calls the game's area transition. Both exact named arrivals are verified archived events. The older roundtrip was actually completed as Kakariko to Field to Kakariko in a single process.",
                "new_normal_build": "Field to Kokiri to Field scheduled scenario is a prospective diagnostic with verified destinations. Join three real active-area replies and paired displayed and guest images in one process before accepting it.",
                "post_return_control": "Feed the existing forward-stick and movement controls only after the actual Field return acknowledgment and positive current-area response. Preserve the stock route values, capture numeric motion and normal displayed sequence. An early pre-scheduled stick window may begin during a load and is insufficient.",
                "frame_lifetime": "Retain one exact selected/submitted pre-transition source and record its later WSI completion, and which prior-area resources are pending while it remains held. A time series of renders alone is insufficient.",
                "reclamation": "Capture live, pending, completed and released owned bytes/counts against the same recording/queue markers before departure, outside and after the return. Use stable ownership IDs to exclude valid resident caches. Bound stored screenshots/log rows to per-phase samples.",
                "remaining_preparation": "Latest runtime retains stock named warp/status. An evidence-triggered input step and actual per-phase resource retirement cut need to be selected for the eventual run. The old mailbox/performance script is reference only."
            }}


if __name__ == "__main__":
    result = prove_history()
    output = HERE / "area-return-readiness.json"
    output.write_text(json.dumps(result,indent=2)+"\n",encoding="utf8")
    print(output)
