"""Archive and relink the exact published 43768105 build without older build roots."""
import argparse
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
SHA = "43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31"
PACK = HERE / "inputs.zip"
RECEIPT = HERE / "handoff.json"


def digest(path):
    with Path(path).open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def require(ok, reason):
    if not ok:
        raise RuntimeError(str(reason))


def json_read(path):
    return json.loads(Path(path).read_bytes())


def json_write(path, data):
    Path(path).write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def collect():
    require(not PACK.exists() and not RECEIPT.exists(), "A handoff archive already exists")
    original = json_read(STAGE / "verified-build.json")
    manifest = json_read(STAGE / "input-manifest.json")
    require(original["sha256"] == manifest["sha256"] == digest(STAGE / "ocarina.exe") == SHA, "Wrong executable")
    require(original["input_manifest_sha256"] == digest(STAGE / "input-manifest.json"), "Wrong source manifest")
    require(original["archive_sha256"] == digest(STAGE / "source-overlay.zip"), "Wrong source overlay")
    response = STAGE / "link.rsp"
    require(manifest["link_response_sha256"] == digest(response), "Wrong linker response")
    link_inputs = {Path(k): v for k,v in (manifest["baseline_link_inputs"] | manifest["recompiled_objects"]).items()}
    objects = [Path(line.strip().removeprefix('"').removesuffix('"')) for line in response.read_text().splitlines()]
    require(len(objects) == len(set(objects)) == 736, "Unexpected final link input count")
    members = {}
    with ZipFile(PACK, "x", compression=ZIP_DEFLATED, compresslevel=4, allowZip64=True) as zip_file:
        def add(name, path, expected):
            require(name not in members and digest(path) == expected, f"Unverified archive input {path}")
            zip_file.write(path, name)
            members[name] = {"sha256":expected, "bytes":path.stat().st_size, "original":str(path)}

        order = []
        for i, obj in enumerate(objects):
            name = f"objects/{i:04d}/{obj.name}"
            add(name,obj,link_inputs[obj])
            order.append(name)
        for name, expected in sorted(manifest["effective_source_inputs"].items()):
            override = STAGE / "inputs" / name
            source = override if name in manifest["source_overlay"] else STAGE / "baseline-67b09af3" / name
            add(f"source/{name}", source, expected)
        for i, (path, expected) in enumerate(sorted(manifest["generated_or_external_inputs"].items())):
            actual = Path(path)
            add(f"generated/{i:03d}/{actual.name}", actual,expected)
        for name in ("input-manifest.json", "verified-build.json", "link.rsp", "baseline-link-check.json", "lane.json"):
            origin = STAGE / name
            add(f"provenance/{name}", origin, digest(origin))
    toolchain = manifest["toolchain"] | manifest["additional_link_inputs"]
    json_write(RECEIPT, {"published_sha256":SHA, "source_manifest_sha256":original["input_manifest_sha256"],
        "pack_sha256":digest(PACK), "pack_bytes":PACK.stat().st_size, "members":members,
        "objects_in_link_order":order, "link_command":manifest["link"], "external_toolchain":toolchain,
        "link_libraries":list(manifest["additional_link_inputs"])})
    print(f"Packed {len(order)} final link objects and {len(manifest['effective_source_inputs'])} effective sources in {PACK.stat().st_size:,} bytes")


def check_archive(archive, entries):
    require(set(archive.namelist()) == entries.keys() and len(archive.namelist()) == len(entries), "Unexpected ZIP entries")
    for name,item in entries.items():
        with archive.open(name) as source:
            require(archive.getinfo(name).file_size == item["bytes"] and
                    file_digest(source,"sha256").hexdigest() == item["sha256"], name)


