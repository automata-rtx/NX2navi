"""Prove that the actual mixed writer is complete only when all direct destinations are known."""
from argparse import ArgumentParser
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PURE = BUILD / "resource-core-hybrid-native-physical-guards-on-transfer/focused-native/run_placed.py"
TOOLS = runpy.run_path(str(PURE))
JOINT = {"joint-disjoint": 1, "joint-overlap": 2, "joint-canceled": 3, "joint-unknown": 4}
ORDINARY = {"direct-disjoint": 1, "direct-overlap": 2, "indirect-disjoint": 3, "indirect-overlap": 4}


def verify_ordinary(lines, name):
    rows, require = TOOLS["SUITE"]["rows"], TOOLS["SUITE"]["require"]
    fixture, = rows(lines, "focused-plain-placed: ")
    mode = ORDINARY[name]
    blocked = mode % 2 == 0
    indirect = mode >= 3
    writer_rows = [row for row in rows(lines, "resource-core opaque-origin writer-set ")
                   if int(fixture["seed"]) < int(row["scene"]) < int(fixture["reader"])]
    require(len(writer_rows) == 1, f"Expected one ordinary physical writer in the test scene; found {len(writer_rows)}")
    writer = writer_rows[0]
    scratch = [row for row in rows(lines, "resource-core opaque-origin writer-scratch ")
               if (row["scene"], row["part"]) == (writer["scene"], writer["part"]) and row["bytes"] == "12"]
    decision, = [row for row in rows(lines, "resource-core placed-physical decision ") if row["scene"] == fixture["reader"]]
    copied = [row for row in rows(lines, "resource-core transfer-plane issued ") if row["scene"] == fixture["reader"]]
    require(fixture["mode"] == str(mode) and fixture["copy_suppressed"] == str(int(blocked)),
            "The actual original D32 copy selector did not report the expected overlap")
    require(writer["attached"] == "1" and writer["opcode"] == ("45" if indirect else "27") and
            writer["gpa_ranges"] == "0" and writer.get("scratch", str(len(scratch))) == str(int(indirect)) and
            writer["buffers"] == "2" and int(writer["native_ranges"]) >= 2 + indirect,
            "The actual descriptor destinations and indirect C0 copy did not join one complete physical scope")
    if blocked:
        require(not copied and decision["gate"] == "3" and decision["blocker_scope"] == "1" and
                (decision["blocker_scene"], decision["blocker_ordinal"]) == (writer["scene"], writer["ordinal"]) and
                writer["part"] in {decision["blocker_part"], decision["completed_part"]},
                "The actual overlapping ordinary write must block the selected optimal-image read")
    else:
        copy, = copied
        require(decision["gate"] == "0" and int(decision["disjoint"]) > 0 and
                copy["domain"] == "pool-native" and copy["source_birth"] == fixture["source_birth"] and
                (fixture["pixels"], fixture["guards"]) == ("16384", "2112"),
                "The disjoint physical scope must preserve all guarded D32 pixels on the actual emitted copy")
    return {"fixture": fixture, "writer": writer, "scratch": scratch, "decision": decision, "copies": copied}


def verify(lines, name):
    if name in ORDINARY:
        return verify_ordinary(lines, name)
    if name not in JOINT:
        return TOOLS["verify"](lines, name)
    rows, require = TOOLS["SUITE"]["rows"], TOOLS["SUITE"]["require"]
    fixture, = rows(lines, "focused-joint-placed: ")
    mode = JOINT[name]
    unknown = mode == 4
    canceled = mode == 3
    blocked = mode == 2 or unknown
    decision, = [row for row in rows(lines, "resource-core placed-physical decision ") if row["scene"] == fixture["reader"]]
    cut = lambda row: int(fixture["seed"]) < int(row["scene"]) < int(fixture["reader"])
    scopes = [row for row in rows(lines, "resource-core opaque-origin writer-set ") if cut(row)]
    if unknown and not scopes:
        emitted, = [row for row in rows(lines, "resource-core opaque-origin unresolved ") if cut(row)]
        require(emitted["reason"] == "ordered-settlement-refused" and emitted["marked"] == "1" and
                emitted["completed"] == "1" and emitted["gpa_ranges"] == "0",
                "The incomplete original write inventory should remain a settled unresolved guard")
        emitted = {**emitted, "attached": "0", "state": "missing-original-inventory"}
    else:
        emitted, = scopes
    copy = [row for row in rows(lines, "resource-core transfer-plane issued ") if row["scene"] == fixture["reader"]]
    lifecycle, = [row for row in rows(lines, "resource-core placed-lifecycle copy ")
                  if row["scene"] == fixture["reader"] and row["birth"] == fixture["source_birth"]]
    require(fixture["mode"] == str(mode) and fixture["canceled"] == str(int(canceled)) and
            fixture["copy_suppressed"] == str(int(blocked)) and bool(copy) != blocked,
            "Actual original copy did not respect the mixed writer disposition")
    require(emitted["opcode"] == "27" and int(emitted["part"]) > 0 and emitted["images"] == "0" and
            emitted["attached"] == str(int(not unknown)) and
            (emitted["state"] in {"missing-original-inventory", "selected-storage-buffer", "inventory-or-helper"} if unknown else
             emitted["state"] == "recorded" and emitted["buffers"] == "2" and int(emitted["native_ranges"]) >= 3),
            "Exact GPA, direct imported and direct device storage did not settle as one complete issued scope")
    require(lifecycle["shape"] == "1" and lifecycle["version"] == decision["version"] and
            int(lifecycle["version"]) > 0 and lifecycle["prior_scene"] == fixture["seed"],
            "Placed-copy lookup did not verify the actual previous native birth and version")
    if blocked:
        require(decision["gate"] == "3" and decision["blocker_scope"] == str(int(not unknown)) and
                decision["blocker_scene"] == emitted["scene"] and decision["blocker_ordinal"] == emitted["ordinal"] and
                (unknown or emitted["part"] in {decision["blocker_part"], decision["completed_part"]}) and
                (fixture["pixels"], fixture["guards"]) == ("0", "0"),
                "The actual logical origin must stop native selection for an overlap or an incomplete physical set")
    else:
        output, = copy
        require(decision["gate"] == "0" and (int(decision["disjoint"]) > 0) == (not canceled) and
                (fixture["pixels"], fixture["guards"]) == ("16384", "2112") and
                output["domain"] == "pool-native" and output["format"] == "126" and
                output["source_birth"] == fixture["source_birth"] and output["source_scene"] == fixture["seed"],
                "The actual placed copy did not preserve numeric source texels and unrelated guards")
    return {"fixture": fixture, "writer": emitted, "lifecycle": lifecycle, "decision": decision, "copies": copy}


