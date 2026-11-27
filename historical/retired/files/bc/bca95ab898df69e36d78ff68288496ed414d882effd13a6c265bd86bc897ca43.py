"""Syntax-check the presentation graft against one exact verified parent without linking."""

import argparse
from hashlib import sha256
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile

STAGE = Path(__file__).resolve().parent
BUILD = STAGE.parent
RECIPE = runpy.run_path(str(BUILD / "resource-core-hybrid-10b/build_candidate.py"))
UNITS = ("gfx_present.c", "nvn_api_obj.c", "vk_backend.c", "vk_color.c", "vk_exec.c", "vk_exec_xfer.c",
         "vk_fsr.c", "vk_memory.c", "vk_texture.c")


def check(parent, assembly, fixture=False, link=False):
    load = RECIPE["read_json"]
    require = RECIPE["require"]
    verify = RECIPE["check_hash"]
    write = RECIPE["write_json"]
    proof = load(parent / "verified-build.json")
    RECIPE["check_runnable"](parent, proof["sha256"])
    verify(parent / "input-manifest.json", proof["input_manifest_sha256"])
    verify(parent / "source-overlay.zip", proof["archive_sha256"])
    setup = load(parent / "input-manifest.json")
    verify(parent / "link.rsp", setup["link_response_sha256"])
    order = RECIPE["read_response"](parent / "link.rsp")
    loaded = {**setup["baseline_link_inputs"], **setup["recompiled_objects"]}
    RECIPE["check_hashes"]({str(unit): loaded[str(unit)] for unit in order})
    RECIPE["check_hashes"](setup["generated_or_external_inputs"])
    with ZipFile(parent / "source-overlay.zip") as bundle:
        inputs = {name: bundle.read(name) for name in setup["source_overlay"]}
    for name, data in inputs.items():
        require(sha256(data).hexdigest() == setup["effective_source_inputs"][name], name)

    graft = load(assembly / "composed.json")
    for name, digest in graft["input_sha256"].items():
        require(setup["effective_source_inputs"][name] == digest, f"Graft base differs from the pinned parent: {name}")
    for name, digest in graft["output_sha256"].items():
        path = assembly / "lane" / name
        verify(path, digest)
        inputs[name] = path.read_bytes()
    units = UNITS
    if fixture:
        from importlib.util import module_from_spec, spec_from_file_location
        spec = spec_from_file_location("present_probe_source", STAGE / "focused-native" / "prepare.py")
        focused = module_from_spec(spec)
        spec.loader.exec_module(focused)
        focused.compose(inputs, setup["effective_source_inputs"], RECIPE["SOURCE"])
        units += ("vk_exec_probe.c",)
    scope = STAGE / "syntax" / (proof["sha256"][:12] + ("-focused" if fixture else ""))
    root = RECIPE["SOURCE"]
    mapping = []
    for name, data in sorted(inputs.items()):
        path = scope / "runtime-overlay" / name
        RECIPE["materialize"](path, data)
        mapping.append({"type": "file", "name": (root / name).as_posix(), "external-contents": path.as_posix()})
    overlay = scope / "clang-vfs.json"
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": mapping})
    hybrid = load(RECIPE["HYBRID"] / "input-manifest.json")
    RECIPE["stage_compile_templates"](hybrid, units, order)
    for name in units:
        command = hybrid["compile"][name]
        obj, = [p for p in order if p.name == "rt_" + Path(name).stem + ".o"]
        command[command.index("-o") + 1] = str(obj)
    RECIPE["compile_units"].__globals__["OUT"] = scope
    env = RECIPE["link_environment"](hybrid)
    commands, replaces = RECIPE["compile_units"](hybrid, units, overlay, order, env, not link)
    receipt = {"parent": proof["sha256"], "parent_archive": proof["archive_sha256"],
               "compiled": list(commands), **graft}
    if link:
        flags = [item for item in setup["link"] if item not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
        executable, command, _, response, libraries = RECIPE["link_candidate"](
            {**setup, "link": flags}, order, replaces, env)
        require(libraries == setup["additional_link_inputs"], "Presentation probe link libraries changed")
        digest = RECIPE["file_hash"]
        output = scope / "ocarina.exe"
        executable.replace(output)
        archive = scope / "probe-sources.zip"
        with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
            for name, data in sorted(inputs.items()):
                bundle.writestr(name, data)
            for path in (STAGE / "check_source.py", STAGE / "focused-native/prepare.py",
                         STAGE / "focused-native/probe.inc"):
                bundle.write(path, path.relative_to(STAGE).as_posix())
        with ZipFile(archive) as bundle:
            require(bundle.testzip() is None, "Presentation probe source ZIP failed verification")
        receipt.update(sha256=digest(output), source_archive_sha256=digest(archive), parent_path=str(parent),
                       link_response_sha256=digest(response), link=command, compile=commands,
                       changed_objects={str(path): digest(path) for path in replaces.values()})
        write(scope / "verified-build.json", receipt)
        print(f"Verified private presentation driver {receipt['sha256']} from {proof['sha256']}")
    else:
        write(scope / "source-check.json", receipt)
        print(f"Verified {len(commands)} presentation syntax units from {proof['sha256']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path, default=BUILD / "resource-core-hybrid-09", nargs="?")
    parser.add_argument("--assembly", type=Path, default=STAGE)
    fixture = parser.add_mutually_exclusive_group()
    fixture.add_argument("--fixture", action="store_true")
    fixture.add_argument("--fixture-link", action="store_true")
    args = parser.parse_args()
    check(args.parent.resolve(strict=True), args.assembly.resolve(strict=True), args.fixture or args.fixture_link, args.fixture_link)
