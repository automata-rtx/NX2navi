"""Stage the authored table's deterministic patch and build recipe on a verified budget parent."""

import argparse
from hashlib import file_digest, sha256
import json
from pathlib import Path
import re


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
DEVICE = "resource-core-hybrid-device-buffer-on-11d"
BUDGET = "resource-core-hybrid-budget-on-device"
UNITS = {"nvn_api_cmd.c", "nvn_api_obj.c", "vk_exec.c", "vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c", "vk_texture.c"}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def once(code, old, new):
    if code.count(old) != 1:
        raise ValueError(f"Expected one inherited build recipe anchor: {old[:80]}")
    return code.replace(old, new, 1)


def stage(expected, title):
    if not re.fullmatch(r"resource-core-hybrid-12b(?:-[a-z0-9]+)?", title):
        raise ValueError("Expected an isolated authored-table build leaf")
    parent = BUILD / BUDGET
    pins = json.loads((parent / "verified-build.json").read_bytes())
    if (pins["exe_sha256"] != expected or digest(parent / "ocarina.exe") != expected or
            digest(parent / "input-manifest.json") != pins["input_manifest_sha256"] or
            digest(parent / "source-overlay.zip") != pins["archive_sha256"]):
        raise ValueError("Budget parent identity differs")
    inputs = json.loads((HERE / "frontend/source-check.json").read_bytes())
    if inputs["parent"] != expected or set(inputs["units"]) != UNITS:
        raise ValueError("Captured source checks are for a different parent or translation unit set")
    baseline = json.loads((parent / "input-manifest.json").read_bytes())["effective_source_inputs"]
    staged = BUILD / title
    if staged.parent.resolve() != BUILD or staged.exists():
        raise ValueError("Final authored-table leaf must be fresh")

    recipe = (parent / "build_candidate.py").read_text(encoding="utf-8")
    recipe = once(recipe, f'PREVIOUS = OUT.parent / "{DEVICE}"',
                  f'DEVICE = OUT.parent / "{DEVICE}"\nPREVIOUS = OUT.parent / "{BUDGET}"')
    recipe = once(recipe, 'BASELINE = OUT / "baseline-08ae78f2"', f'BASELINE = OUT / "baseline-{expected[:8]}"')
    for key, field in (("SHA", "exe_sha256"), ("MANIFEST_SHA", "input_manifest_sha256"), ("ARCHIVE_SHA", "archive_sha256")):
        anchor, = re.findall(rf'^PREVIOUS_{key} = "[a-f0-9]{{64}}"$', recipe, re.M)
        recipe = once(recipe, anchor, anchor.replace("PREVIOUS_", "DEVICE_") + f'\nPREVIOUS_{key} = "{pins[field]}"')
    walk = '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, NATIVE_ATTACHMENTS_SHA)'''
    recipe = once(recipe, walk,
                  '''    _, ordered, linked = verify_previous(hybrid, linked, ordered, DEVICE, DEVICE_SHA, DEVICE_MANIFEST_SHA,
                                                DEVICE_ARCHIVE_SHA, NATIVE_ATTACHMENTS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, DEVICE_SHA)''')
    recipe = once(recipe, '"resource_command_effects.c", "vk_usnap.c"},', '"resource_command_effects.c", "vk_usnap.c", "vk_crumbs.c", "vk_gpa.c", "vk_tonemap.c"},')
    base_units, = re.findall(r"^NATIVE_UNITS = \{.*?\}$", recipe, re.M)
    units = ", ".join(f'"{name}"' for name in sorted(UNITS))
    recipe = once(recipe, base_units, "NATIVE_UNITS = {" + units + "}")
    existing_includes = {name for name in inputs["outputs"] if name in baseline and not name.endswith(".c")}
    include_list = "".join(f'    "{name}",\n' for name in sorted(existing_includes) if f'"{name}"' not in recipe)
    recipe = once(recipe, "NATIVE_PRIVATE = {\n", "NATIVE_PRIVATE = {\n" + include_list)
    recipe = recipe.replace("shared-capacity baseline", "authored texture table baseline")
    recipe = recipe.replace("Shared-capacity source checks passed", "Authored texture table source checks passed")

    payload = {}
    for name, want in sorted(inputs["outputs"].items()):
        if not re.fullmatch(r"runtime/[A-Za-z0-9_]+\.(?:c|h|inc)", name):
            raise ValueError(f"Unexpected lane source path: {name}")
        contents = (HERE / "frontend" / name).read_bytes()
        if sha256(contents).hexdigest() != want or baseline.get(name) == want:
            raise ValueError(f"Unexpected approved lane source: {name}")
        payload[name] = contents
    staged.mkdir()
    (staged / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    for name, data in payload.items():
        path = staged / "lane" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    lane = {"files": sorted(payload), "layout_changes": False, "parent": expected}
    (staged / "lane.json").write_text(json.dumps(lane, indent=2) + "\n", encoding="utf-8", newline="\n")
    (staged / "frontend-proof.json").write_text(json.dumps(inputs, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"Staged {len(payload)} engineered inputs in {title} on exact {expected[:8]}; no compile or link")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("expected")
    parser.add_argument("--leaf", default="resource-core-hybrid-12b")
    args = parser.parse_args()
    stage(args.expected, args.leaf)
