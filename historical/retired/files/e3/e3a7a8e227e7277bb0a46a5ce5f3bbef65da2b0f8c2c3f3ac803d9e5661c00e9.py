"""Join actual area state, submitted frames, visual pairs and resource retirement observations."""
from argparse import ArgumentParser
from bisect import bisect_right
from collections import defaultdict
from hashlib import sha256
from pathlib import Path
import gzip
import json
import math
import re

from PIL import Image, ImageDraw

HERE = Path(__file__).resolve().parent
OUT = HERE.with_name("resource-core-hybrid-area-return") / "gameplay"


def values(text):
    return dict(re.findall(r"(\w+)=([^\s]+)", text))


def join_at(log_line, frames, key):
    locations = [frame["log_line"] for frame in frames]
    cursor = bisect_right(locations, log_line)
    return {f"nearest_{key}_before": frames[cursor - 1] if cursor else None,
            f"nearest_{key}_after": frames[cursor] if cursor < len(frames) else None}


def evidence():
    run_dir, = list((OUT / "diagnostic-runs").glob("field*area-return*"))
    launch = json.loads((OUT / "area-launch.json").read_text())
    run = json.loads((run_dir / "run.json").read_text())
    plan = json.loads((OUT / "area-plan.json").read_text())
    markers, budget, heap, uses, measured = [], [], [], [], []
    presents = defaultdict(dict)
    failures = []
    world = None
    with gzip.open(run_dir / "game.log.gz", "rt", encoding="utf-8", errors="replace") as logs:
        for i, line in enumerate(logs, 1):
            if match := re.search(r"debug-area-return: ([\w-]+) (.*)", line):
                fields = values(match[2])
                markers.append({"phase":match[1], "log_line":i, **fields})
            if match := re.search(r"frame step: world clock starts at present (\d+)", line):
                world = {"log_line": i, "present": int(match[1]), "world_us": 0}
            if match := re.search(r"resource-core present-source (submitted|accepted|completed) (.*)", line):
                fields = values(match[2])
                identity = tuple(fields[x] for x in ("frame", "generation", "source", "owner"))
                presents[identity][match[1]] = {"log_line": i, **fields}
            if any(what in line for what in ("resource writer census", "writer-prefix", "descriptor publication prefix could not reach")):
                failures.append({"log_line":i, "line":line.strip()})
            if "resource budget: frame" in line:
                budget.append({"log_line":i, "row":line.strip()})
            if "resource-core: source observations" in line:
                heap.append({"log_line":i, "row":line.strip()})
            if "resource-core texture-table issued" in line or "resource-core native-attachment load-issued" in line:
                uses.append({"log_line":i, "row":line.strip()})
            if match := re.search(r"resource-core (converted-array payload-released|concrete-budget owner) (.*)", line):
                measured.append({"log_line":i, "role":match[1], **values(match[2])})

    depart = [row for row in markers if row["phase"] == "depart"]
    arrive = [row for row in markers if row["phase"] == "arrived"]
    movement = [row for row in markers if row["phase"] in ("movement-start","movement-end","movement-aborted")]
    route_ok = len(depart) == len(arrive) == 2
    if route_ok:
        authored = plan["initial_phases"]
        actual = [depart[0]["area"], arrive[0]["area"], arrive[1]["area"]]
        route_ok = actual == [x["activeArea"] for x in authored]
        route_ok &= [row["entrance"] for row in arrive] == [x["entrance"] for x in authored[1:]]
        route_ok &= [row["destination"] for row in depart] == [x["activeArea"] for x in authored[1:]]
        arrival_distances = [round(math.dist(tuple(map(float, row["player"].split(","))), stage["referencePosition"]), 3)
                             for row, stage in zip(arrive, authored[1:])]
        route_ok &= all(int(a["world_us"]) > int(d["world_us"]) >= 0 for d, a in zip(depart, arrive))
        route_ok &= int(depart[1]["world_us"]) > int(arrive[0]["world_us"])
    else:
        arrival_distances = []

    moving = len(movement) == 2 and [m["phase"] for m in movement] == ["movement-start", "movement-end"]
    moved = None
    if moving:
        coordinates = [tuple(map(float,m["player"].split(","))) for m in movement]
        moved = round(math.dist(coordinates[0][::2], coordinates[1][::2]), 3)
        control = re.search(r"^@\d+ LSTICK (-?\d+) (-?\d+) (\d+)$", plan["control_source"])
        assert control
        authored_stick = [control[1], control[2]]
        moving = (moved > 1 and route_ok and movement[0]["area"] == movement[1]["area"] == arrive[1]["area"] and
                  [movement[0]["lx"], movement[0]["ly"]] == authored_stick and
                  int(movement[0]["milliseconds"]) == 5000 and
                  int(movement[0]["world_us"]) > int(arrive[1]["world_us"]) and
                  int(movement[1]["world_us"]) - int(movement[0]["world_us"]) >= 5000000)

    finished = [phases for phases in presents.values() if set(phases) == {"submitted","accepted","completed"}]
    lifetimes = []
    for step in depart + arrive:
        cut = step["log_line"]
        crossing = [phases for phases in finished
                    if phases["submitted"]["log_line"] <= cut < phases["completed"]["log_line"]]
        before = [phases for phases in finished if phases["completed"]["log_line"] <= cut]
        after = [phases for phases in finished if phases["submitted"]["log_line"] > cut]
        lifetimes.append({"area_event":step, "retained_source_dispositions_crossing_event": crossing[:3],
            "last_completed_before": max(before, key=lambda ph:ph["completed"]["log_line"], default=None),
            "first_submitted_after": min(after, key=lambda ph:ph["submitted"]["log_line"], default=None),
            **join_at(cut, budget, "budget"), **join_at(cut, heap, "registry"), **join_at(cut, uses, "resource_use")})

    pairs = []
    for guest, actual in run.get("paired_capture_ids", {}).items():
        g = int(Path(guest).stem.removeprefix("f"))
        w = int(Path(actual).stem.removeprefix("f"))
        source, presented = run_dir/"shots"/guest, run_dir/"swapchain-captures"/actual
        if w == g + 1 and source.is_file() and presented.is_file():
            pairs.append({"guest_frame":g,"shown_frame":w,"guest":str(source),"shown":str(presented)})
    intervals = []
    if not route_ok and world and depart:
        intervals = [("Initial Field", world["present"], int(depart[0]["present"]))]
        if arrive:
            intervals += [("Kokiri after arrival", int(arrive[0]["present"]), 2**32)]
    if route_ok and world:
        intervals = [
            ("Initial Field", world["present"], int(depart[0]["present"])),
            ("Kokiri after arrival", int(arrive[0]["present"]), int(depart[1]["present"])),
            ("Field after return", int(arrive[1]["present"]), int(movement[-1]["present"])+150 if moving else 2**32),
        ]
    representatives = []
    for label, lo, hi in intervals:
        matches = [row for row in pairs if lo < row["guest_frame"] < hi]
        if matches:
            center = (lo + hi) / 2 if hi < 2**32 else lo + 60
            representatives.append({"area":label, **min(matches,key=lambda row:abs(row["guest_frame"] - center))})
    if representatives:
        tile = Image.new("RGB", (1160, 261 * len(representatives)), "#171717")
        text = ImageDraw.Draw(tile)
        for i, row in enumerate(representatives):
            y = 261*i
            text.text((8,y+5),f"{row['area']}  |  guest {row['guest_frame']} and actual present {row['shown_frame']}", fill="#eeeeee")
            for j, key in enumerate(("guest","shown")):
                im = Image.open(row[key]).convert("RGB")
                im.thumbnail((566,227))
                tile.paste(im,(9 + j*575,y+23))
        path = OUT / "area-presented-pairs.png"
        tile.save(path)
        for row in representatives:
            row.update(guest_sha256=sha256(Path(row["guest"]).read_bytes()).hexdigest(),
                       shown_sha256=sha256(Path(row["shown"]).read_bytes()).hexdigest())

    receipt = {
        "launch": launch, "route_archived_settings": {"stock_game_aa": run["settings"]["AA"], "frames_simulated_until": run["arguments"][-1]},
        "source_restored": launch["protected_state_unchanged"] and launch["frozen_save_unchanged"] and
                           launch["private_input_removed"] and run.get("private_profile_removed",False),
        "initial_world":world, "exact_same_process_area_sequence": route_ok, "game_exit_code":run["exit_code"],
        "writer_lifecycle_markers":failures, "retained_log_sha256":sha256((run_dir/"game.log.gz").read_bytes()).hexdigest(),
        "returned_original_controls":moving,"motion_horizontal_metres":moved,"actual_marks":markers,
        "arrival_position_distances_from_archived_metres":arrival_distances,
        "writer_cuts": [marker for marker in markers if marker["phase"] == "writer-cut"],
        "retained_presentation_and_resource_cuts":lifetimes, "actual_resource_release_examples":measured[:12],
        "chosen_exact_guest_and_displayed_pairs":representatives,
        "time_aligned_owner_summary_scope": "Frame starts and release callbacks are tracked by exact native owner, generation and present. Aggregate registry and budget rows are sampled around each transition. A resource release has no area attribution unless a separate actual selected-owner match exists.",
    }
    output = OUT / "area-evidence.json"
    output.write_text(json.dumps(receipt,indent=2)+"\n",encoding="utf-8")
    print(output, "area switch", route_ok, "returned movement", moving, "moved", moved)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--gameplay", type=Path, default=OUT)
    OUT = parser.parse_args().gameplay.resolve(strict=True)
    if OUT.parent.parent != HERE.parent:
        parser.error("Use a private gameplay leaf")
    evidence()
