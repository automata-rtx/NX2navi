"""Apply the finite storage-buffer changes to an exact verified runtime source input."""

from argparse import ArgumentParser
from difflib import SequenceMatcher
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def digest(data):
    return sha256(data).hexdigest()


def transplant(old, updated, parent, name):
    if old == parent:
        return updated
    original = old.decode("utf8").splitlines(keepends=True)
    lane = updated.decode("utf8").splitlines(keepends=True)
    target = parent.decode("utf8")
    opcodes = SequenceMatcher(None, original, lane, autojunk=False).get_opcodes()
    for mode, first, last, new_first, new_last in reversed(opcodes):
        if mode == "equal":
            continue
        replacement = lane[new_first:new_last]
        for before, after in ((3, 3), (3, 0), (0, 3), (1, 1), (1, 0), (0, 1), (0, 0)):
            left, right = max(0, first - before), min(len(original), last + after)
            old_text = "".join(original[left:right])
            if not old_text or target.count(old_text) != 1:
                continue
            new_text = "".join(original[left:first] + replacement + original[last:right])
            target = target.replace(old_text, new_text, 1)
            break
        else:
            raise ValueError(f"Review candidate {name} at original line {first + 1}")
    return target.encode("utf8")


def stage(parent, out):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    manifest_raw = (parent / "input-manifest.json").read_bytes()
    if digest(manifest_raw) != proof["input_manifest_sha256"]:
        raise ValueError("Parent compiler input identity changed")
    manifest = json.loads(manifest_raw)
    bundle = parent / "source-overlay.zip"
    if digest(bundle.read_bytes()) != proof["archive_sha256"]:
        raise ValueError("Parent source archive changed")
    selected = (HERE / "lane/runtime").glob("*")
    output = {}
    with ZipFile(bundle) as archive:
        for current in selected:
            name = f"runtime/{current.name}"
            old = HERE / "baseline" / name
            authored = current.read_bytes().replace(b"\r\n", b"\n")
            if old.is_file():
                pinned = archive.read(name)
                if digest(pinned) != manifest["effective_source_inputs"][name]:
                    raise ValueError(f"Parent pin changed for {name}")
                authored = transplant(old.read_bytes().replace(b"\r\n", b"\n"), authored,
                                      pinned.replace(b"\r\n", b"\n"), name)
            elif name in manifest["effective_source_inputs"]:
                raise ValueError(f"Private include collides with parent {name}")
            output[name] = authored
    for name, data in output.items():
        path = out / name
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_bytes(data)
    result = {"parent_exe_sha256": proof["sha256"], "layout_changes": False,
              "files": {name: {"sha256": digest(data)} for name, data in sorted(output.items())}}
    (out / "composition-manifest.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    stage(args.parent.resolve(strict=True), args.output.resolve())
