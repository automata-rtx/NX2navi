"""Capture verified live source as files, without creating a Git checkout."""
from pathlib import Path
import hashlib, json, subprocess, sys
root = Path.cwd().resolve()
out = Path(__file__).resolve().parent
sys.path.insert(0, str(out.parent))
from runtime_trace_defaults import validate_optional_trace_defaults
store = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
artifact = store / out.name
base = "3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6"

def git(*args):
    return subprocess.check_output(["git", *args], cwd=root)

def digest(data):
    return hashlib.sha256(data).hexdigest()

def paths():
    names = git("ls-files", "-z", "--cached", "--others", "--exclude-standard").split(b"\0")
    names = {n.decode("utf8") for n in names if n}
    names.update(p.relative_to(root).as_posix() for p in (root / "runtime").rglob("*")
                 if p.is_file() and p.suffix in {".h", ".inc"})
    return sorted(names)

assert git("rev-parse", "HEAD").decode().strip() == base
index = git("ls-files", "--stage", "-z")
status = git("status", "--porcelain=v1", "-z", "--untracked-files=all")
changed_recomp = git("diff", base, "--", "recomp", "include")
assert not changed_recomp
selected = paths()
bitmap_inputs = {"runtime/shaders/native_rmw_bitmap.comp", "runtime/native_rmw_bitmap_spv.h"}
if not bitmap_inputs <= set(selected) or any(not (root / path).is_file() for path in bitmap_inputs):
    raise RuntimeError("Confirmed authored bitmap shader and its active generated header are required before capture")
assert artifact.parent.resolve(strict=True) == store
artifact.mkdir(exist_ok=False)
assert artifact.resolve(strict=True) == artifact and not artifact.is_junction()
source = artifact / "worktree-frozen"
source.mkdir()
git_data = artifact / "git"
git_data.mkdir()
(git_data / "staged.patch").write_bytes(git("-c", "core.safecrlf=false", "diff", "--cached", "--binary"))
(git_data / "unstaged.patch").write_bytes(git("-c", "core.safecrlf=false", "diff", "--binary"))
(git_data / "complete.patch").write_bytes(git("-c", "core.safecrlf=false", "diff", "--binary", base))
entries = {}
for name in selected:
    path = root / name
    assert path.resolve().is_relative_to(root) and not path.is_symlink() and not path.is_junction(), name
    assert path.suffix.lower() not in {".key", ".keys", ".nca", ".nsp", ".rom", ".profraw"} and path.name.lower() != "config.local.toml", name
    if not path.is_file():
        entries[name] = None
        continue
    data = path.read_bytes()
    entries[name] = digest(data)
    dest = source / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(data)
for name, expected in entries.items():
    path = root / name
    assert (digest(path.read_bytes()) if path.is_file() else None) == expected, name
assert paths() == selected
assert git("ls-files", "--stage", "-z") == index
assert git("status", "--porcelain=v1", "-z", "--untracked-files=all") == status
assert git("rev-parse", "HEAD").decode().strip() == base
validate_optional_trace_defaults(source / "runtime")
capture = dict(head=base, worktree=str(root), build_files=str(source),
               worktree_paths=entries, worktree_status=status.decode().split("\0")[:-1],
               index_sha256=digest(index),
               patches={p.name:digest(p.read_bytes()) for p in git_data.iterdir()},
               version=(source / "VERSION").read_text().strip())
(out / "live-capture.json").write_text(json.dumps(capture, indent=2) + "\n")
(artifact / "live-capture.json").write_bytes((out / "live-capture.json").read_bytes())
print(f"Captured and reverified {len(entries)} paths at {source}", flush=True)