def relink(destination):
    closure = json_read(RECEIPT)
    require(closure["published_sha256"] == SHA and digest(PACK) == closure["pack_sha256"], "Handoff identity changed")
    require(destination.is_relative_to(HERE) and not destination.exists(), "Select a new folder within the handoff")
    for tool, expected in closure["external_toolchain"].items():
        require(digest(tool) == expected, f"Toolchain input drifted: {tool}")
    entries = closure["members"]
    with ZipFile(PACK) as archive:
        check_archive(archive, entries)
        destination.mkdir()
        objects = []
        for name in closure["objects_in_link_order"]:
            posix = PurePosixPath(name)
            require(posix.parts[0] == "objects" and len(posix.parts) == 3 and posix.parts[1].isdigit(), name)
            out = destination / Path(*posix.parts)
            out.parent.mkdir(parents=True)
            with archive.open(name) as source, out.open("xb") as target:
                target.write(source.read())
            require(digest(out) == entries[name]["sha256"], out)
            objects.append(out)
    response = destination / "link.rsp"
    response.write_text("".join(f'"{path.as_posix()}"\n' for path in objects), encoding="utf-8")
    output = destination / "ocarina.exe"
    command = []
    for i, arg in enumerate(closure["link_command"]):
        if arg.startswith("-Wl,-Map,"):
            continue
        if i and closure["link_command"][i-1] == "-o":
            arg = str(output)
        if arg.startswith("@"):
            arg = "@" + str(response)
        command.append(arg)
    tool_bin = Path(command[0]).parent
    env = dict(os.environ, PATH=str(tool_bin) + os.pathsep + os.environ.get("PATH", ""))
    trace = destination / "link-trace.log"
    with trace.open("wb") as log:
        subprocess.run(command, cwd=destination, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    read_paths = {Path(line.strip()).resolve() for line in trace.read_text(encoding="utf-8").splitlines() if line.strip()}
    expected_paths = {p.resolve() for p in objects} | {Path(p).resolve() for p in closure["link_libraries"]}
    require(read_paths == expected_paths, "Unexpected inputs in relocated link trace")
    result = digest(output)
    json_write(HERE / "relink-verification.json", {"published_sha256":SHA,"relinked_sha256":result,
         "byte_identical":result == SHA,"verified_archive_members":len(entries),"link_trace_inputs":len(read_paths),
         "pack_sha256":closure["pack_sha256"], "scratch":str(destination),"game_launches":0})
    require(result == SHA, f"Relink differed: {result}")
    print(f"Relinked {len(objects)} relocated objects byte-identically: {result}")


def extract_source(destination, with_delta):
    require(destination.is_relative_to(HERE) and not destination.exists(), "Select a new folder within the handoff")
    closure = json_read(RECEIPT)
    require(closure["published_sha256"] == SHA and digest(PACK) == closure["pack_sha256"], "Handoff identity changed")
    entries = closure["members"]
    replacement = {}
    if with_delta:
        compressed = HERE / "98111164-delta.zip"
        keep = json_read(HERE / "98111164-preservation.json")
        require(digest(compressed) == keep["verified_delta_sha256"], "Experimental delta changed")
        with ZipFile(compressed) as delta:
            manifest = json.loads(delta.read("delta.json"))
            require(manifest["base_sha256"] == SHA and manifest["candidate_sha256"] == keep["candidate_sha256"],
                    "Experimental delta ancestry changed")
            for name, expected in manifest["files"].items():
                key = f"source/{name}"
                require(key in entries and entries[key]["sha256"] == manifest["base_source_sha256"][name], name)
                data = delta.read(name)
                require(sha256(data).hexdigest() == expected,name)
                replacement[key] = data
    with ZipFile(PACK) as archive:
        for name, item in entries.items():
            if not name.startswith(("source/","generated/")):
                continue
            relative = PurePosixPath(name)
            require(not relative.is_absolute() and ".." not in relative.parts, name)
            data = replacement.get(name)
            if data is None:
                data = archive.read(name)
                require(sha256(data).hexdigest() == item["sha256"],name)
            output = destination / Path(*relative.parts)
            output.parent.mkdir(parents=True,exist_ok=True)
            with output.open("xb") as f:
                f.write(data)
    print(f"Verified editable source materialized at {destination}")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("operation", choices=("collect","relink","extract-source"))
    cli.add_argument("--scratch",type=Path)
    cli.add_argument("--with-delta",action="store_true")
    args = cli.parse_args()
    if args.operation == "collect":
        collect()
    elif args.operation == "relink":
        relink((args.scratch or HERE/"verified-relink-scratch").resolve())
    else:
        default = "materialized-98111164" if args.with_delta else "materialized-43768105"
        extract_source((args.scratch or HERE/default).resolve(),args.with_delta)


if __name__ == "__main__":
    main()
