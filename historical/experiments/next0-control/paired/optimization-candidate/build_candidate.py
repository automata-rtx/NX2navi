"""Build an isolated WIP27 executable with the registry and indirect-root changes."""

from concurrent.futures import ThreadPoolExecutor
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
PAIRED = HERE.parent
MATCH = PAIRED.parents[1]
RECIPE = runpy.run_path(str(PAIRED / "build_pair.py"))
compile_one, digest, link_args, mapped, need, pinned, save = (
    RECIPE[name] for name in ("compile_one", "digest", "link_args", "mapped", "need", "pinned", "save")
)
SOURCES = {
    "runtime/resource_core_registry.c": ("optimization-registry",
        "f63a0356a49051260a71ecd0a14fbc11f89c1b8a74599c45dccd4b2637363f4d",
        "6556ef11646db018e80dd052fad5da7d7aa7c7f984ff886dd9671b1b843b5611"),
    "runtime/texture_indirect_arena.inc": ("optimization-pool",
        "1267e9eb146de3d6e2cfc739a00c30af9afd5220afe2d0c46d4790746606e538",
        "b98730505be6285309e4e79852c5bf98a55c4de4522206edcde15fbacd0d19cd"),
}
LINK_NAME = "ocarina-resource-lookup-link-output.exe"
EXE = HERE / "ocarina-wip27-optimization-candidate.exe"
POOL_KNOB = "NX2NAVI_INDIRECT_REFUSAL_PREFLIGHT"


def check_registry_object(candidate, verified):
    new, old = candidate.read_bytes(), verified.read_bytes()
    # These are AMD64 COFF objects. Clang writes the compile time into bytes 4–7.
    need(new[:2] == old[:2] == b"\x64\x86" and new[:4] == old[:4] and new[8:] == old[8:],
         "Combined build changed the verified registry object outside its COFF timestamp")


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    (original, paths, aliases, overlay, base_response, base_objects, commands, default, link_flags,
     base_exe, base_receipt, expected) = RECIPE["wip_inputs"]()
    base_sha = RECIPE["PINS"]["wip27"]
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    clang = Path(default[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"],
               TEMP=str(out), TMP=str(out))

    changes = {}
    sources = {}
    for name, (lane, before, after) in SOURCES.items():
        need(expected[name] == before, f"Different WIP27 source lineage for {name}")
        source = PAIRED / lane / "source" / name
        pinned(paths[name], before)
        pinned(source, after)
        changes[name] = source
        sources[name] = {"base": str(paths[name]), "source": str(source),
                         "base_sha256": before, "source_sha256": after}

    effective = paths | changes
    affected = runpy.run_path(str(MATCH / "ordered-successor/build_candidate.py"))["affected_units"]
    units = affected(effective, changes, base_objects)
    need(units == ["runtime/resource_core_registry.c", "runtime/vk_exec_draw.c"],
         f"Wrong changed units: {units}")
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=mapped(effective, original)))

    with tempfile.TemporaryDirectory(prefix="control-", dir=out) as folder:
        control = Path(folder) / LINK_NAME
        cmd = link_args(link_flags, base_response, control)
        subprocess.run(cmd, env=env, check=True)
        pinned(control, base_sha)

    def compile_unit(unit):
        return compile_one(unit, original, aliases, commands.get(Path(unit).name, default), vfs, env, out)

    objects = base_objects.copy()
    replacements = {}
    observed = set()
    with ThreadPoolExecutor(max_workers=2) as pool:
        for unit, (obj, dependencies, command) in zip(units, pool.map(compile_unit, units), strict=True):
            index, = (i for i, path in enumerate(objects) if path.name == obj.name)
            old = objects[index]
            objects[index] = obj
            replacements[unit] = {"position": index, "base": str(old), "object": str(obj),
                                  "base_sha256": digest(old), "object_sha256": digest(obj), "command": command}
            observed.update(name for name in changes if (original / name).as_posix() in dependencies)
    need(observed == set(changes), "At least one candidate overlay was unused")
    verified_registry = json.loads((PAIRED / "optimization-registry/compile-receipt.json").read_bytes())
    verified_registry_object = PAIRED / "optimization-registry/objects/rt_resource_core_registry.o"
    pinned(verified_registry_object, verified_registry["object_sha256"])
    need(verified_registry["candidate_source_sha256"] == sources[units[0]]["source_sha256"],
         "Combined build used a different registry source")
    check_registry_object(Path(replacements[units[0]]["object"]), verified_registry_object)
    replacements[units[0]]["verified_comparison"] = "byte-identical except COFF compile timestamp"
    substitutions = {i for i, (old, new) in enumerate(zip(base_objects, objects, strict=True)) if old != new}
    need(substitutions == {row["position"] for row in replacements.values()},
         "Additional object substitutions were found")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")

    temporary = out / LINK_NAME
    command = link_args(link_flags, response, temporary)
    try:
        subprocess.run(command, env=env, check=True)
        imports = runpy.run_path(str(MATCH / "finite-handles/build_candidate.py"))["imports"]
        dlls = imports(temporary, clang.with_name("objdump.exe"), env)
        need(dlls == imports(base_exe, clang.with_name("objdump.exe"), env), "Candidate DLL imports changed")
        for name, source in changes.items():
            pinned(source, sources[name]["source_sha256"])
        pinned(base_exe, base_sha)
        os.replace(temporary, EXE)
    finally:
        temporary.unlink(missing_ok=True)
    receipt = {
        "exe": str(EXE), "sha256": digest(EXE), "base_exe": str(base_exe), "base_sha256": base_sha,
        "base_receipt_sha256": base_receipt, "base_response_sha256": digest(base_response),
        "control_link": "byte-identical", "objects": len(objects),
        "inherited_objects": len(objects) - len(substitutions), "replacements": replacements,
        "sources": sources, "imports": dlls, "response_sha256": digest(response),
        "overlay_sha256": digest(vfs), "command": command, "paired_recorder": False,
        "enable_pool_preflight": {POOL_KNOB: "1"}, "pool_preflight_default": "0",
        "game_run": False, "desktop_promoted": False,
    }
    save(HERE / "build-receipt.json", receipt)
    print(f"{EXE} SHA256 {receipt['sha256']}", flush=True)


if __name__ == "__main__":
    build()
