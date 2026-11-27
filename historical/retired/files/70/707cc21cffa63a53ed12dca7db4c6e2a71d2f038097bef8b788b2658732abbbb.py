"""Build the protected area-return diagnostic from one verified debug-code override."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy
import subprocess
import sys
from zipfile import ZIP_DEFLATED, ZipFile

HERE = Path(__file__).resolve().parent
BASE = HERE.with_name("resource-core-hybrid-converted-resident-on-segments")
OUT = HERE.with_name("resource-core-hybrid-area-return")
EXPECTED = "0645592ed40deb7d856f5a67c3a0fb09829c6d7157fb625447c5d092d330ec69"
UNIT = "debug_tools.c"
MEMBER = f"runtime/{UNIT}"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def load(path):
    return json.loads(path.read_bytes())


def build(writer_progress=False):
    verified = load(BASE / "verified-build.json")
    manifest = load(BASE / "input-manifest.json")
    assert digest(BASE / "ocarina.exe") == verified["sha256"] == manifest["sha256"] == EXPECTED
    assert digest(BASE / "input-manifest.json") == verified["input_manifest_sha256"]
    assert digest(BASE / "source-overlay.zip") == verified["archive_sha256"]
    if (OUT / "verified-build.json").exists():
        raise RuntimeError("Area-return derivative already verified")
    compose = [sys.executable, "-B", str(HERE / "compose_area_controls.py"), str(BASE)]
    if writer_progress:
        compose.append("--writer-progress")
    subprocess.run(compose, check=True)
    lane = HERE / "area-controls"
    extra = load(lane / "lane.json")
    assert extra["parent_exe_sha256"] == EXPECTED and set(extra["files"]) == {MEMBER}
    patched = (lane / MEMBER).read_bytes()
    assert sha256(patched).hexdigest() == extra["files"][MEMBER]["sha256"]
    recipe = runpy.run_path(str(BASE / "build_candidate.py"))
    with ZipFile(BASE / "source-overlay.zip") as bundle:
        sources = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in sources.items()} == manifest["source_overlay"]
    sources[MEMBER] = patched
    hashes = {name: sha256(raw).hexdigest() for name, raw in sources.items()}
    roots = []
    for name, data in sorted(sources.items()):
        output = OUT / "inputs" / name
        recipe["materialize"](output, data)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(),
                      "external-contents": output.as_posix()})
    write = recipe["write_json"]
    overlay = OUT / "overlay.json"
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    recipe["check_hash"](BASE / "link.rsp", manifest["link_response_sha256"])
    ordered = recipe["read_response"](BASE / "link.rsp")
    known = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    inherited = {str(obj): known[str(obj)] for obj in ordered}
    recipe["check_hashes"](inherited)
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    recipe["check_hashes"](manifest["additional_link_inputs"])
    hybrid = load(recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](hybrid, [UNIT], ordered)
    flags = hybrid["compile"][UNIT]
    output, = (obj for obj in ordered if obj.name == "rt_debug_tools.o")
    flags[flags.index("-o") + 1] = str(output)
    recipe["compile_units"].__globals__["OUT"] = OUT
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, [UNIT], overlay, ordered, env)
    args = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    binary, link, link_map, response, libraries = recipe["link_candidate"](
        {**manifest, "link": args}, ordered, replacements, env)
    assert libraries == manifest["additional_link_inputs"]
    recipe["check_hashes"](inherited)
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    paths = {(recipe["SOURCE"] / name).resolve(): OUT / "inputs" / name for name in sources}
    deps = {}
    for obj in replacements.values():
        used = set(recipe["read_dependencies"](obj.with_suffix(".d")))
        assert (recipe["SOURCE"] / MEMBER).resolve() in used
        dependencies = [paths.get(path, path) for path in used]
        deps[str(obj)] = {str(path): digest(path) for path in sorted(dependencies)}
    exe = OUT / "ocarina.exe"
    binary.rename(exe)
    proof = {**verified, "variant": OUT.name, "artifact_root": str(OUT), "exe": str(exe),
             "parent_exe_sha256": EXPECTED, "diagnostic": "same-process area return", "live_game_evidence": None,
             "sha256": digest(exe)}
    proof["exe_sha256"] = proof["sha256"]
    new_manifest = {
        **proof, "parent_input_manifest_sha256": verified["input_manifest_sha256"],
        "effective_source_inputs": {**manifest["effective_source_inputs"], MEMBER: hashes[MEMBER]},
        "source_overlay": hashes, "lane_inputs": {MEMBER: hashes[MEMBER]},
        "baseline_link_inputs": inherited, "generated_or_external_inputs": manifest["generated_or_external_inputs"],
        "compile_dependencies": deps,
        "recompiled_objects": {str(p): digest(p) for p in replacements.values()},
        "compile": commands, "link": link, "additional_link_inputs": libraries,
        "link_response_sha256": digest(response), "link_map_sha256": digest(link_map),
        "link_trace_sha256": digest(OUT / "link-trace.log"),
    }
    write(OUT / "input-manifest.json", new_manifest)
    archive = OUT / "source-overlay.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for name, data in sorted(sources.items()):
            bundle.writestr(name, data)
        bundle.write(HERE / "compose_area_controls.py", "diagnostic/compose_area_controls.py")
        bundle.write(HERE / "build_area_return.py", "diagnostic/build_area_return.py")
        bundle.write(OUT / "input-manifest.json", "input-manifest.json")
    proof.update(archive=str(archive), archive_sha256=digest(archive),
                 input_manifest_sha256=digest(OUT / "input-manifest.json"))
    write(OUT / "verified-build.json", proof)
    write(OUT / "checkpoint-verification.json", proof)
    print(proof["sha256"])


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, default=BASE)
    parser.add_argument("--out", type=Path, default=OUT)
    parser.add_argument("--expected", default=EXPECTED)
    parser.add_argument("--writer-progress", action="store_true")
    args = parser.parse_args()
    BASE, OUT, EXPECTED = args.renderer.resolve(strict=True), args.out.resolve(), args.expected
    if OUT.parent != HERE.parent or BASE.parent != HERE.parent or OUT == BASE:
        parser.error("Use distinct private build leaves")
    build(args.writer_progress)
