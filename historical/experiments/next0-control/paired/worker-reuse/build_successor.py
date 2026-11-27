"""Integrate verified worker overlays with the existing uninstrumented WIP27 candidate."""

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
PARENT = PAIRED / "optimization-candidate"
BASE_RECIPE = runpy.run_path(str(PARENT / "build_candidate.py"))
RECIPE = BASE_RECIPE["RECIPE"]
compile_one, digest, link_args, mapped, need, pinned, save = (
    RECIPE[name] for name in ("compile_one", "digest", "link_args", "mapped", "need", "pinned", "save")
)
PARENT_SHA = "5102cc56f7e0119a56d7994b6f7298003632818cc7aab1f20f58da188d090a73"
LINK_NAME = BASE_RECIPE["LINK_NAME"]
EXE = HERE / "ocarina-wip27-worker-reuse.exe"


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    approved_path = HERE / "verified-overlays.json"
    approved = json.loads(approved_path.read_bytes())
    need(approved["sources"] and approved["units"], "No worker overlay has passed review")
    parent = json.loads((PARENT / "build-receipt.json").read_bytes())
    prior_exe = PARENT / Path(parent["exe"]).name
    pinned(prior_exe, PARENT_SHA)
    prior_response = PARENT / "objects/link.rsp"
    pinned(prior_response, parent["response_sha256"])

    (original, paths, aliases, overlay, wip_response, wip_objects, commands, default, link_flags,
     base_exe, base_receipt, expected) = RECIPE["wip_inputs"]()
    base_sha = RECIPE["PINS"]["wip27"]
    need((parent["base_sha256"], parent["base_receipt_sha256"]) == (base_sha, base_receipt),
         "Previous candidate has a different WIP27 base")
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    clang = Path(default[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"],
               TEMP=str(out), TMP=str(out))

    previous_overrides = {}
    for name, row in parent["sources"].items():
        source = Path(row["source"])
        need(source.resolve(strict=True).is_relative_to(PAIRED), "Previous override escaped the comparison")
        pinned(source, row["source_sha256"])
        need(expected[name] == row["base_sha256"], f"Different pinned original for {name}")
        previous_overrides[name] = source
    next_overrides = {}
    for name, row in approved["sources"].items():
        source = (PAIRED / row["source"]).resolve(strict=True)
        need(source.is_relative_to(PAIRED) and name.startswith("runtime/"), f"Unexpected worker source: {name}")
        need(name not in previous_overrides, f"Worker source collides with the previous overlay: {name}")
        need(expected.get(name) == row["base_sha256"], f"Different pinned original for {name}")
        pinned(source, row["source_sha256"])
        next_overrides[name] = source

    prior_objects = RECIPE["read_objects"](prior_response, len(wip_objects))
    changed_parent = {index for index, (a, b) in enumerate(zip(wip_objects, prior_objects, strict=True)) if a != b}
    need(changed_parent == {data["position"] for data in parent["replacements"].values()},
         "Previous candidate changed the source object order")
    for data in parent["replacements"].values():
        source = prior_objects[data["position"]]
        need(source == Path(data["object"]), "Previous replacement object path changed")
        pinned(source, data["object_sha256"])

    effective = paths | previous_overrides | next_overrides
    affected = runpy.run_path(str(MATCH / "ordered-successor/build_candidate.py"))["affected_units"]
    units = affected(effective, next_overrides, prior_objects)
    need(units == sorted(approved["units"]), f"Unexpected affected translation units: {units}")
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=mapped(effective, original)))

    with tempfile.TemporaryDirectory(prefix="controls-", dir=out) as folder:
        control = Path(folder) / LINK_NAME
        for response, sha in ((wip_response, base_sha), (prior_response, PARENT_SHA)):
            subprocess.run(link_args(link_flags, response, control), env=env, check=True)
            pinned(control, sha)
            control.unlink()

    objects = prior_objects.copy()
    seen, replaced = set(), {}
    for unit in units:
        flags = commands.get(Path(unit).name, default)
        obj, dependencies, command = compile_one(unit, original, aliases, flags, vfs, env, out)
        index, = (i for i, path in enumerate(objects) if path.name == obj.name)
        old = objects[index]
        objects[index] = obj
        replaced[unit] = {"position": index, "base": str(old), "object": str(obj), "base_sha256": digest(old),
                          "object_sha256": digest(obj), "command": command}
        seen.update(name for name in next_overrides if (original / name).as_posix() in dependencies)
    need(seen == set(next_overrides), "At least one worker override was not compiled")
    need({i for i, (a, b) in enumerate(zip(prior_objects, objects, strict=True)) if a != b}
         == {data["position"] for data in replaced.values()}, "Unexpected link response changes")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects) + "\n", encoding="utf-8")

    pending = out / LINK_NAME
    command = link_args(link_flags, response, pending)
    try:
        subprocess.run(command, env=env, check=True)
        imports = runpy.run_path(str(MATCH / "finite-handles/build_candidate.py"))["imports"]
        dlls = imports(pending, clang.with_name("objdump.exe"), env)
        need(dlls == parent["imports"] == imports(base_exe, clang.with_name("objdump.exe"), env),
             "Unexpected import change")
        for name, source in next_overrides.items():
            pinned(source, approved["sources"][name]["source_sha256"])
        os.replace(pending, EXE)
    finally:
        pending.unlink(missing_ok=True)
    receipt = {
        "exe": str(EXE), "sha256": digest(EXE), "wip27_sha256": base_sha,
        "previous_candidate_sha256": PARENT_SHA, "previous_candidate_control_link": "byte-identical",
        "wip27_control_link": "byte-identical", "objects": len(objects),
        "inherited_objects_from_previous_candidate": len(objects) - len(replaced),
        "prior_feature_sources": parent["sources"], "worker_overlay_sources": approved["sources"],
        "worker_replacements": replaced, "approvals_sha256": digest(approved_path), "imports": dlls,
        "overlay_sha256": digest(vfs), "response_sha256": digest(response), "link": command,
        "enable_pool_preflight": parent["enable_pool_preflight"], "enable_worker_reuse": approved["controls"],
        "paired_recorder": False, "game_run": False, "desktop_promoted": False,
    }
    save(HERE / "build-receipt.json", receipt)
    print(f"{EXE} SHA256 {receipt['sha256']}", flush=True)


if __name__ == "__main__":
    build()
