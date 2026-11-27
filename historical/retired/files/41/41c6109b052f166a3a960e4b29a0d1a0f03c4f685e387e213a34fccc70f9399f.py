"""Check compatibility of the precision capture reader with archived and extended data."""
from pathlib import Path
from tempfile import TemporaryDirectory
import gzip
import runpy


base = Path(__file__).resolve().parent
score = runpy.run_path(str(base / "score_precision.py"))
parent = base.parents[1] / "resource-core-hybrid-player-clean-delta"
route = next((parent / "gameplay/basics").glob("field-*/cadence.bin.gz"))
old_app, old_delivery, _ = score["read_capture"](route)
header = score["CAD"]["HEADER"]
cad4 = score["APP"][b"NX2CAD4\0"]
delivery = score["CAD"]["DELIVERY"]
event = score["EVENT"]
width = len(score["PRECISION"])
with TemporaryDirectory(dir=base) as tmp:
    p = Path(tmp) / "fixture.bin"
    rows = [(*r[:-2], *range(1,width+1), *r[-2:]) for r in old_app[:4]]
    data = (header.pack(b"NX2CAD4\0", len(rows), 1, 0, 1)
            + b"".join(cad4.pack(*r) for r in rows)
            + delivery.pack(*old_delivery[0][:-1], 44)
            + event.pack(rows[0][0], 28, 3, 16, 1))
    p.write_bytes(data)
    apps, hosts, blob = score["read_capture"](p)
    assert apps == rows and hosts[0][-1] == 44 and blob == data
    assert apps[0][20:25] == old_app[0][20:25] and apps[0][25:25+width] == tuple(range(1,width+1))
    p.write_bytes(data[:-1])
    try:
        score["read_capture"](p)
    except ValueError:
        pass
    else:
        raise AssertionError("accepted truncated precision capture")
print("Verified CAD3 compatibility and CAD4 event sizes, field positions, and truncation rejection.")
