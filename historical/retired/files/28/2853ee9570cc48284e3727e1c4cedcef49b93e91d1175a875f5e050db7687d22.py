"""Check and link the offscreen inline control against the verified candidate's exact objects."""
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
BASE = HERE.parent
OUT = HERE / "driver"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def load(path):
    return json.loads(path.read_bytes())


def main():
    verified = load(BASE / "verified-build.json")
    manifest = load(BASE / "input-manifest.json")
    assert digest(BASE / "ocarina.exe") == verified["sha256"] == manifest["sha256"]
    assert digest(BASE / "input-manifest.json") == verified["input_manifest_sha256"]
    assert digest(BASE / "source-overlay.zip") == verified["archive_sha256"]
    assert manifest["parent_exe_sha256"].startswith("72c6b93d")
    OUT.mkdir(exist_ok=True)
    assert not (OUT / "verified-build.json").exists()
    recipe = runpy.run_path(str(BASE / "build_candidate.py"))
    with ZipFile(BASE / "source-overlay.zip") as bundle:
        sources = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in sources.items()} == manifest["source_overlay"]
    fixture = HERE / "fixture"
    F = load(fixture / "probe-inputs.json")
    assert set(F["files"]) == {"vk_exec_probe.c", "focused_inline_uniform_probe.inc", "focused_replay_spv.h"}
    for member, fingerprint in F["files"].items():
        path = fixture / "runtime" / member
        assert digest(path) == fingerprint
        sources["runtime/" + member] = path.read_bytes()
    anchor = BASE / "baseline-72c6b93d/runtime/vk_exec_probe.c"
    assert digest(anchor) == manifest["effective_source_inputs"]["runtime/vk_exec_probe.c"]
    roots = []
    for name, bytes_ in sorted(sources.items()):
        output = OUT / "inputs" / name
        recipe["materialize"](output, bytes_)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(), "external-contents": output.as_posix()})
    write = recipe["write_json"]
    overlay = OUT / "overlay.json"
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    recipe["check_hash"](BASE / "link.rsp", manifest["link_response_sha256"])
    ordered = recipe["read_response"](BASE / "link.rsp")
    known = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    recipe["check_hashes"]({str(obj): known[str(obj)] for obj in ordered})
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    recipe["check_hashes"](manifest["additional_link_inputs"])
    hybrid = load(recipe["HYBRID"] / "input-manifest.json")
    units = ["vk_exec_probe.c"]
    recipe["stage_compile_templates"](hybrid, units, ordered)
    flags = hybrid["compile"][units[0]]
    object_path, = (obj for obj in ordered if obj.name == "rt_vk_exec_probe.o")
    flags[flags.index("-o") + 1] = str(object_path)
    recipe["compile_units"].__globals__["OUT"] = OUT
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, units, overlay, ordered, env)
    args = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    binary, link, _, response, libraries = recipe["link_candidate"]({**manifest, "link": args}, ordered, replacements, env)
    assert libraries == manifest["additional_link_inputs"]
    exe = OUT / "ocarina.exe"
    binary.rename(exe)
    archive = OUT / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED) as bundle:
        for name, bytes_ in sorted(sources.items()):
            bundle.writestr(name, bytes_)
        for name in ("build_driver.py", "compose.py", "probe.inc", "make_probe_shader.py"):
            bundle.write(HERE / name, "probe/" + name)
        bundle.write(fixture / "probe-inputs.json", "probe/probe-inputs.json")
    result = {"sha256": digest(exe), "candidate_sha256": verified["sha256"], "candidate_archive_sha256": verified["archive_sha256"],
              "source_archive_sha256": digest(archive), "fixture_inputs": F, "link_response_sha256": digest(response),
              "changed_objects": {str(p): digest(p) for p in replacements.values()}, "compile": commands, "link": link}
    write(OUT / "verified-build.json", result)
    print(result["sha256"])


if __name__ == "__main__":
    main()
