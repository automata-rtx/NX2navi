"""Run actual shared allocation pressure and the retained GPU regressions."""
import argparse
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
DEVICE = BUILD / "resource-core-hybrid-device-buffer-on-11d/focused-native"
ASSIGN = runpy.run_path(str(BUILD / "resource-core-native-fixtures/run_patch_probe.py"))["budget_assertions"]


def verify_budget(lines, rows, require):
    values = ASSIGN(lines)
    events = rows(lines, "resource-core concrete-budget owner ")
    by_role = {}
    for role in ("gpa-host", "gpa-table", "gpa-zero", "gpa-scratch", "zero-buffer", "sink-buffer", "sampled-standin", "tone-map"):
        reports = [row for row in events if row["role"] == role]
        phases = {row["phase"] for row in reports if int(row["bytes"]) > 0}
        require({"materialized", "released"} <= phases, f"Actual capacity lifecycle missing for {role}: {phases}")
        if role == "tone-map":
            require("pending" in phases, "Actual old tone-map owner was not deferred while the replacement survived")
        by_role[role] = reports
    return {"guarded_pressure": values, "actual_owner_events": by_role}


def main(label, mode):
    path = DEVICE / "run.py"
    src = path.read_text(encoding="utf-8-sig")
    mark = "    src = src.replace(marker, '    settings[\"TRANSFER_CENSUS\"] = \"1\"\\n' + marker, 1)"
    assert src.count(mark) == 1
    src = src.replace(mark, mark + '''
    src = src.replace(marker, """    settings["CONCRETE_BUDGET_TRACE"] = "1"
    if mode == "budget":
        del settings["PROBE_FOCUSED_REGULAR"]
        settings["PROBE_BUDGET_OWNERS"] = "1"
""" + marker, 1)
''')
    mark = '"regular-device ", "device-buffer:", "transfer-census ", "FATAL:"'
    assert src.count(mark) == 1
    src = src.replace(mark, '"regular-device ", "device-buffer:", "transfer-census ", '
                            '"concrete-budget ", "focused-budget:", "focused-budget-gpa:", "FATAL:"')
    mark = '        else:\n            measured = verify(evidence, mode)\n        if mode in'
    assert src.count(mark) == 1
    src = src.replace(mark, '''        elif mode == "budget":
            measured = verify_budget(evidence, rows, require)
        else:
            measured = verify(evidence, mode)
        if mode in''')
    assert src.count('"NATIVE": NATIVE, "final_cut": final_cut}') == 1
    src = src.replace('"NATIVE": NATIVE, "final_cut": final_cut}', '"NATIVE": NATIVE, "final_cut": final_cut, "verify_budget": verify_budget}')
    env = {"__file__": str(HERE / "run.py"), "__name__": "budget_native_runner", "verify_budget": verify_budget}
    exec(compile(src, str(path), "exec"), env)
    env["main"](label, mode)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("mode", choices=("budget", "mirror", "clear", "cancel-clear", "physical-final-cut", "c0", "sampler"))
    args = parser.parse_args()
    main(args.label, args.mode)