def load(ordinary=False):
    base = TOOLS["BASE"]
    text = base.read_text(encoding="utf8")
    edits = (
        ("HERE = Path(__file__).resolve().parent", "HERE = TARGET"),
        ('    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}',
         '    settings.update(EFFECT_ORIGIN_TRACE="1", PLACED_PHYSICAL_TRACE="1", PLACED_LIFECYCLE_TRACE="1")\n'
         '    if mode in NATIVE_MODES:\n'
         '        settings.update(GPA_PLACED_PROBE=NATIVE_MODES[mode], GPA_BINDING_TRACE="1", GPA_TWIN="1")\n'
         '    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}'),
        ('("focus", "transfer-plane", "placed-image", "native-attachment", "FATAL", "vk: validation")',
         '("focus", "transfer-plane", "placed-image", "placed-lifecycle", "native-attachment", "FATAL",'
         ' "vk: validation", "opaque-origin", "placed-physical decision", "gpa-table")'),
        ('        observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)',
         '        if mode in NATIVE_MODES:\n'
         '            observed = verify_placed(evidence, mode)\n'
         '        else:\n'
         '            observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)'),
    )
    for old, new in edits:
        assert text.count(old) == 1
        text = text.replace(old, new)
    if ordinary:
        old = '''            result = subprocess.run([str(exe), "--profile", str(profile), "--probe-vkexec"], cwd=output, env=env,
                                    stdout=stream, stderr=subprocess.STDOUT, timeout=45)'''
        new = '''            with protected_launch([str(exe), "--profile", str(profile), "--probe-vkexec"],
                                  cwd=output, env=env, stdout=stream) as result:
                result.wait(timeout=45)'''
        assert text.count(old) == 1
        text = text.replace(old, new)
        old = '"settings": settings, "observed": observed,'
        assert text.count(old) == 1
        text = text.replace(old, '"settings": settings, "isolated_desktop": result.test_desktop, "observed": observed,')
    controls = ORDINARY if ordinary else JOINT
    modes = {**TOOLS["MODES"], **{name: str(mode + 3) for name, mode in controls.items()}}
    context = {"__file__": str(base), "__name__": "joint_native_suite", "TARGET": HERE,
               "NATIVE_MODES": modes, "verify_placed": verify}
    if ordinary:
        desktop = runpy.run_path(str(BUILD.parent / "tools/protected_harness/isolated_desktop.py"))
        context["protected_launch"] = desktop["launch"]
    exec(compile(text, str(base), "exec"), context)
    if ordinary:
        context["MODES"].clear()
        context["MODES"].update({mode: "waited" for mode in ORDINARY})
    else:
        context["MODES"].update({mode: "waited" for mode in modes})
    return context


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode")
    parser.add_argument("label")
    parser.add_argument("--recheck", action="store_true")
    parser.add_argument("--ordinary-fixture", action="store_true")
    args = parser.parse_args()
    suite = load(args.ordinary_fixture)
    if args.mode not in {*suite["MODES"], "report"}:
        parser.error(f"Unknown mode {args.mode!r}. Choose from {', '.join(suite['MODES'])}.")
    driver = args.driver.resolve(strict=True)
    if args.mode == "report":
        suite["report"](driver, args.label)
    elif args.recheck:
        attempt = driver / f"run-{args.label}-{args.mode}"
        check = suite["sha"]
        pin = suite["read"](driver / "verified-build.json")
        receipt = attempt / "run.json"
        previous = receipt.read_bytes()
        old = json.loads(previous)
        assert old["verified_driver"] == pin["sha256"] == check(driver / "ocarina.exe")
        assert pin["source_archive_sha256"] == check(driver / "probe-sources.zip")
        assert old["exit_code"] == 0 and old["log_sha256"] == check(attempt / "probe.log")
        checked = verify((attempt / "probe.log").read_text(encoding="utf8", errors="replace").splitlines(), args.mode)
        original = attempt / "run-first-verifier.json"
        assert not original.exists()
        original.write_bytes(previous)
        report = {**old, "observed": checked, "passed": True, "error": None,
                  "reverified_offline": True, "original_receipt_sha256": check(original)}
        receipt.write_text(json.dumps(report, indent=2) + "\n", encoding="utf8")
        print(args.mode, pin["sha256"][:8], "verified from the original native output")
    else:
        suite["run"](driver, args.mode, args.label)
