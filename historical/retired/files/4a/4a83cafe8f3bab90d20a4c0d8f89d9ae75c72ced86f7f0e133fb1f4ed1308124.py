"""Check actual emitted placed-copy decisions and the guarded Vulkan depth output."""
from argparse import ArgumentParser
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
BASE = HERE.parents[1] / "resource-core-hybrid-placed-opaque/focused-native/run.py"
MODES = {"gpa-disjoint": "1", "gpa-overlap": "2", "gpa-canceled": "3"}


def verify(lines, mode):
    rows, require = SUITE["rows"], SUITE["require"]
    proof, = rows(lines, "focused-gpa-placed: ")
    issued, = rows(lines, "resource-core opaque-origin finite-gpa ")
    carrier, = rows(lines, "focused-gpa: physical-query ")
    decision, = [row for row in rows(lines, "resource-core placed-physical decision ") if row["scene"] == proof["reader"]]
    copied = [row for row in rows(lines, "resource-core transfer-plane issued ") if row["scene"] == proof["reader"]]
    blocked = mode == "gpa-overlap"
    canceled = mode == "gpa-canceled"
    require(proof["mode"] == MODES[mode] and proof["canceled"] == str(int(canceled)) and
            proof["copy_suppressed"] == str(int(blocked)) and bool(copied) == (not blocked),
            "Actual transfer selector did not preserve original disposition and alias safety")
    require(issued["attached"] == "1" and issued["native_ranges"] == "1" and
            int(proof["seed"]) < int(issued["scene"]) < int(proof["reader"]) and
            all(issued[name] == carrier[name] for name in ("scene", "ordinal", "part")) and
            int(carrier["memory"], 16) == int(decision["memory"], 16) and carrier["offset"] == proof["physical_offset"],
            "Original GPA proof and queried image must join the same actual placed VkDeviceMemory")
    if blocked:
        # A settled scoped writer releases the live command pointer. Older driver logs
        # still identify its held footprint and unique original cut.
        part_matches = (issued["part"] in {decision["blocker_part"], decision.get("completed_part")} or
                        ("completed_part" not in decision and decision["blocker_part"] == "0" and
                         decision["blocker_state"] == "3"))
        require(proof["pixels"] == proof["guards"] == "0" and decision["gate"] == "3" and
                decision["blocker_scope"] == "1" and decision["blocker_scene"] == issued["scene"] and
                decision["blocker_ordinal"] == issued["ordinal"] and part_matches,
                "Actual scoped incompatible overlap must stop before an invalid Vulkan image access")
    else:
        copy, = copied
        require(decision["gate"] == "0" and (int(decision["disjoint"]) > 0) == (not canceled) and
                (proof["pixels"], proof["guards"]) == ("16384", "2112") and copy["source_birth"] == proof["source_birth"] and
                copy["domain"] == "pool-native" and copy["format"] == "126" and copy["source_scene"] == proof["seed"],
                "Actual placed version should carry all prior depth pixels after the disjoint or canceled GPA command")
    return {"fixture": proof, "gpa_emission": issued, "physical_slice": carrier, "source_decision": decision, "copies": copied}


def load():
    source = BASE.read_text(encoding="utf-8")
    replacements = {
        "HERE = Path(__file__).resolve().parent": "HERE = TARGET",
        '    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}':
            '''    settings.update(EFFECT_ORIGIN_TRACE="1", PLACED_PHYSICAL_TRACE="1")
    if mode in GPA_MODES:
        settings.update(GPA_PLACED_PROBE=GPA_MODES[mode], GPA_BINDING_TRACE="1", GPA_TWIN="1")
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}''',
        '("focus", "transfer-plane", "placed-image", "native-attachment", "FATAL", "vk: validation")':
            '("focus", "transfer-plane", "placed-image", "native-attachment", "FATAL", "vk: validation",'
            ' "opaque-origin", "placed-physical decision", "gpa-table")',
        "        observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))[\"verify\"](evidence, rows, require, mode)":
            '''        if mode in GPA_MODES:
            observed = verify_placed(evidence, mode)
        else:
            observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)''',
    }
    for old, new in replacements.items():
        assert source.count(old) == 1, old
        source = source.replace(old, new)
    scope = {"__file__": str(BASE), "__name__": "gpa_placed_gpu", "TARGET": HERE,
             "GPA_MODES": MODES, "verify_placed": verify}
    exec(compile(source, str(BASE), "exec"), scope)
    scope["MODES"].update({mode: "waited" for mode in MODES})
    return scope


SUITE = load()

if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=SUITE["MODES"])
    parser.add_argument("label")
    parser.add_argument("--recheck", action="store_true")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if args.recheck:
        attempt = driver / f"run-{args.label}-{args.mode}"
        proof = json.loads((driver / "verified-build.json").read_bytes())
        prior = json.loads((attempt / "run.json").read_bytes())
        check = SUITE["sha"]
        assert prior["verified_driver"] == proof["sha256"] == check(driver / "ocarina.exe")
        assert proof["source_archive_sha256"] == check(driver / "probe-sources.zip")
        assert prior["exit_code"] == 0 and prior["log_sha256"] == check(attempt / "probe.log")
        text = (attempt / "probe.log").read_text(encoding="utf-8", errors="replace")
        checked = {**prior, "observed": verify(text.splitlines(), args.mode), "passed": True, "error": None,
                   "reverified_offline": True, "original_receipt_sha256": check(attempt / "run.json")}
        (attempt / "verified-offline.json").write_text(json.dumps(checked, indent=2) + "\n", encoding="utf-8")
        print(args.mode, proof["sha256"][:8], "verified from the original native output")
    else:
        SUITE["run"](driver, args.mode, args.label)
