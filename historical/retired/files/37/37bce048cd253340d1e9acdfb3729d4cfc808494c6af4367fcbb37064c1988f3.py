"""Assemble paired failure-only packets against one verified normal checkpoint."""
import argparse
from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile

build = Path.cwd() / "build"
sys.path.insert(0, str(build))
from diagnostic_overlay_apply import apply_reviewed_patch

private = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
digest = lambda payload: sha256(payload).hexdigest()
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--label", default="Paired canonical mapping and mesh bitmap refusal evidence")
parser.add_argument("base")
parser.add_argument("out")
parser.add_argument("packets", type=Path, nargs="+", help="Reviewed packet JSON, named in application order")
args = parser.parse_args()
base = build / args.base
checked = json.loads((base / "checkpoint-verification.json").read_text(encoding="utf-8"))
assert not checked.get("diagnostic_overlay")
frozen = private / args.base / "worktree-frozen"
assert frozen.is_dir()
out = build / args.out
assert out.parent == build and not out.exists()
out.mkdir()
overlay = out / "archive-overlay"
overlay.mkdir()
all_paths = set()
environment, markers, inputs = {}, {}, []
for manifest in args.packets:
    data = json.loads(manifest.read_text(encoding="utf-8-sig"))
    patch = (manifest.parent / data["patch"]).resolve(strict=True)
    patch_hash = digest(patch.read_bytes())
    assert patch_hash == data["patch_sha256"].lower(), patch
    files = data["files"]
    packet_preimages = {}
    aggregate_preimages = {}
    expected_results = {}
    for path, record in files.items():
        assert Path(path).parts[0] == "runtime" and ".." not in Path(path).parts
        assert Path(path).suffix in {".c", ".h"}, path
        baseline = (frozen / path).read_bytes()
        current = (overlay / path).read_bytes() if path in all_paths else baseline
        expected = record["original"].lower()
        original = current if digest(current) == expected else baseline
        assert digest(original) == expected and b"\r\n" not in original, path
        packet_preimages[path] = original
        aggregate_preimages[path] = current
        expected_results[path] = record["result"].lower()
        if "result_payload" in record:
            # Authenticate the supplier's exact exported bytes before deriving the LF patch result.
            exported = (manifest.parent / record["result_payload"]).read_bytes()
            assert digest(exported) == expected_results[path], path
            expected_results[path] = digest(exported.replace(b"\r\n", b"\n"))
    with tempfile.TemporaryDirectory(prefix="reviewed-terminal-src-", dir=out) as strict:
        scratch = Path(strict)
        for path, body in packet_preimages.items():
            dest = scratch / path
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(body)
        apply_reviewed_patch(scratch, patch, files, strict_whitespace=True)
        for path, expected in expected_results.items():
            assert digest((scratch / path).read_bytes()) == expected, path
    for path in files.keys() - all_paths:
        dest = overlay / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(aggregate_preimages[path])
    apply_reviewed_patch(overlay, patch, files, strict_whitespace=True)
    for path, exact in packet_preimages.items():
        if exact == aggregate_preimages[path]:
            assert digest((overlay / path).read_bytes()) == expected_results[path], path
    all_paths |= files.keys()
    for key, value in data.get("settings", {}).items():
        assert isinstance(value, str) and key not in environment, key
        environment[key] = value
    for name, names in data.get("markers", {}).items():
        assert name not in markers and isinstance(names, list), name
        markers[name] = names
    inputs.append(dict(manifest=str(manifest.resolve()), patch=str(patch), sha256=patch_hash))

records, hunks = {}, []
for path in sorted(all_paths):
    before, after = frozen / path, overlay / path
    a, b = before.read_bytes(), after.read_bytes()
    assert a != b and b"\r\n" not in b, path
    hunks.extend(unified_diff(a.decode().splitlines(True), b.decode().splitlines(True), f"a/{path}", f"b/{path}"))
    records[path] = {"original": digest(a), "result": digest(b), "payload": str(after)}
delta = out / "reviewed.patch"
delta.write_bytes("".join(hunks).encode())
recompile = sorted(path for path in all_paths if path.endswith(".c"))
headers = {path for path in all_paths if path.endswith(".h")}
for path in recompile:
    assert (frozen / path).parent == frozen / "runtime", path
