"""Syntax check the array provider with inherited, verified compile and link inputs."""
import argparse
from hashlib import sha256
from json import loads
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def digest(data):
    return sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("composition", type=Path)
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    composition = args.composition.resolve(strict=True)
    proof = loads((parent / "verified-build.json").read_bytes())
    manifest_bytes = (parent / "input-manifest.json").read_bytes()
    assert digest(manifest_bytes) == proof["input_manifest_sha256"]
    manifest = loads(manifest_bytes)
    archive = parent / "source-overlay.zip"
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    with ZipFile(archive) as bundle:
        payload = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: digest(raw) for name, raw in payload.items()} == manifest["source_overlay"]
    spec_bytes = (composition / "composition-manifest.json").read_bytes()
    spec = loads(spec_bytes)
    units = spec["rebuild_units"]
    for name, pins in spec["files"].items():
        assert manifest["effective_source_inputs"].get(name) == pins.get("parent"), name
        payload[name] = (composition / name).read_bytes()
        assert digest(payload[name]) == pins["candidate"], name

    recipe = run_path(str(parent / "build_candidate.py"), run_name="converted_array_source_check")
    local = composition / "syntax"
    local.mkdir(exist_ok=True)
    roots = []
    for name, raw in sorted(payload.items()):
        path = local / "inputs" / name
        recipe["materialize"](path, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(),
                      "external-contents": path.as_posix()})
    mapping = local / "overlay.json"
    recipe["write_json"](mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    base = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    ordered = recipe["read_response"](parent / "link.rsp")
    recipe["stage_compile_templates"](base, units, ordered)
    for name in units:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        template = base["compile"][name]
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = local
    commands, _ = recipe["compile_units"](base, units, mapping, ordered, recipe["link_environment"](base), True)
    recipe["write_json"](composition / "source-check.json", {
        "parent": proof["sha256"], "composition": digest(spec_bytes), "syntax": commands,
    })


if __name__ == "__main__":
    main()
