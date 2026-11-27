"""Verify the candidate source closure and compile settings without running the game."""

import gzip
from hashlib import file_digest
import json
from pathlib import Path
import shutil
import sys
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[1]


def digest(path, opener=open):
    with opener(path, "rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def check(condition, issue):
    if not condition:
        raise ValueError(issue)


def main():
    manifest_path = ROOT / "input-manifest.json"
    manifest = json.loads(manifest_path.read_bytes())
    receipt = json.loads((ROOT / "verified-build.json").read_bytes())
    files = manifest["lane_inputs"]
    dependency_paths = {name for obj in manifest["compile_dependencies"].values() for name in obj}
    check(digest(ROOT / "ocarina.exe") == manifest["sha256"] == receipt["sha256"], "binary digest mismatch")
    check(digest(manifest_path) == receipt["input_manifest_sha256"], "manifest digest mismatch")
    archive = ROOT / "source-overlay.zip"
    check(digest(archive) == receipt["archive_sha256"], "source archive digest mismatch")
    with ZipFile(archive) as bundle:
        for name, expected in files.items():
            archived = bundle.open(name)
            with archived:
                archived_digest = file_digest(archived, "sha256").hexdigest()
            selected = ROOT / "inputs" / name
            check(archived_digest == digest(selected) == digest(ROOT / "lane" / name) == expected and
                  str(selected) in dependency_paths, f"unverified compile dependency {name}")
    units = manifest["compile"]
    check(all(not any("NX2NAVI_REPLAY_PHASES" in arg or "PROFILE" in arg for arg in cmd) for cmd in units.values()),
          "compile commands enabled profiling")
    check("perf.c" not in units, "unexpected profiling runtime replacement")
    check(not (ROOT / "gameplay").exists(), "this build has unexpected gameplay outputs")
    check(digest(ROOT / "link.rsp") == manifest["link_response_sha256"], "link response digest mismatch")
    raw_map = ROOT / "ocarina.map"
    packed = raw_map.with_suffix(".map.gz")
    reclaimed = 0
    if raw_map.is_file() and "--compact" in sys.argv:
        with raw_map.open("rb") as source, gzip.open(packed, "wb", compresslevel=6) as dest:
            shutil.copyfileobj(source, dest)
        check(digest(packed, gzip.open) == manifest["link_map_sha256"] == digest(raw_map), "link map gzip round trip failed")
        if packed.stat().st_size < raw_map.stat().st_size:
            reclaimed = raw_map.stat().st_size - packed.stat().st_size
            raw_map.unlink()
    elif packed.is_file():
        check(digest(packed, gzip.open) == manifest["link_map_sha256"], "compressed link map digest mismatch")
    else:
        check(digest(raw_map) == manifest["link_map_sha256"], "link map digest mismatch")
    result = {
        "verified_executable_sha256": receipt["sha256"], "parent_sha256": receipt["parent_exe_sha256"],
        "sources": files, "rebuilt_translation_units": sorted(units), "profiling_compile_defines": False,
        "game_launch": False, "link_map_compaction_bytes": reclaimed,
    }
    (ROOT / "offline/combined-verification.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, separators=(",", ":")))


if __name__ == "__main__":
    main()
