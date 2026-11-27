"""Build a private Vulkan replay derivative from the verified ordinary checkpoint."""
from argparse import ArgumentParser
from pathlib import Path
import runpy
from zipfile import ZipFile, ZIP_DEFLATED

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
RECIPE = runpy.run_path(str(STAGE / "build_candidate.py"))
PATCH = runpy.run_path(str(HERE / "patch_probe.py"))
UNITS = ("vk_exec_probe.c", "vk_exec.c", "memory.c")


def build(output):
    read, write, check = (RECIPE[key] for key in ("read_json", "write_json", "check_hash"))
    proof = read(STAGE / "verified-build.json")
    receipts = {"ocarina.exe": proof["sha256"], "input-manifest.json": proof["input_manifest_sha256"],
                "source-overlay.zip": proof["archive_sha256"]}
    for name, checksum in receipts.items():
        check(STAGE / name, checksum)
    manifest = read(STAGE / "input-manifest.json")
    check(STAGE / "link.rsp", manifest["link_response_sha256"])
    order = RECIPE["read_response"](STAGE / "link.rsp")
    known = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    for inputs in ({str(obj): known[str(obj)] for obj in order}, manifest["generated_or_external_inputs"],
                   manifest["additional_link_inputs"]):
        RECIPE["check_hashes"](inputs)

    with ZipFile(STAGE / "source-overlay.zip") as bundle:
        payloads = {name: bundle.read(name) for name in manifest["source_overlay"]}
    effective = manifest["effective_source_inputs"]
    require, sha = RECIPE["require"], RECIPE["sha256"]
    for path, payload in payloads.items():
        require(sha(payload).hexdigest() == effective[path], path)
    source_root = RECIPE["SOURCE"]
    def original(name):
        path = "runtime/" + name
        if path not in payloads:
            source = source_root / path
            check(source, effective[path])
            return source.read_text(encoding="utf-8")
        return payloads[path].decode("utf-8")

    require(not output.exists(), "Use a fresh private driver output directory")
    focused = output / "patch/runtime"
    PATCH["stage"](focused, original)
    payloads.update({f"runtime/{file.name}": file.read_bytes() for file in focused.iterdir()})
    roots = []
    for path, data in sorted(payloads.items()):
        local = output / "inputs" / path
        RECIPE["materialize"](local, data)
        roots.append({"type": "file", "name": (source_root / path).as_posix(), "external-contents": local.as_posix()})
    mapping = output / "overlay.json"
    write(mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = read(RECIPE["HYBRID"] / "input-manifest.json")
    env = RECIPE["link_environment"](hybrid)
    RECIPE["stage_compile_templates"](hybrid, UNITS, order)
    for name in UNITS:
        args = hybrid["compile"][name]
        object_name = "rt_" + Path(name).stem + ".o"
        prior, = [obj for obj in order if obj.name == object_name]
        args[args.index("-o") + 1] = str(prior)
    RECIPE["compile_units"].__globals__["OUT"] = output
    commands, replacements = RECIPE["compile_units"](hybrid, UNITS, mapping, order, env, jobs=1)
    link = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    built, command, _, response, libraries = RECIPE["link_candidate"](
        {**manifest, "link": link}, order, replacements, env)
    require(libraries == manifest["additional_link_inputs"], "Driver link libraries changed")
    exe = output / "ocarina.exe"
    built.replace(exe)
    archive = output / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for item in ("build_driver.py", "patch_probe.py", "probe.inc", "run.py", "triangle.vert", "triangle.frag"):
            bundle.write(HERE / item, item)
        for name, data in sorted(payloads.items()):
            bundle.writestr(name, data)
    with ZipFile(archive) as bundle:
        require(bundle.testzip() is None, "Focused replay archive failed verification")
    digest = RECIPE["file_hash"]
    write(output / "verified-build.json", {
        "sha256": digest(exe), "pinned_candidate_sha256": proof["sha256"],
        "pinned_candidate_source_sha256": proof["archive_sha256"],
        "source_archive_sha256": digest(archive), "link_response_sha256": digest(response),
        "synthetic_shaders": read(focused.parent / "probe-inputs.json")["modules"],
        "changed_objects": {str(item): digest(item) for item in replacements.values()}, "compile": commands, "link": command,
    })
    print("Verified private replay driver", digest(exe))


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    path = parser.parse_args().output.resolve()
    if not path.is_relative_to(HERE):
        parser.error("Output must be in the private focused-native tree")
    build(path)


