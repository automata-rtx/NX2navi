"""Compose proven 9e89 branches and the lightweight cadence recorder."""

from collections import defaultdict
from hashlib import sha256
import json
import re
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
BASE = BUILD / "resource-core-hybrid-player-replay-costs/inputs/runtime"
LANES = (
    BUILD / "resource-core-hybrid-player-cadence/lane/runtime",
    BUILD / "resource-core-hybrid-player-descriptor-cadence/lane/runtime",
    BUILD / "resource-core-hybrid-field-named-worker-restore/lane/runtime",
)


def digest(data):
    return sha256(data).hexdigest()


def main():
    out = ROOT / "lane/runtime"
    out.mkdir(parents=True, exist_ok=True)
    sources = defaultdict(list)
    for lane in LANES:
        for path in lane.glob("*"):
            if not path.is_file() or path.suffix not in (".c", ".h", ".inc"):
                continue
            sources[path.name].append(path)
    receipt = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "offline") as scratch:
        files = [Path(scratch) / f"input-{i}" for i in range(3)]
        for name, paths in sorted(sources.items()):
            base = BASE / name
            combined = paths[0].read_bytes()
            for path in paths[1:]:
                layers = [combined, base.read_bytes(), path.read_bytes()]
                for file, data in zip(files, layers):
                    file.write_bytes(data.replace(b"\r\n", b"\n"))
                result = subprocess.run(["git", "merge-file", "-p", *map(str, files)], capture_output=True)
                if result.returncode and name == "texture_table_draw.inc":
                    conflict = re.compile(rb"^<<<<<<<[^\n]*\n(.*?)^=======\n(.*?)^>>>>>>>[^\n]*\n", re.M | re.S)
                    pieces = list(conflict.finditer(result.stdout))
                    if len(pieces) == 1 and b"prefix_install_at" in pieces[0][1] and b"named_prefix_full_plans" in pieces[0][2]:
                        combined = conflict.sub(lambda item: item[1] + item[2], result.stdout)
                        continue
                if result.returncode:
                    (ROOT / "offline" / f"conflict-{name}").write_bytes(result.stdout + result.stderr)
                    raise ValueError(f"overlapping source edits in {name}")
                combined = result.stdout
            if name == "vk_exec.c":
                old = b'named_mode = setting && !strcmp(setting, "2") ? 2 : setting && !strcmp(setting, "1");'
                assert combined.count(old) == 1
                combined = combined.replace(old, b'named_mode = !setting || !strcmp(setting, "1") ? 1 : !strcmp(setting, "2") ? 2 : 0;')
            (out / name).write_bytes(combined)
            receipt[name] = {"inputs": {str(p.relative_to(BUILD)): digest(p.read_bytes()) for p in paths},
                             "combined_sha256": digest(combined)}
    inventory = {"files": [f"runtime/{name}" for name in sorted(sources)], "layout_changes": False}
    (ROOT / "lane.json").write_text(json.dumps(inventory, indent=2) + "\n", encoding="utf-8")
    (ROOT / "offline/composition.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"Composed {len(receipt)} runtime files from three frozen lanes.")


if __name__ == "__main__":
    main()
