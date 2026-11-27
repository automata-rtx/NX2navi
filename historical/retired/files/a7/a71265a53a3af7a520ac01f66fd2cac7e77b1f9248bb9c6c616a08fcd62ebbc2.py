"""Extract the concrete startup transfer operands from the accepted mirror pair."""
from hashlib import file_digest
import gzip
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
PAIR = HERE.parent / "resource-core-hybrid-finite-mirror-ordered/gameplay"
EXE = "56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def field(line):
    return dict(item.split("=", 1) for item in line.split() if "=" in item)


def capture(path):
    rows, names = [], {}
    receipt = json.loads((path.parent / "run.json").read_bytes())
    assert receipt["executable_sha256"] == EXE and receipt["exit_code"] == 0 and receipt["world_loaded"]
    with gzip.open(path, "rt", encoding="utf-8", errors="replace") as log:
        for number, line in enumerate(log, 1):
            if "transfer-census" not in line or not (" copy=b2t " in line or " copy=t2b " in line):
                continue
            tokens = field(line)
            if " emitted " in line:
                rows.append({"line": number, **tokens})
            else:
                key = (tokens["copy"], tokens["world"])
                names[key] = int(tokens["originals"])
    assert names == {("b2t", "0"): 1409, ("b2t", "1"): 0, ("t2b", "0"): 2, ("t2b", "1"): 0}
    expected_b2t = {("38","32","32","32","131072"), ("9","1920","1080","1","2073600")}
    assert {(row["dst_format"],row["dst_w"],row["dst_h"],row["dst_nz"],row["buffer_envelope"])
            for row in rows if row["copy"] == "b2t" and row["src_direct_import"] == "1"} == expected_b2t
    assert {(row["src_format"],row["src_w"],row["src_h"],row["src_nz"],row["buffer_envelope"])
            for row in rows if row["copy"] == "t2b" and row["dst_direct_import"] == "1"} == {
                ("43","1920","1080","1","8294400")}
    return {"validated_executable": EXE, "log": path.relative_to(PAIR).as_posix(), "compressed_sha256": digest(path),
            "totals": {f"{copy}_world{world}": count for (copy, world), count in names.items()}, "emitted": rows}


if __name__ == "__main__":
    result = {}
    for scene in ("field", "kokiri"):
        log, = (PAIR / "diagnostic-runs").glob(f"{scene}-*/game.log.gz")
        result[scene] = capture(log)
    (HERE / "startup-receipts.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
