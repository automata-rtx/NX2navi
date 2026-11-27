"""Syntax-check the native device buffer graft against one exact verified parent without linking."""

import argparse
from hashlib import sha256
from pathlib import Path
import runpy
from zipfile import ZipFile

STAGE = Path(__file__).resolve().parent
BUILD = STAGE.parent
RECIPE = runpy.run_path(str(BUILD / "resource-core-hybrid-10b/build_candidate.py"))
UNITS = ("memory.c", "resource_command_effects.c", "vk_exec_draw.c", "vk_exec_xfer.c",
         "vk_memory.c", "vk_texture.c", "vk_sync.c", "vk_usnap.c")
ABI = {"shared_layout_changes": False,
       "rebuilt_effect_disposition_interface": ["vk_texture.c", "resource_command_effects.c"],
       "private_regular_storage_enum_consumers": ["vk_exec_draw.c", "vk_memory.c", "vk_texture.c", "vk_sync.c", "vk_usnap.c"]}



def check(parent, assembly, fixture):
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
    linked = {str(unit): loaded[str(unit)] for unit in order}
    RECIPE["check_hashes"](linked)
    RECIPE["check_hashes"](setup["generated_or_external_inputs"])
    RECIPE["check_hashes"](setup["additional_link_inputs"])
    RECIPE["check_hashes"](setup["toolchain"])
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
        driver = parent / "focused-native" / "driver"
        fixture_proof = load(driver / "verified-build.json")
        require(fixture_proof["pinned_candidate_sha256"] == proof["sha256"], "Wrong original fixture parent")
        bundle_path = driver / "probe-sources.zip"
        verify(bundle_path, fixture_proof["source_archive_sha256"])
        with ZipFile(bundle_path) as bundle:
            related = [name for name in bundle.namelist() if name.startswith("runtime/focused_")]
            for name in related + ["runtime/vk_exec_probe.c"]:
                inputs[name] = bundle.read(name)
        focused = runpy.run_path(str(STAGE / "focused-native" / "prepare.py"))
        anchor = focused["COMPUTE"]
        def one(source, before, after):
            require(source.count(before) == 1, f"Expected one proof hook: {before[:110]}")
            return source.replace(before, after, 1)
        inputs[anchor] = focused["compose"](inputs[anchor].decode("utf-8"), one).encode("utf-8")
        units += ("vk_exec_probe.c",)
    scope = STAGE / "syntax" / (proof["sha256"][:12] + ("-fixture" if fixture else ""))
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
    commands, _ = RECIPE["compile_units"](hybrid, units, overlay, order, RECIPE["link_environment"](hybrid), True)
    replaced = {"rt_" + Path(unit).stem + ".o": unit for unit in units}
    object_roles = {"retained": {}, "recompile": {}}
    for item in order:
        selected = object_roles["recompile" if item.name in replaced else "retained"]
        selected[str(item)] = linked[str(item)]
    require(len(object_roles["recompile"]) == len(units), "Incomplete object closure")
    write(scope / "source-check.json", {"parent": proof["sha256"], "parent_archive": proof["archive_sha256"],
        "parent_manifest": proof["input_manifest_sha256"], "compiled": list(commands), **graft})
    write(scope / "provisional-build-manifest.json", {
        "parent": proof["sha256"], "parent_source_archive": proof["archive_sha256"],
        "parent_input_manifest": proof["input_manifest_sha256"], "parent_link_response": setup["link_response_sha256"],
        "abi": ABI,
        "ordered_parent_objects": [str(item) for item in order], "object_roles": object_roles,
        "generated_and_external_inputs": setup["generated_or_external_inputs"],
        "additional_link_inputs": setup["additional_link_inputs"], "toolchain": setup["toolchain"],
        "planned_units": sorted(units), "source_overlay": graft, "headless_fixture": fixture,
    })
    print(f"Verified {len(commands)} device buffer syntax units from {proof['sha256']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path, default=BUILD / "resource-core-hybrid-11", nargs="?")
    parser.add_argument("--assembly", type=Path, default=STAGE)
    parser.add_argument("--fixture", action="store_true")
    args = parser.parse_args()
    check(args.parent.resolve(strict=True), args.assembly.resolve(strict=True), args.fixture)
