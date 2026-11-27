"""Prepare one protected source-to-destination-and-return scenario."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from prepare_area import ARCHIVE, ROUTES, prove_history

PARENT = HERE.with_name("resource-core-hybrid-converted-resident-on-segments")
LEAF = HERE.with_name("resource-core-hybrid-area-return")
parser = ArgumentParser(description=__doc__)
parser.add_argument("--out", type=Path, default=LEAF)
parser.add_argument("--renderer", type=Path, default=PARENT)
parser.add_argument("--renderer-sha")
parser.add_argument("--writer-progress", action="store_true")
args = parser.parse_args()
LEAF = args.out.resolve()
if LEAF.parent != HERE.parent or args.renderer.resolve().parent != HERE.parent:
    parser.error("Use private build leaves")
OUT = LEAF / "gameplay"
OUT.mkdir(parents=True, exist_ok=True)
for name in ("preflight.py", "launch_pair.py", "fg_companion.py", "terminal_report_native_aa.py", "resource-path-game-stage.json"):
    shutil.copyfile(PARENT / "gameplay" / name, OUT / name)

evidence = prove_history()
archive = evidence["current_profile_recipe"]
last = archive["initial_phases"][-1]
frozen = (ROUTES / "field-route.txt").read_text(encoding="utf-8")
stick = re.search(r"^@(\d+) LSTICK (-?\d+) (-?\d+) (\d+)$", frozen, re.MULTILINE)
assert stick and int(stick[4]) >= 5000
config = {
    "DBG_TEST": archive["debug_script"],
    "DBG_RETURN_CONTROL": f"{last['activeArea']} {last['entrance']} 5000 {stick[2]} {stick[3]}",
    "SHOTS": "w1-69:3", "FLIGHT_FRAMES": "24", "FLIGHT_EVERY": "60",
    "PRESENT_SOURCE_TRACE": "ab", "PLACED_IMAGE_TRACE": "0",
}
if args.writer_progress:
    config["WRITER_PREFIX_TRACE"] = "1"
    config["RECORDING_PART_TRACE"] = "1"
text = (PARENT / "gameplay" / "run_native_game_aa.py").read_text(encoding="utf-8")
start = '    settings["PRESENT_SOURCE_TRACE"] = "1"'
assert text.count(start) == 1
text = text.replace(start, '    settings["PRESENT_SOURCE_TRACE"] = "ab" if temporal_case == "area-return" else "1"')
text = text.replace('    settings["PLACED_IMAGE_TRACE"] = "1"',
    '    settings["PLACED_IMAGE_TRACE"] = "0" if temporal_case == "area-return" else "1"')
text = text.replace('r"world clock starts|movement-start|movement-end|',
    'r"debug-area-return:|world clock starts|movement-start|movement-end|')
(OUT / "run_native_game_aa.py").write_text(text, encoding="utf-8")

inputs = {"settings": config, "input_profile_source": archive["input_profile_source"],
          "account_identity_source": archive["account_identity_source"], "entry_menu": archive["entry_menu"],
          "existing_route_sha256": sha256((ROUTES / "field-route.txt").read_bytes()).hexdigest(),
          "control_source": stick[0], "initial_phases": archive["initial_phases"],
          "maximum_game_time_seconds": archive["archived_seconds"]}
if args.renderer_sha:
    inputs["renderer"] = {"leaf":args.renderer.name,"sha256":args.renderer_sha}
assert (ARCHIVE / "entry-menu.txt").is_file()
(OUT / "area-plan.json").write_text(json.dumps(inputs, indent=2) + "\n", encoding="utf-8")

launch = HERE / "launch_area.py"
shutil.copyfile(launch, OUT / launch.name)
for name in ("run_native_game_aa.py", launch.name):
    compile((OUT / name).read_text(encoding="utf-8"), name, "exec")
print(OUT / "area-plan.json")
