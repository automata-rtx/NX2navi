"""Read only the compact stock-size preparation and actual-issued rows from a protected pair."""
import argparse
from collections import Counter
import gzip
from hashlib import file_digest
import json
from pathlib import Path
import re


WORLD = re.compile(r"world clock starts at present (\d+)")
ENCODINGS = {(128, 131), (142, 138)}


def fields(line):
    return dict(re.findall(r"(\w+)=([^\s]+)", line))


def summarize(path):
    prepared, issued, compatibility = [], [], []
    world = None
    with gzip.open(path, "rt", encoding="utf-8", errors="replace") as log:
        for number, line in enumerate(log, 1):
            if marker := WORLD.search(line):
                world = int(marker[1])
            if "resource-core converted-array prepared" in line:
                options = prepared
            elif "cpu-sample issued" in line and "class=converted-astc-stripes " in line:
                options = issued
            elif "converted-layer selected " in line:
                options = compatibility
            else:
                continue
            row = fields(line)
            if tuple(row.get(key) for key in ("width", "height", "layers", "mips")) != ("1365", "1365", "90", "11"):
                continue
            row.update(log_line=number, in_world=world is not None)
            options.append(row)
    actual = {(int(row["nvn_format"]), int(row["format"])) for row in issued if row["in_world"]}
    by_path = Counter(
        (row["nvn_format"], row["format"], row["material"]) for row in issued if row["in_world"])
    rows = {
        "prepared": prepared,
        "world_issued": [
            {"nvn_format": int(nvn), "vk_format": int(fmt), "path": material, "receipts": n}
            for (nvn, fmt, material), n in sorted(by_path.items())
        ],
        "world_source_versions": len({(row["nvn_format"], row["payload"]) for row in issued if row["in_world"]}),
        "world_examples": [
            next(row for row in issued if row["in_world"] and row["nvn_format"] == str(nvn) and row["format"] == str(fmt))
            for nvn, fmt in sorted(actual)
        ],
        "unretained_world_examples": [row for row in compatibility if row["in_world"] and row.get("retained") == "0"],
    }
    with path.open("rb") as file:
        rows["log_gzip_sha256"] = file_digest(file, "sha256").hexdigest()
    return rows, actual == ENCODINGS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gameplay", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    result = {}
    for save in ("field", "kokiri"):
        log, = (args.gameplay / "diagnostic-runs").glob(f"{save}-*/game.log.gz")
        result[save], result[save + "_actual_stock_encodings"] = summarize(log)
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if not all(result[save + "_actual_stock_encodings"] for save in ("field", "kokiri")):
        raise SystemExit("Missing world issued proof for a stock converted array encoding")


if __name__ == "__main__":
    main()
