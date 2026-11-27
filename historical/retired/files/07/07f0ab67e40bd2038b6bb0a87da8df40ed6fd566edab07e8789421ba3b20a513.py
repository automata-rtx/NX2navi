"""Run and verify the private native array fixture during an exclusive GPU lease."""
import argparse
from json import dumps, loads
from pathlib import Path
from runpy import run_path

HERE = Path(__file__).resolve().parent


def fields(row):
    return dict(part.split("=", 1) for part in row.split() if "=" in part)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--control", action="store_true")
    args = parser.parse_args()
    leaf = args.fixture.resolve(strict=True)
    legacy_runner = HERE.parents[1] / "resource-core-hybrid-05-on-06/focused-native/run.py"
    runner = run_path(str(legacy_runner), run_name="converted_array_runner")
    runner["run_probe"](leaf, args.control, False, False, False)
    proof = loads((leaf / "run.json").read_bytes())
    rows = proof["receipts"]
    if args.control:
        assert any("parent-control passed pixels=" in row for row in rows)
        assert not any("class=converted-astc-array" in row for row in rows)
        return

    acquired = {(f["scene"], f["ordinal"]): f for row in rows if row.startswith("focused-astc-material: encoding=")
                for f in [fields(row)]}
    assert {(item["layer"], item["mip"]) for item in acquired.values()} == {
        (str(layer), str(mip)) for layer in range(4) for mip in range(2)}
    assert {item["format"] for item in acquired.values()} == {"131", "132", "137", "138"}
    retries = [fields(row) for row in rows if "cpu-sample conversion-retry" in row]
    verified = set()
    for retry in retries:
        selected = acquired[(retry["scene"], retry["ordinal"])]
        assert all(selected[key] == retry[key] for key in ("version", "payload"))
        verified.add((selected["encoding"], retry["preparation"]))
    assert verified == {(encoding, path) for encoding in ("unorm", "srgb") for path in ("upload", "restore")}
    assert sum("externally-canceled " in row and "report-untouched=1" in row for row in rows) == 1
    assert any("prior-target-after-external-cancel" in row for row in rows)
    assert any("native-converted-array passed pixels=" in row for row in rows)
    assert any("class=converted-astc-array" in row for row in rows)
    proof["array_gates"] = {"passed": True, "exact_retry_acquisitions": retries, "gpu_planes": len(acquired)}
    (leaf / "run.json").write_text(dumps(proof, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