dependencies = {}
if headers:
    # Runtime-only diagnostic headers may appear through shared header paths. Over-include conditional branches.
    include = re.compile(r'^\s*#\s*include\s*["<]([^">]+)[">]', re.M)
    tree = {p.relative_to(frozen).as_posix() for p in (frozen / "runtime").rglob("*") if p.is_file()}
    edges = {}
    for leaf in tree:
        if Path(leaf).suffix not in {".c", ".h", ".inc"}:
            continue
        texts = [(frozen / leaf).read_text(encoding="utf-8", errors="replace")]
        if leaf in all_paths:
            texts.append((overlay / leaf).read_text(encoding="utf-8"))
        edges[leaf] = set()
        for value in {match for body in texts for match in include.findall(body)}:
            for found in ((Path(leaf).parent / value).as_posix(), (Path("runtime") / value).as_posix()):
                if found in tree:
                    edges[leaf].add(found)
    def closure(name):
        seen, pending = set(), [name]
        while pending:
            current = pending.pop()
            if current in seen:
                continue
            seen.add(current)
            pending.extend(edges.get(current, []))
        return seen
    link = (Path(checked["exe"]).parent / "link.rsp").read_text(encoding="utf-8")
    for line in link.splitlines():
        obj = Path(line.strip('"')).name
        if not obj.startswith("rt_") or not obj.endswith(".o"):
            continue
        candidate = "runtime/" + obj[len("rt_"):-len(".o")] + ".c"
        called = closure(candidate) & headers
        if called and candidate not in all_paths:
            dependencies[candidate] = sorted(called)
    assert not (headers - set().union(*(closure(t) for t in recompile + sorted(dependencies)))), headers

spec = dict(label=args.label,
            chain=[dict(directory=args.base, exe_sha256=checked["exe_sha256"],
                        archive_sha256=checked["archive_sha256"])],
            files=records, recompile=sorted(set(recompile)|dependencies.keys()),
            recompile_unchanged=dependencies, patch=delta.name, patch_sha256=digest(delta.read_bytes()),
            private_artifacts=True, packet_inputs=inputs)
(out / "diagnostic.json").write_text(json.dumps(spec, indent=2) + "\n", encoding="utf-8")
for file in ("fg_companion.py", "resource-path-game-stage.json"):
    shutil.copyfile(base / file, out / file)
tools = Path(__file__).resolve().parent
runner = (base / "run_correctness.py").read_text(encoding="utf-8")
has_base_receipts = "        terminal = graphics_terminal(lines, FAILURE_MARKERS)\n" in runner
reporter = base if has_base_receipts else tools
shutil.copyfile(reporter / "terminal_report.py", out / "terminal_report.py")
anchor = '    log = root / "game.log"\n'
assert runner.count(anchor) == 1
runner = runner.replace(anchor, '''    controls = json.loads((OUT / "terminal-controls.json").read_text(encoding="utf-8"))
    assert not (settings.keys() & controls["settings"].keys()), "observation cannot replace stock settings"
    settings.update(controls["settings"])
''' + anchor)
if has_base_receipts:
    a = "        terminal = graphics_terminal(lines, FAILURE_MARKERS)\n"
    runner = runner.replace(a, '        terminal = graphics_terminal(lines, FAILURE_MARKERS | controls["markers"])\n')
else:
    a = "        terminal = graphics_terminal(lines)\n"
    assert runner.count(a) == 1
    runner = runner.replace(a, '        terminal = graphics_terminal(lines, controls["markers"])\n')
    a = "        selected = [line for line in lines if match.search(line)]\n"
    assert runner.count(a) == 1
    runner = runner.replace(a, '''        receipt_lines = {entry["line"] for entries in (terminal or {}).get("failure_receipts", {}).values()
                         for entry in entries}
        selected = [line for i, line in enumerate(lines, 1) if match.search(line) or i in receipt_lines]
''')
a = '        selected = [line for i, line in enumerate(lines, 1) if match.search(line) or i in receipt_lines]\n'
assert runner.count(a) == 1
runner = runner.replace(a, '''        lineage = set((terminal or {}).get("related_writer", ()))
        selected = [line for i, line in enumerate(lines, 1) if match.search(line) or i in receipt_lines or line in lineage]
''')
compile(runner, str(out / "run_correctness.py"), "exec")
(out / "run_correctness.py").write_text(runner, encoding="utf-8", newline="\n")
(out / "terminal-controls.json").write_text(json.dumps(dict(settings=environment, markers=markers), indent=2) + "\n", encoding="utf-8")
print(f"{out.name} {spec['patch_sha256']} changed inputs {len(records)} runtime TUs {len(spec['recompile'])}")

