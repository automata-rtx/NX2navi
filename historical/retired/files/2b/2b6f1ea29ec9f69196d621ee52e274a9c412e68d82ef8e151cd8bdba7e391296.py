
"""Verify and reconstruct the stage 04 runtime source independently of the donor checkout."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile


OUT = Path(__file__).resolve().parent
STAGE = OUT.parent
REPO = STAGE.parents[1]
BASE = "3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6"
EXECUTABLE = "d9321d3a8360a7db60120a3a082442f212ee3b4930be077a8536b4219aea41dc"
MANIFEST_SHA = "b09896c94ae5d9a9294cdbac2134855469ba858fba6c28fe3cd42a96320057ba"
OVERLAY_SHA = "b542cf507d66f98b387a3c4cfa168ad21aa84f580ace7cfb56ae7119154dec3a"
ARCHIVED = Path(os.environ["TEMP"]) / "nx2-gameplay-audit/sampled-corpus/archived-input"
ARTIFACT = OUT / "runtime.patch"
NAME_MAP = OUT / "runtime-source-map.json"


def digest(data):
    return sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def write(root, name, data):
    target = root / name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)


def git(*arguments, cwd=REPO):
    return subprocess.check_output(["git", *arguments], cwd=cwd)


def pinned_runtime():
    raw = (STAGE / "input-manifest.json").read_bytes()
    require(digest(raw) == MANIFEST_SHA, "Expected the verified stage-04 source manifest")
    manifest = json.loads(raw)
    require(manifest["base"] == BASE and manifest["sha256"] == EXECUTABLE, "Candidate lineage differs")
    receipt = json.loads((STAGE / "verified-build.json").read_bytes())
    require(receipt["exe_sha256"] == EXECUTABLE and receipt["input_manifest_sha256"] == MANIFEST_SHA and
            receipt["archive_sha256"] == OVERLAY_SHA, "Verified identity receipt differs")
    archive = STAGE / "source-overlay.zip"
    require(digest(archive.read_bytes()) == OVERLAY_SHA, "Source overlay archive differs")
    overrides = manifest["source_overlay"]
    archived = manifest["archived_source_inputs"]
    inventories = {**archived, **overrides}
    require(inventories == manifest["effective_source_inputs"], "Complete input-name map differs")
    require(all(PurePosixPath(name).as_posix() == name and not PurePosixPath(name).is_absolute() and
                ".." not in PurePosixPath(name).parts for name in inventories), "Unsafe name in source map")
    require(len({name.casefold() for name in inventories}) == len(inventories), "Case-folded source collision")
    with ZipFile(archive) as overlay:
        require(set(overlay.namelist()) == set(overrides) | {"input-manifest.json", "lane.json", "build_candidate.py"},
                "Unexplained cumulative archive member")
        require(overlay.read("input-manifest.json") == raw, "Archive records a different manifest")
        for name, expected in archived.items():
            require(digest((ARCHIVED / name).read_bytes()) == expected, f"Archived input differs: {name}")
        data = {name: overlay.read(name) if name in overrides else (ARCHIVED / name).read_bytes()
                for name, value in inventories.items() if name.startswith("runtime/")}
    require(all(digest(value) == inventories[name] for name, value in data.items()), "Effective runtime input differs")
    return data, overrides


def git_runtime():
    listing = git("ls-tree", "-rz", BASE, "--", "runtime")
    files = {}
    for entry in listing.split(b"\0"):
        if not entry:
            continue
        head, path = entry.split(b"\t", 1)
        mode, object_kind, blob = head.split()
        require(object_kind == b"blob", f"Unexpected nonblob runtime entry: {path!r}")
        files[path.decode()] = blob

    data = {}
    with subprocess.Popen(["git", "cat-file", "--batch"], cwd=REPO,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as reader:
        for name, blob in files.items():
            reader.stdin.write(blob + b"\n")
            reader.stdin.flush()
            returned, kind, size = reader.stdout.readline().split()
            require(returned == blob and kind == b"blob", f"Git base file differs: {name}")
            data[name] = reader.stdout.read(int(size))
            require(reader.stdout.read(1) == b"\n", f"Truncated Git base file: {name}")
        reader.stdin.close()
        require(reader.wait() == 0, "Unable to read the complete base runtime from Git")
    return data


def line_endings(data):
    lines = data.split(b"\n")
    crlf = [i for i, line in enumerate(lines[:-1]) if line.endswith(b"\r")]
    if not crlf:
        return data, None
    lf = [i for i, line in enumerate(lines[:-1]) if not line.endswith(b"\r")]
    mode, indices = ("crlf-except", lf) if len(lf) < len(crlf) else ("lf-except", crlf)
    return data.replace(b"\r\n", b"\n"), {"mode": mode, "exceptions": indices}


def restore_endings(data, rule):
    if not rule:
        return data
    lines = data.split(b"\n")
    exceptions = set(rule["exceptions"])
    crlf_mode = rule["mode"] == "crlf-except"
    return b"\n".join(line + (b"\r" if (i in exceptions) != crlf_mode else b"") if i + 1 < len(lines)
                      else line for i, line in enumerate(lines))


def make_patch(target, original, candidate, name_map):
    before, after = target / "before", target / "after"
    before.mkdir()
    after.mkdir()
    changes = {}
    marker = b"NX2NAVI_" + b"GENERATED_FROM_GAME_CODE"
    for name, new in sorted(candidate.items()):
        old = original.get(name)
        if old == new:
            continue
        require(b"\0" not in new and marker not in new and not name.endswith("_spv.h") and b"\0" not in (old or b""),
                f"Patch would include a binary or generated file: {name}")
        normalized, rule = line_endings(new)
        if old is not None:
            require(b"\r\n" not in old, f"Git source preimage has unexpected line endings: {name}")
        if old != normalized:
            require(PurePosixPath(name).suffix in (".c", ".h", ".inc", ".cpp"),
                    f"Patch would include an unexpected file type: {name}")
            if old is not None:
                write(before, name, old)
            write(after, name, normalized)
        changes[name] = {"base_sha256": digest(old) if old is not None else None,
                         "runtime_sha256": digest(new), "endings": rule}
    name_map["patch_entries"] = changes
    result = subprocess.run(["git", "-c", "core.autocrlf=false", "diff", "--no-index", "--no-ext-diff", "--no-renames",
                             "--src-prefix=a/", "--dst-prefix=b/", "--", "before", "after"],
                            cwd=target, stdout=subprocess.PIPE, check=False)
    require(result.returncode == 1, "Expected a nonempty source-only patch")
    patch = []
    for line in result.stdout.splitlines(keepends=True):
        if line.startswith((b"diff --git ", b"--- ", b"+++ ")):
            for side in (b"a/", b"b/"):
                for folder in (b"before/", b"after/"):
                    line = line.replace(side + folder, side)
        patch.append(line)
    return b"".join(patch)


def apply_exact(target, original, name_map, patch_path):
    target = target.resolve()
    patch_path = patch_path.resolve()
    patches = name_map["patch_entries"]
    for name, data in original.items():
        write(target, name, data)
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(target.parent))
    for mode in ("--check", "--apply"):
        subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", "--whitespace=nowarn", mode, str(patch_path)],
                       cwd=target, env=env, check=True)
    for name, entry in patches.items():
        path = target / name
        raw = restore_endings(path.read_bytes(), entry["endings"])
        if entry["endings"]:
            path.write_bytes(raw)
        require(digest(raw) == entry["runtime_sha256"], f"Reconstructed changed source differs: {name}")
    obtained = {path.relative_to(target).as_posix(): digest(path.read_bytes())
                for path in (target / "runtime").rglob("*") if path.is_file()}
    require(obtained == name_map["runtime_sha256"], "Reconstructed full runtime inventory differs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--materialize", type=Path, help="write the exact runtime under a new or empty directory")
    args = parser.parse_args()
    candidate, overlay = pinned_runtime()
    base = git_runtime()
    require(base.keys() <= candidate.keys(), "Candidate omits a runtime path from the Git base")
    mapping = {"git_base": BASE, "candidate_sha256": EXECUTABLE, "overlay_sha256": OVERLAY_SHA,
               "input_manifest_sha256": MANIFEST_SHA,
               "runtime_sha256": {name: digest(data) for name, data in sorted(candidate.items())},
               "name_origin": {name: "stage-04 cumulative archive" if name in overlay else "pinned archived source"
                               for name in sorted(candidate)}}
    with TemporaryDirectory(prefix="verify-source-", dir=OUT) as directory:
        temp = Path(directory)
        patch = make_patch(temp, base, candidate, mapping)
        patch_file = temp / "runtime.patch"
        patch_file.write_bytes(patch)
        mapping["patch_sha256"] = digest(patch)
        verification = temp / "trial"
        verification.mkdir()
        apply_exact(verification, base, mapping, patch_file)
        if args.materialize:
            requested = args.materialize.resolve()
            requested.mkdir(parents=True, exist_ok=True)
            require(not any(requested.iterdir()), f"Output directory is not empty: {requested}")
            apply_exact(requested, base, mapping, patch_file)
        ARTIFACT.write_bytes(patch)
        NAME_MAP.write_text(json.dumps(mapping, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"Verified {len(candidate)} exact runtime files from Git base {BASE[:8]}.")
    print(f"Changed or added paths including exact line-ending restoration: {len(mapping['patch_entries'])}.")
    print(f"Source patch SHA-256 {mapping['patch_sha256']}.")


if __name__ == "__main__":
    main()

