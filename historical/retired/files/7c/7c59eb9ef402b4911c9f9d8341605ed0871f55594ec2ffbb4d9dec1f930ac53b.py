import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PLAN = json.loads((ROOT / "overlay-inputs.json").read_text())
CHANGES = tuple(PLAN)

def patched(name, original):
    item = PLAN[name]
    assert hashlib.sha256(original).hexdigest() == item["original"], name
    data = (ROOT / item["path"]).read_bytes()
    assert hashlib.sha256(data).hexdigest() == item["patched"], name
    return data
