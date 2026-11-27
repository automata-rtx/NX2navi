"""Compile exactly three watch-only units and relink the verified c749 checkpoint objects."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
BASE = HERE.parent
WATCH = HERE / "proposal"
OUTPUT = BASE.parent / "resource-core-hybrid-placed-cut"
CHECKPOINT = "c749b9b113717710903f2c6ff7407df07fb3a63cf446c2362e10ff432b4e6753"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def main(syntax, frontier):
    base = BASE.parent / "resource-core-hybrid-canonical-frontier-on-inline" if frontier else BASE
    output = BASE.parent / "resource-core-hybrid-frontier-cut" if frontier else OUTPUT
    watch = HERE / "frontier-proposal" if frontier else WATCH
    checkpoint = "8ef0d12d0bdfb90e189056aaa3c9ac21d662f7ddf6a0df53d6fef7684568ead5" if frontier else CHECKPOINT
    out = HERE / ("frontier-syntax" if frontier else "syntax") if syntax else output
    out.mkdir(exist_ok=True)
    assert not (out / "verified-build.json").exists()
    verified = read(base / "verified-build.json")
    assert verified["sha256"] == checkpoint == digest(base / "ocarina.exe")
    assert digest(base / "input-manifest.json") == verified["input_manifest_sha256"]
    assert digest(base / "source-overlay.zip") == verified["archive_sha256"]
    manifest = read(base / "input-manifest.json")
    composition_path = watch / "composition-manifest.json"
    composition = read(composition_path)
    assert composition["parent_exe_sha256"] == checkpoint
    names = composition["units"]
    recipe = runpy.run_path(str(base / "build_candidate.py"))
    check = recipe["check_hash"]
    check(base / "link.rsp", manifest["link_response_sha256"])
    ordered = recipe["read_response"](base / "link.rsp")
    inherited = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    recipe["check_hashes"]({str(path): inherited[str(path)] for path in ordered})
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    recipe["check_hashes"](manifest["additional_link_inputs"])
    with ZipFile(base / "source-overlay.zip") as archive:
        payloads = {name: archive.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payloads.items()} == manifest["source_overlay"]
    for name, spec in composition["files"].items():
        assert spec["original"] == manifest["effective_source_inputs"][name]
        check(watch / name, spec["sha256"])
        payloads[name] = (watch / name).read_bytes()
    roots = []
    for name, raw in sorted(payloads.items()):
        local = out / "inputs" / name
        recipe["materialize"](local, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(), "external-contents": local.as_posix()})
    overlay = out / "overlay.json"
    write = recipe["write_json"]
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = read(recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](hybrid, names, ordered)
    for name in names:
        template = hybrid["compile"][name]
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = out
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, names, overlay, ordered, env, syntax)
    if syntax:
        write(out / "source-check.json", {"base": checkpoint, "composition_sha256": digest(composition_path), "units": names})
        return
    args = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    binary, link, _, response, libraries = recipe["link_candidate"]({**manifest, "link": args}, ordered, replacements, env)
    assert libraries == manifest["additional_link_inputs"]
    exe = out / "ocarina.exe"
    binary.rename(exe)
    archive = out / "source-overlay.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for name, raw in sorted(payloads.items()):
            bundle.writestr(name, raw)
        for name in ("compose.py", "build_watch.py", "watch.inc", "watch_history.inc"):
            bundle.write(HERE / name, "observer/" + name)
        bundle.write(composition_path, "observer/composition-manifest.json")
    object_hashes = {str(path): digest(path) for path in replacements.values()}
    proof = {"sha256": digest(exe), "artifact_root": str(out), "exe": str(exe), "parent_exe_sha256": checkpoint,
             "base": verified["base"], "head": verified["head"], "variant": out.name,
             "parent_input_manifest_sha256": verified["input_manifest_sha256"], "parent_archive_sha256": verified["archive_sha256"],
             "archive": str(archive), "archive_sha256": digest(archive), "exe_sha256": digest(exe), "diagnostic_only": True}
    write(out / "input-manifest.json", {**proof, "compile": commands, "link": link, "link_response_sha256": digest(response),
          "source_overlay": {name: sha256(raw).hexdigest() for name, raw in sorted(payloads.items())},
          "recompiled_objects": object_hashes,
          "baseline_link_inputs": {str(path): inherited[str(path)] for path in ordered if str(path) not in replacements},
          "composition_sha256": digest(composition_path), "generated_or_external_inputs": manifest["generated_or_external_inputs"],
          "additional_link_inputs": manifest["additional_link_inputs"]})
    proof["input_manifest_sha256"] = digest(out / "input-manifest.json")
    write(out / "verified-build.json", proof)
    write(out / "checkpoint-verification.json", proof)
    print(proof["sha256"])


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--frontier", action="store_true")
    args = parser.parse_args()
    main(args.syntax, args.frontier)
