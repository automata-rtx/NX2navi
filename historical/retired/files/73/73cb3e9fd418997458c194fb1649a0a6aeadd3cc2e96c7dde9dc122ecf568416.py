"""Prepare the exact 60e scene-parts build with a frozen source manifest."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-budget-on-device"
REFERENCE = HERE.parent / "resource-core-hybrid-transfer-resolved" / "build_candidate.py"
PARENT_SHA = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
PARENT_INPUT = "e2790bed0747a405a8375f404d7b9ab6d01827b88c7887cf1d17551f633bdbd3"
PARENT_ARCHIVE = "c56769a3bbb0aeeb4d9f9b57cb5b8e3a4bcad8edb67a4d48cc6a5fa4f021398d"
COMPILED = {"nvn_api_cmd.c", "resource_command_effects.c", "vk_backend.c", "vk_exec.c",
            "vk_exec_draw.c", "vk_sync.c", "vk_usnap.c"}
DEPENDENT = {"vk_exec_xfer.c", "vk_texture.c"}
HEADERS = {"nvn_api.h", "nvn_texture_pool_publication.h", "vk.h", "resource_command_effects.h",
           "vk_exec.h", "vk_texture_lifetime.h", "vk_texture_uses.h"}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unexpected scene-parts recipe anchor: {old!r}")
    return source.replace(old, new, 1)


def prepare():
    receipt = json.loads((PARENT / "verified-build.json").read_bytes())
    if receipt["sha256"] != PARENT_SHA or digest(PARENT / "input-manifest.json") != PARENT_INPUT or \
            digest(PARENT / "source-overlay.zip") != PARENT_ARCHIVE:
        raise ValueError("Unexpected scene-parts parent pin")
    recipe = REFERENCE.read_text(encoding="utf-8")
    recipe = replace_once(recipe, 'NATIVE_UNITS = {"vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}',
                          "NATIVE_UNITS = {" + ", ".join(json.dumps(name) for name in sorted(COMPILED | DEPENDENT)) + "}")
    recipe = replace_once(recipe, "NATIVE_PRIVATE = {", "NATIVE_PRIVATE = {\n    " +
                          ", ".join(json.dumps("runtime/" + name) for name in sorted(HEADERS)) + ",")
    recipe = replace_once(recipe, 'retained direct texture-transfer baseline', 'ordered replay ownership baseline')
    recipe = replace_once(recipe, 'Build original recorded buffer bindings and index uses on the accepted sampler publication checkpoint.',
                          'Build exact replay ownership and typed scene parts on the accepted 60e checkpoint.')
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")


def freeze(source_root):
    manifest = json.loads((source_root / "lane.json").read_bytes())
    if manifest["layout_changes"] is not False:
        raise ValueError("Scene-parts layout changes need a separate ABI closure")
    names = set(manifest["files"])
    expected = {"runtime/" + name for name in COMPILED | HEADERS}
    if not {"runtime/" + name for name in COMPILED} <= names or not names <= expected:
        raise ValueError("Scene-parts lane differs from the audited compile scope")
    payloads = {name: (source_root / "lane" / name).read_bytes() for name in names}
    digests = {name: sha256(raw).hexdigest() for name, raw in payloads.items()}
    key = sha256(json.dumps(digests, sort_keys=True).encode()).hexdigest()[:16]
    root = HERE / "integrated-inputs" / key
    for name, data in {"lane.json": json.dumps({"files": sorted(names), "layout_changes": False}, indent=2).encode(),
                       "composition.json": json.dumps({"parent_exe_sha256": PARENT_SHA,
                           "parent_input_manifest_sha256": PARENT_INPUT, "parent_archive_sha256": PARENT_ARCHIVE,
                           "effective_lane_sha256": digests, "recompiled": sorted(COMPILED | DEPENDENT)},
                           indent=2, sort_keys=True).encode(),
                       **{"lane/" + name: raw for name, raw in payloads.items()}}.items():
        path = root / name
        path.parent.mkdir(exist_ok=True, parents=True)
        if path.exists() and path.read_bytes() != data:
            raise ValueError(f"Frozen scene-parts file drifted: {name}")
        path.write_bytes(data)
    print(root)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--lane-root", type=Path, help="Freeze the reviewed lane under integrated-inputs")
    args = parser.parse_args()
    prepare()
    if args.lane_root:
        freeze(args.lane_root.resolve(strict=True))
