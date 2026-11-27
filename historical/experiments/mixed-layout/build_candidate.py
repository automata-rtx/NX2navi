"""Build a verified WIP27 child from the exact tested mixed-layout sources."""
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
shared = runpy.run_path(str(MATCH / "submission-fixture/build_candidate.py"))


if __name__ == "__main__":
    inputs = json.loads((HERE / "source-freeze.json").read_bytes())
    shared["build"](dict(HERE=HERE, BASE=shared["BASE"], PARENT=shared["PARENT"],
                         RECEIPT=shared["RECEIPT"], PREV=shared["PREV"],
                         LANES={HERE.name: inputs["sources"]}, UNITS=set(inputs["units"]), SYMBOLS={}))
