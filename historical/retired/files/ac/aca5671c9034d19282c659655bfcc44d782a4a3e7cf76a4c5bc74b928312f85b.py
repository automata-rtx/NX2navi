"""Compose two independently reviewed private insert-only draw observers."""
from difflib import SequenceMatcher, unified_diff
from hashlib import sha256
from pathlib import Path
import json
import sys
import tempfile

build = Path.cwd() / "build"
sys.path.insert(0, str(build))
from diagnostic_overlay_apply import apply_reviewed_patch

digest = lambda data: sha256(data).hexdigest()
frozen = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-ordered-compare-views/worktree-frozen")
source_path = "runtime/vk_exec_draw.c"
departures = {}
original = {}
for input_name in sys.argv[1:3]:
    path = Path(input_name).resolve(strict=True)
    manifest = json.loads((path.parent / "manifest.json").read_bytes())
    assert digest(path.read_bytes()) == manifest.get("patch_sha256", manifest.get(path.name)), path
    files = {name: record for name, record in manifest.items() if name.startswith("runtime/")}
    with tempfile.TemporaryDirectory(prefix="finite-dref-overlay-", dir=build) as temp:
        scratch = Path(temp)
        for name, record in files.items():
            data = (frozen / name).read_bytes()
            assert digest(data) == record.get("before_sha256", record.get("before")), name
            original[name] = data
            item = scratch / name
            item.parent.mkdir(exist_ok=True, parents=True)
            item.write_bytes(data)
        apply_reviewed_patch(scratch, path, files, strict_whitespace=True)
        for name, record in files.items():
            data = (scratch / name).read_bytes()
            assert digest(data) == record.get("after_sha256", record.get("after")), name
            departures.setdefault(name, []).append(data)
out = build / "private-paired-renderer-refusals"
patches, records = [], {}
for name, values in sorted(departures.items()):
    old = original[name].decode().splitlines(True)
    if len(values) == 1:
        new = values[0].decode().splitlines(True)
    else:
        assert name == source_path and len(values) == 2
        insertions = {}
        for variant in values:
            lines = variant.decode().splitlines(True)
            for tag, start, end, lo, hi in SequenceMatcher(None, old, lines).get_opcodes():
                if tag == "equal":
                    continue
                assert start == end and tag == "insert", (tag, start, end)
                insertions.setdefault(start, []).extend(lines[lo:hi])
        new = old.copy()
        for index, inserted in sorted(insertions.items(), reverse=True):
            new[index:index] = inserted
    patches.extend(unified_diff(old, new, f"a/{name}", f"b/{name}"))
    records[name] = dict(original=digest(original[name]), result=digest("".join(new).encode()))
patch = out / "finite-dref-joint.patch"
patch.write_text("".join(patches), encoding="utf-8", newline=chr(10))
packet = dict(patch=patch.name, patch_sha256=digest(patch.read_bytes()), files=records,
    settings={"DIAG_FINITE_DREF_SAMPLER": "1"},
    markers={"comparison_domain_residue": ["comparison domain residue"], "comparison_sampler": ["finite Dref sampler"]})
(out / "finite-dref-joint.json").write_text(json.dumps(packet, indent=2) + chr(10), encoding="utf-8", newline=chr(10))
print(patch, packet["patch_sha256"])