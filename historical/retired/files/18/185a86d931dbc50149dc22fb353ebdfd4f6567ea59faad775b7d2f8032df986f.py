"""Run retained device buffers and final attachment-cut controls under the shared GPU lease."""
import argparse
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
DEVICE = BUILD / "resource-core-hybrid-device-buffer/focused-native"
REFERENCE = BUILD / "resource-core-hybrid-11d/focused-native"
NATIVE = runpy.run_path(str(DEVICE / "verify.py"))


def final_cut(lines, parsed, rows, require):
    cut, = rows(lines, "focused-native-attachment-final-cut: ")
    cross, transfer = parsed["descendants"]
    require(cut["scene"] == cross["scene"] and int(cut["old_version"]) > 0 and
            cut["current_version"] == "0" and cut["image_same"] == cut["view_same"] == "1" and
            cross["phase"] == "completed-load" and transfer["phase"] == "transfer-compat" and
            cross["pixels"] == "1702" and cross["guards"] == "1600",
            "Actual post-selection Vk37 mutation and no changed-view target must preserve checked scissor/exterior")
    later = [row for row in parsed["native_only_loads"] if row["scene"] == cross["scene"]]
    require(later and {row["format"] for row in later} == {"126"} and
            all(row["prior_completed"] == "1" for row in later),
            "Exact completed D32 still admits while the overwritten Vk37 falls back before emission")
    return cut


def main(label, mode):
    path = REFERENCE / "run.py"
    src = path.read_text(encoding="utf-8")
    src = src.replace("from stage import FOCUS, STAGE, RECIPE", "FOCUS, STAGE, RECIPE = SETTINGS")
    assert src.count('wanted in ("3", "4")') == 1
    src = src.replace('wanted in ("3", "4")', 'wanted in ("3", "4", "5")')
    marker = '    if mode in {"c0", "sampler"}:\n        del settings["PROBE_FOCUSED_REGULAR"]'
    src = src.replace(marker, '    settings["TRANSFER_CENSUS"] = "1"\n' + marker, 1)
    marker = '"focused-native-attachment:", "FATAL:"'
    assert src.count(marker) == 1
    src = src.replace(marker, '"focused-native-attachment:", "focused-native-attachment-final-cut:", '
                              '"regular-device ", "device-buffer:", "transfer-census ", "FATAL:"')
    marker = '        else:\n            measured = verify(evidence, mode)\n    except'
    assert src.count(marker) == 1
    src = src.replace(marker, '''        else:
            measured = verify(evidence, mode)
        if mode in {"clear", "cancel-clear"}:
            measured = {"retained_baseline": measured, "device": NATIVE["verify"](evidence, mode == "cancel-clear")}
        elif mode == "mirror":
            measured = {"retained_baseline": measured, "device": NATIVE["verify_mirror"](evidence, measured)}
        elif mode == "physical-final-cut":
            measured["final_cut"] = final_cut(evidence, measured, rows, require)
    except''')
    cleanup = '    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py")'
    src = "\n".join(line for line in src.splitlines() if not line.startswith(cleanup)) + "\n"
    env = {"__name__": "device_native_runner", "__file__": str(path),
           "SETTINGS": (HERE, STAGE, runpy.run_path(str(STAGE / "build_candidate.py"))),
           "NATIVE": NATIVE, "final_cut": final_cut}
    exec(compile(src, str(path), "exec"), env)
    env["ATTACHMENT_ORDER"]["physical-final-cut"] = "5"
    env["run"](label, mode)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("mode", choices=("mirror", "clear", "cancel-clear", "physical-final-cut",
                                         "physical-cross-batch", "ordered-opaque-earlier", "ordered-opaque-later",
                                         "ordered-opaque-unjoined", "attachment", "c0", "sampler"))
    args = parser.parse_args()
    main(args.label, args.mode)
