"""Reuse the exact device derivative with an added real allocation pressure control."""
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
DEVICE = BUILD / "resource-core-hybrid-device-buffer-on-11d/focused-native"
BUDGET = BUILD / "resource-core-hybrid-budget/focused-native"


def main():
    path = DEVICE / "build.py"
    src = path.read_text(encoding="utf-8")
    old = '    return device["augment"](out, original, put, replace, payloads)'
    assert src.count(old) == 1
    src = src.replace(old, '''    observations = device["augment"](out, original, put, replace, payloads)
    budget = runpy.run_path(str(BUDGET / "build.py"))
    observations.update(budget["augment"](out, original, put, replace, payloads))
    return observations''')
    old = '    exec(compile(src, str(path), "exec"), env)\n    env["stage"]'
    assert src.count(old) == 1
    src = src.replace(old, '''    exec(compile(src, str(path), "exec"), env)
    env["UNITS"].update(("resource_core_budget.c", "vk_gpa.c", "vk_tonemap.c"))
    env["stage"]''')
    old = 'DEVICE / "prepare.py", DEVICE / "verify.py", CUT / "fixture.py", CUT / "final-cut-probe.inc")'
    assert src.count(old) == 1
    src = src.replace(old, old[:-1] + ', BUDGET / "probe.inc", BUDGET / "build.py")')
    old = '"CUT": CUT, "augment": augment'
    assert src.count(old) == 1
    src = src.replace(old, '"CUT": CUT, "BUDGET": BUDGET, "augment": augment')
    env = {"__file__": str(HERE / "build.py"), "__name__": "budget_native",
           "BUDGET": BUDGET}
    exec(compile(src, str(path), "exec"), env)
    env["main"]()


if __name__ == "__main__":
    main()
