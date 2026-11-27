"""Run the independent numeric fixture under the shared GPU lock and retain compact evidence."""
import argparse
import json
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent


def fields(row):
    return dict(item.split("=", 1) for item in row.split() if "=" in item)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=Path)
    args = parser.parse_args()
    native = args.native.resolve(strict=True)
    runner = HERE.parents[1] / "resource-core-hybrid-05-on-06/focused-native/run.py"
    scope = run_path(str(runner), run_name="striped_array_runner")
    scope["run_probe"](native, False, False, False, False)
    evidence_file = native / "run.json"
    proof = json.loads(evidence_file.read_bytes())
    lines = (native / "probe.log").read_text(encoding="utf-8").splitlines()
    preparation = [fields(row) for row in lines if "resource-core converted-array prepared" in row]
    selected = [fields(row) for row in lines if row.startswith("striped-array: selected")]
    samples = {(int(row["nvn"]), int(row["layer"]), int(row["mip"])) for row in selected if row["revision"] == "0"}
    assert samples == {(nvn, l, m) for nvn in (128, 142) for l in (0, 45, 89) for m in (0, 5, 10)}
    assert {(row["nvn"], row["format"]) for row in selected} == {("128", "131"), ("128", "137"), ("142", "138")}
    assert len([row for row in lines if row.startswith("striped-array: queued versions")]) == 3
    assert len([row for row in lines if row.startswith("striped-array: cancellation")]) == 1
    partial = [row for row in preparation if row["converted"] == "11" and row["copied"] == "979"]
    assert {row["nvn_format"] for row in partial} == {"128", "142"}
    assert all(int(row["captured"]) <= 2 * 657920 and int(row["staged"]) <= 657920 for row in partial)
    assert all(int(row["staging_peak"]) <= 8 * 2**20 for row in preparation)
    restores = [row for row in preparation if row["restore"] == "1"]
    assert {row["nvn_format"] for row in restores} == {"128", "142"}
    assert all(row["converted"] == "990" and row["captured"] == "0" for row in restores)
    exact = {(row["scene"], row["ordinal"]): row for row in selected}
    retries = [fields(row) for row in lines if "resource-core cpu-sample conversion-retry" in row]
    assert {exact[row["scene"], row["ordinal"]]["nvn"] for row in retries} == {"128", "142"}
    for row in retries:
        match = exact[row["scene"], row["ordinal"]]
        assert row["preparation"] == "restore"
        assert (row["version"], row["payload"]) == (match["version"], match["payload"])
    proof["striped_arrays"] = {
        "selected": selected,
        "prepared": preparation,
        "retry": retries,
        "cancellation": [row for row in lines if row.startswith("striped-array: cancellation")],
        "retained_queued_versions": [row for row in lines if row.startswith("striped-array: queued versions")],
        "replay": [row for row in lines if row.startswith("striped-array: replay")],
        "host_payload_release": [row for row in lines if row.startswith("striped-array: host payload")],
        "numeric_verdict": next(row for row in lines if row.startswith("striped-array: passed")),
    }
    evidence_file.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    print(proof["striped_arrays"]["numeric_verdict"])


if __name__ == "__main__":
    main()
