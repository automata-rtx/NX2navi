"""Summarize one completed address-index Field capture without launching anything."""
import gzip
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
BASE = HERE.parent / "texture-reuse"
summarize = runpy.run_path(str(BASE / "score_field.py"))["summarize"]
fields = ("address_callbacks", "address_reused", "source_reads", "source_leases_reused",
          "address_events", "address_visits", "shared_choices", "address_ns")


def address_work(log, frames):
    rows = []
    for line in log:
        if "resource-core reuse totals" not in line:
            continue
        row = {key: int(value) for key,value in re.findall(r"(\w+)=(\d+)", line)}
        if frames[0] <= row["frame"] <= frames[1]:
            rows.append(row)
    if len(rows) < 2:
        raise ValueError("No complete movement reporting window")
    for a,b in zip(rows,rows[1:]):
        if b["frame"] <= a["frame"] or any(b[k] < a[k] for k in fields):
            raise ValueError("Reuse totals changed discontinuously")
    out = {k: rows[-1][k]-rows[0][k] for k in fields}
    assert out["address_visits"] <= out["address_events"] and out["shared_choices"] <= out["address_reused"]
    out["frames"] = [rows[0]["frame"],rows[-1]["frame"]]
    return out


if __name__ == "__main__":
    manifest = json.loads((HERE / "build.json").read_bytes())
    folder = HERE.parent / "runs" / ("diagnostic-replay-prebuild-address-" + manifest["sha256"][:10] + "-01") / "nx-field"
    row = summarize(folder)
    assert row["exe"] == manifest["sha256"]
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        row["address_work"] = address_work(log, row["frames"])
    base = json.loads((HERE.parent / "runs/diagnostic-replay-prebuild-texture-b04bcb81db-01/nx-field/reuse-comparison.json").read_bytes())
    assert all(row[k] == base["candidate"][k] for k in ("route","save"))
    del row["path"]["waypoints"]
    row["comparison"] = {k: {field: base[k][field] for field in ("exe","delivered","work_per_delivery")}
                         for k in ("parent","candidate")}
    path = folder / "address-comparison.json"
    path.write_text(json.dumps(row, indent=2))
    print(path)
