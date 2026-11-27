"""Verify native frontier controls without admitting any opaque counter from pixels alone."""
from argparse import ArgumentParser
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
FRONTIER = runpy.run_path(str(HERE / "compose_controls.py"))["MODES"]
SUBSTRATE = HERE.parents[1] / "resource-core-hybrid-placed-opaque/focused-native/run.py"


def verify(lines, mode):
    rows, require = SUITE["rows"], SUITE["require"]
    proved, = rows(lines, "focused-placed-frontier: ")
    require(int(proved["mode"]) == FRONTIER[mode] and proved["pixels"] == "16384" and proved["guards"] == "2112",
            "original depth pixels and surrounding guarded output")
    settled = rows(lines, "focused-placed-frontier-effect: ")
    guards = rows(lines, "focused-placed-frontier-guard: ")
    earlier, = [row for row in settled if row["tag"] == "1"]
    require(earlier["complete"] == "1" and earlier["maybe"] == earlier["unhanded"] == "0" and
            earlier["epoch"] == proved["settled_epoch"] and earlier["point"] == proved["settled_point"] and
            int(earlier["part"]) and int(earlier["scene"]) < int(proved["seed"]), "exact prior graphics part completed before full seed")
    require(any(row["tag"] == "1" and row["closed"] == "1" and row["result"] == "0" for row in guards),
            "the actual opaque declaration never reached the closed graphics aggregate")
    position = proved["reader"]
    admitted = [r for r in rows(lines, "resource-core transfer-plane issued ") if r["scene"] == position]
    expected = mode in {"settled", "canceled"}
    require(bool(admitted) == expected, "the exact native frontier and guarded physical copy disagree")
    if expected:
        copy, = admitted
        require(copy["source_birth"] == proved["source_birth"] and copy["format"] == "126" and
                copy["domain"] == "pool-native" and copy["definedness"] == "known", "copy of actual fully seeded native depth plane")
    else:
        require(any(r["scene"] == position and r["result"] == "source-unproved" for r in rows(lines, "resource-core transfer-plane qualification ")),
                "negative must decline the original exact read and still produce the checked compatibility pixels")
    if mode != "settled":
        other, = [row for row in settled if int(row["tag"]) == FRONTIER[mode]]
        second, = [row for row in guards if int(row["tag"]) == FRONTIER[mode]]
        expected_closed = mode == "later"
        require(other["scene"] == proved["superseding"] and second["result"] == "0" and
                int(second["closed"]) == expected_closed, "other exact guard's actual classified fate changed")
        require((other["unhanded"] == "1" and other["complete"] == "0") if mode == "canceled" else other["complete"] == "1",
                "termination must be observed on the actual individual Vulkan part")
        require(bool(int(proved["unresolved"])) == (mode == "unstamped"), "only the unresolved member must block the older closed summary")
    return {"fixture": proved, "parts": settled, "guards": guards, "copy": admitted}


def load():
    source = SUBSTRATE.read_text(encoding="utf-8")
    substitutions = {
        'HERE = Path(__file__).resolve().parent': 'HERE = TARGET',
        '    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}':
            '    if mode in FRONTIER:\n        settings["PLACED_PROBE"] = "waited"\n        settings["PLACED_FRONTIER_PROBE"] = str(FRONTIER[mode])\n'
            '    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}',
        '        observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)':
            '        if mode in FRONTIER:\n            observed = verify_frontier(evidence, mode)\n'
            '        else:\n            observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)',
    }
    for old, new in substitutions.items():
        assert source.count(old) == 1
        source = source.replace(old, new, 1)
    scope = {"__file__": str(SUBSTRATE), "__name__": "placed_frontier_driver", "TARGET": HERE,
             "FRONTIER": FRONTIER, "verify_frontier": verify}
    exec(compile(source, str(SUBSTRATE), "exec"), scope)
    scope["MODES"].update({mode: "waited" for mode in FRONTIER})
    return scope


SUITE = load()

if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=(*SUITE["MODES"], "report"))
    parser.add_argument("label")
    args = parser.parse_args()
    if args.mode == "report":
        SUITE["report"](args.driver.resolve(strict=True), args.label)
    else:
        SUITE["run"](args.driver.resolve(strict=True), args.mode, args.label)
