"""Produce the probe's local shader corpus from verified installed game data."""
import hashlib
import json
from pathlib import Path
import sys

OUT = Path(__file__).resolve().parent
REPO = OUT.parents[1]
source = Path("F:/Games/2X2Navi")
sys.path.insert(0, str(REPO / "tools"))
import shader_census as census

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

inputs = [source / "romfs/index.json", *[source / "exefs" / n for n in ("main", "sdk", "subsdk0", "rtld")]]
before = {str(p): digest(p) for p in inputs}
romfs_index = json.loads(inputs[0].read_text(encoding="utf-8"))
romfs = source / "romfs/romfs.bin"
assert romfs_index["status"] == "pass" and romfs.stat().st_size == romfs_index["romfs_size"]
romfs_mtime = romfs.stat().st_mtime_ns
shaders, rejected = census.inventory(source / "romfs", source / "exefs", everything=False)
# The existing probe uses v121 as its first lookup directory for game 1.1.1.
target = OUT / "build/v121/shaders"
jobs = census.write_shaders(shaders, target, False)
counts = {stage: sum(j["job"]["stage"] == stage for j in jobs.values()) for stage in ("vs", "ps", "cs", "ts", "ms")}
assert all(counts[stage] for stage in ("vs", "ps", "cs")), counts
assert {str(p): digest(p) for p in inputs} == before
assert romfs.stat().st_mtime_ns == romfs_mtime
manifest = dict(game_version="1.1.1", compatibility_lookup_directory=str(target),
                corpus_scope="startup entries from shader package directories plus ExeFS modules",
                input_hashes=before, romfs_sha256_from_verified_index=romfs_index["romfs_sha256"],
                data_files={str(p.relative_to(target)): digest(p) for p in sorted(target.rglob("*")) if p.is_file()},
                stage_totals=counts, invalid_control_candidates=rejected)
(OUT / "probe-census.json").write_text(json.dumps(manifest, indent=2) + "\n")
print("Private probe shader corpus:", counts, "jobs", len(jobs), "rejected", rejected)
