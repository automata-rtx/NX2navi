"""Link the corrected bounded capture over the pinned WIP31 diagnostic."""
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BASE = HERE.parent / "submission-fixture"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
PARENT = "8a7450ce195d6543dca91d958d7584e2be8dd3d0da7c0b139bab9b63368b00c0"
RECEIPT = "ece7aac09b829d760fe722af6c79a195151a869ca52f18d61df7de13f329e309"
INPUT = {
    "submission_fixture.h": "d2c834b5232dc7ac8aebd056c0ab2b52afc4650c7c7bb726bf695eba688a57c7",
    "submission_fixture.inc": "a8ea55715bba53d4e885b67a8b622e028363de1aeb3667386b8262a975a97b26",
    "submission_fixture_digest.inc": "98985ea5c90f929fdde6e80b126aabdc012a4311cc495230c9b461aa35254a1e",
}


def build():
    frozen = json.loads((HERE / "output-freeze.json").read_bytes())
    lanes = {HERE.name: INPUT, "submission-output-next": frozen["sources"]}
    symbols = PREV["SYMBOLS"] | {"vk_texture.c": " T submission_mark_set_apply_locked"}
    PREV["build"](dict(globals(), LANES=lanes, UNITS=set(symbols), SYMBOLS=symbols))


if __name__ == "__main__":
    build()
