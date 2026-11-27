"""Verify real emitted GPA guard attachment and preserved native A/B/remap/cancel outputs."""
from pathlib import Path
import runpy
import sys

HERE = Path(__file__).resolve().parent
RUNNER = HERE.parents[1] / "resource-core-hybrid-buffer-consumer/focused-native/run.py"


def verify(lines, _mode):
    require = SHARED["require"]
    rows = SHARED["rows"]
    proofs = {row["case"]: row for row in rows(lines, "focused-gpa: result=passed ")}
    expected = {
        "one-recording-remap-prior-and-later": ("2", "120"),
        "canceled-after-remap": ("0", "128"),
        "dual-carrier-primary-and-imported-twin": ("2", "120"),
        "complete-separated-footprint": ("57", "284"),
    }
    require(set(proofs) == set(expected) and all((r["writes"], r["guard_bytes"]) == expected[k]
            for k, r in proofs.items()), "all real A/B, canceled and twin guarded native outputs must agree")
    issued = rows(lines, "resource-core gpa-table issued ")
    require(len(issued) == 5, f"expected five actual dispatches using retained descriptors, got {len(issued)}")
    old, successor, canceled, twin, wide = issued
    require(all(int(r["part"]) and int(r["generation"]) and r["opcode"] == "27" and r["bytes"] == "18088000"
                and r["first_size"] == "4" and r["physical_complete"] == "1" for r in issued),
            "actual authored OP27 table descriptor or bounded physical BDA projection absent")
    require(old["scene"] == successor["scene"] and old["part"] == successor["part"] and
            int(old["ordinal"]) < int(successor["ordinal"]) and old["descriptor"] != successor["descriptor"] and
            int(old["generation"]) < int(successor["generation"]),
            "real earlier and later ops in one handed part must bind distinct retained generations")
    require(old["first_address"] == successor["first_address"] == canceled["first_address"] == "0x8000010020"
            and twin["first_address"] != old["first_address"] and
            [r["physical_ranges"] for r in issued] == ["1", "1", "1", "2", "57"],
            "GPU-only generations and actual mirror/imported twin must use exact per-carrier memory locations")
    require(wide["finite_ranges"] == "57" and wide["physical_ranges"] == "57" and
            wide["first_address"] == "0x8000010020", "the actual selected writer must export all 57 separate physical spans")
    attached = rows(lines, "resource-core opaque-origin finite-gpa ")
    key = lambda row: (row.get("scene"), row.get("ordinal"), row.get("part"))
    accepted = {key(row): row for row in attached if row.get("attached") == "1"}
    require(all(key(row) in accepted and row["physical_ranges"] == accepted[key(row)]["native_ranges"]
                for row in (old, successor, canceled, wide)),
            "each actual compatibility-VPage OP27 must attach its own complete physical guard")
    require(key(twin) not in accepted, "canonical/twin writer must not be counted as compatibility-window admission")
    selected = {key(row): row for row in rows(lines, "focused-gpa: physical-query ")}
    pa, pb, pc = (selected[key(row)] for row in (old, successor, canceled))
    require(pa["memory"] == pb["memory"] == pc["memory"] and
            int(pb["offset"]) - int(pa["offset"]) == 65536 and pa["offset"] == pc["offset"],
            "physical proof must hold A/B while original commands really target same logical words")
    return {"guarded_native_outputs": proofs, "actual_original_dispatches": issued,
            "attached_original_physical_guards": attached, "actual_allocation_queries": list(selected.values())}


def main():
    global SHARED
    source = RUNNER.read_text(encoding="utf-8")
    replacements = {
        "HERE = Path(__file__).resolve().parent": "HERE = TARGET",
        '"PROBE_FINITE_BUFFER": mode': '"PROBE_GPA_EFFECT_SCOPE": "1", "GPA_BINDING_TRACE": "1", "GPA_TWIN": "1", "EFFECT_ORIGIN_TRACE": "1"',
        '("regular-device", "regular-buffer retire", "finite-buffer:", "held-rgba8", "vk: validation", "FATAL:")':
            '("gpa-table", "opaque-origin", "focused-gpa", "FAILED", "vk: validation", "FATAL:")',
    }
    for old, new in replacements.items():
        assert source.count(old) == 1
        source = source.replace(old, new)
    SHARED = {"__name__": "native_immutable_gpa_runner", "__file__": str(RUNNER), "TARGET": HERE}
    exec(compile(source, str(RUNNER), "exec"), SHARED)
    SHARED["verify"] = verify
    SHARED["run"](HERE / ("driver-" + sys.argv[1]), "gpa-effect-scope", sys.argv[2] if len(sys.argv) > 2 else "initial")


if __name__ == "__main__":
    main()

