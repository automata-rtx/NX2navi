"""Build the guarded device-buffer and raw CPU projection probe on a verified checkpoint."""
import argparse
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
shared = runpy.run_path(str(BUILD / "resource-core-native-fixtures/build_patch_probe.py"))
prepare = runpy.run_path(str(HERE / "prepare.py"))


VERTEX_BIND_WITH_CONDITION = True


def augment(out, original, put, one, payloads):
    name = "focused_compute_probe.inc"
    put(name, prepare["compose"](original(name), one))
    return {"source_control": "mapped indirect arguments and two coherent 12-byte reports"}


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("parent", type=Path)
    ap.add_argument("assembly", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    shared["build"](args.parent, args.assembly, args.output, Path(__file__))

