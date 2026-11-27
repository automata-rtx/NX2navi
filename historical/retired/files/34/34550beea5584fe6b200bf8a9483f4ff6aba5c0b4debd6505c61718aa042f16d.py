"""Run one previously linked private functional derivative under the shared GPU lease."""

from pathlib import Path
import argparse
import json
import runpy
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
REFERENCE = BUILD / "resource-core-hybrid-11c/focused-native"


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one pinned fixture runner anchor: {old[:120]}")
    return source.replace(old, new, 1)


def budget_assertions(lines):
    row, = [dict(item.split("=", 1) for item in line.split("focused-budget: ", 1)[1].split())
            for line in lines if "focused-budget: " in line]
    if any(int(row[k]) <= 0 for k in ("gpa_cpu", "gpa_gpu", "dummy_buffer_bytes", "dummy_image_bytes")):
        raise ValueError("The probe did not join actual shared CPU/GPU allocation owners")
    if any(row[k] != "1" for k in ("reuse_same", "resize_denied", "resize_recovered", "destroyed")):
        raise ValueError("The actual allocation pressure or lifecycle control did not complete")
    return row


def run(driver, label, mode, check_only=False):
    driver = driver.resolve(strict=True)
    if driver.name != "driver":
        raise ValueError("Use the exact pinned driver leaf")
    proof = json.loads((driver / "verified-build.json").read_bytes())
    checkpoint = BUILD / "resource-core-hybrid-11c"
    parent = json.loads((checkpoint / "verified-build.json").read_bytes())
    if proof["pinned_candidate_sha256"] != parent["sha256"]:
        raise ValueError("The functional derivative belongs to a different parent")
    branch = "budget" if mode == "budget" else "device-buffer"
    expected_root = BUILD / ("resource-core-hybrid-" + branch) / "focused-native"
    if not driver.is_relative_to(expected_root.resolve(strict=True)):
        raise ValueError("Requested mode and stage-owned driver do not match")
    verifier = runpy.run_path(str(expected_root / "verify.py")) if branch == "device-buffer" else {}
    source = (REFERENCE / "run.py").read_text(encoding="utf-8")
    old = "from stage import FOCUS, STAGE, RECIPE"
    source = one(source, old, "FOCUS, STAGE, RECIPE = SETTINGS")
    marker = '    if mode == "mirror":\n        settings.update'
    source = one(source, marker, """    if mode == "budget":
        del settings["PROBE_FOCUSED_REGULAR"]
        settings["PROBE_BUDGET_OWNERS"] = "1"
""" + marker)
    marker = '"focused-attachment-order:", "FATAL:"'
    source = one(source, marker, marker.replace('"FATAL:"', '"FATAL:", "regular-device ", "device-buffer:", "focused-budget:", "focused-budget-gpa:"'))
    start = source.index('        if mode in {"c0", "sampler"}:\n            measured = verify_regression')
    end = source.index('    except (KeyError, ValueError)', start)
    source = source[:start] + """        if mode == "budget":
            measured = BUDGET_VERIFY(evidence)
        else:
            preliminary = verify_mirror(evidence) if mode == "mirror" else verify_plane(evidence, mode)
            measured = {"retained_baseline": preliminary, "functional": (
                DEVICE_VERIFY["verify_mirror"](evidence, preliminary) if mode == "mirror" else
                DEVICE_VERIFY["verify"](evidence, mode == "cancel-clear"))}
""" + source[end:]
    marker = '        "verified_driver": proof["sha256"], "verified_candidate": proof["pinned_candidate_sha256"],'
    source = one(source, marker, marker + '\n        "functional_graft_sha256": proof["functional_graft_sha256"],')
    source = one(source, '"--stage-end", STAGE.name.removeprefix("resource-core-hybrid-")', '"--stage-end", FUNCTIONAL_STAGE')
    source = one(source, "    require(not error, f\"{error}. Native regular-buffer receipts",
                 "    require(not error, f\"{error}. Native functional receipts")
    recipe = runpy.run_path(str(checkpoint / "build_candidate.py"))
    entry = {"__name__": "functional_native_runner", "__file__": str(REFERENCE / "run.py"),
             "SETTINGS": (driver.parent, checkpoint, recipe), "FUNCTIONAL_STAGE": branch,
             "BUDGET_VERIFY": budget_assertions, "DEVICE_VERIFY": verifier}
    exec(compile(source, str(REFERENCE / "run.py"), "exec"), entry)
    if check_only:
        recipe["check_hash"](driver / "ocarina.exe", proof["sha256"])
        recipe["check_hash"](driver / "probe-sources.zip", proof["source_archive_sha256"])
        print(f"Verified prepared {branch} native runner on {proof['sha256']}")
    else:
        entry["run"](label, mode)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("driver", type=Path)
    ap.add_argument("label")
    ap.add_argument("mode", choices=("budget", "clear", "cancel-clear", "mirror"))
    ap.add_argument("--check-only", action="store_true")
    args = ap.parse_args()
    run(args.driver, args.label, args.mode, args.check_only)

