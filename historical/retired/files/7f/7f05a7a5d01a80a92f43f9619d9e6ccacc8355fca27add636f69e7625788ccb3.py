"""Reapply the verified bound-buffer delta after the finite physical GPA footprint."""
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
FOOTPRINT = HERE.parent / "resource-core-hybrid-finite-gpa-footprint"
PARENT_SHA = "011d4401f241e43216b9b2d6e027be34d690bd168048d1fa87c3b2dd4ddba0f9"
GPA_SHA = "68f69401bc053ed05a8f4792f415accae5c5281c18ee1ab573e092eee26ef462"


def load(path):
    return json.loads(path.read_bytes())


def main():
    proof = load(FOOTPRINT / "verified-build.json")
    prior = load(HERE.parent / "resource-core-hybrid-finite-gpa-on-mirror" / "verified-build.json")
    assert proof["sha256"] == PARENT_SHA and proof["parent_exe_sha256"] == prior["sha256"] == GPA_SHA
    previous_script = HERE / "compose_on_gpa.py"
    script = previous_script.read_text(encoding="utf-8")
    old_lineage = 'proof["parent_exe_sha256"] == old_pin["sha256"]'
    assert script.count(old_lineage) == 1
    script = script.replace(old_lineage, 'proof["parent_exe_sha256"] == PRIOR["sha256"] and PRIOR["parent_exe_sha256"] == old_pin["sha256"]')
    scope = {"__file__": str(previous_script), "__name__": "bound_footprint_compose", "PRIOR": prior}
    exec(compile(script, str(previous_script), "exec"), scope)
    out = HERE / "bound-on-011d"
    scope.update(PARENT=FOOTPRINT, PIN=PARENT_SHA, OUT=out)
    _, _, _, outputs, native = scope["stage"]()
    out.mkdir(exist_ok=True)
    for member, raw in outputs.items():
        target = out / member
        target.parent.mkdir(exist_ok=True, parents=True)
        if target.exists():
            assert target.read_bytes() == raw, target
        else:
            target.write_bytes(raw)
    delta = {name: {"sha256": sha256(raw).hexdigest()} for name, raw in sorted(outputs.items())}
    (out / "composition-manifest.json").write_text(json.dumps({"parent_exe_sha256": PARENT_SHA,
        "layout_changes": False, "files": delta}, indent=2) + "\n", encoding="utf-8")
    (out / "native-equivalence.json").write_text(json.dumps({"actual_old_private_driver": native,
        "production_parent": PARENT_SHA, "independent_unchanged_bind": "bind_finite_gpa"}, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
