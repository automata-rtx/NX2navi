"""Assemble joint writer, placed-copy observations, and the exact native mesh mark."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PHYSICAL = BUILD / "resource-core-hybrid-native-physical-guards-on-segments-buffer-output"
PRODUCER = BUILD / "resource-core-hybrid-native-writer-set"
PARENT_SHA = "9278dd81d80b2a587993485a0df0884a7ced33e760beea71c6925b820019e67c"


def digest(body):
    return sha256(body).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--freeze", action="store_true", help="materialize the pinned provisional build recipe")
    args = parser.parse_args()
    proof = json.loads((PHYSICAL / "verified-build.json").read_bytes())
    base_manifest = (PHYSICAL / "input-manifest.json").read_bytes()
    assert proof["sha256"] == PARENT_SHA and digest(base_manifest) == proof["input_manifest_sha256"]
    base = json.loads(base_manifest)["effective_source_inputs"]

    groups = (
        (HERE / "writer-memory" / "composition-manifest.json", HERE / "writer-memory", "candidate"),
        (PRODUCER / "lane.json", PRODUCER / "lane", "sha256"),
        (HERE / "placed-lifecycle-observer" / "composition-manifest.json", HERE / "placed-lifecycle-observer", "candidate"),
    )
    sources = {}
    origins = {}
    for manifest, directory, key in groups:
        body = manifest.read_bytes()
        review = json.loads(body)
        assert review.get("parent_exe_sha256", PARENT_SHA) == PARENT_SHA
        origins[str(manifest.relative_to(BUILD))] = digest(body)
        for name, record in review["files"].items():
            data = (directory / name).read_bytes()
            assert name not in sources and record.get("parent") == base.get(name) and digest(data) == record[key]
            sources[name] = data
    draw_name = "runtime/vk_exec_draw.c"
    transform = run_path(str(HERE / "compose_writer_footprint.py"))["mesh"]
    sources[draw_name] = transform(sources[draw_name].decode()).encode()
    direct = {Path(name).name for name in sources if name.endswith(".c")}
    private = {name for name in sources if not name.endswith(".c")}
    units = direct | {"vk_gpa.c", "vk_texture.c", "vk_backend.c", "vk_sync.c", "vk_usnap.c"}
    out_runtime = args.output / "runtime"
    out_runtime.mkdir(parents=True, exist_ok=True)
    for name, data in sorted(sources.items()):
        (args.output / name).write_bytes(data)
    manifest = args.output / "composition-manifest.json"
    manifest.write_text(json.dumps({
        "parent_exe_sha256": PARENT_SHA, "inputs": origins,
        "files": {name: {"parent": base.get(name), "candidate": digest(data)}
                  for name, data in sorted(sources.items())},
        "rebuild_units": sorted(units),
    }, indent=2) + "\n", encoding="utf8")
    print(manifest, digest(manifest.read_bytes()))
    if args.freeze:
        wrapper = run_path(str(BUILD / "resource-core-native-fixtures" / "finite_gpa_on_frontier.py"))
        wrapper["stage"](manifest, BUILD / "resource-core-hybrid-native-writer-set-on-physical",
                         "", direct, units, private, PARENT_SHA)


if __name__ == "__main__":
    main()
