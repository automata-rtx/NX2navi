"""Pin a 12c scene-prefix/table assembly directly to the verified 60e runtime."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-budget-on-device"
TABLE_12B = HERE.parent / "resource-core-hybrid-12b"
EXPECTED = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
TABLE_NAMES = {"vk_exec_draw.c", "vk_texture_uses.h", "texture_table_draw.inc",
               "vk_cpu_sample_draw.inc", "vk_sampler_publication_draw.inc", "vk_texture_table.h", "vk_sampler_publication.h"}
COMPANION_NAMES = {"nvn_api_cmd.c", "nvn_api.h", "nvn_texture_pool_publication.h",
                   "resource_command_effects.c", "resource_command_effects.h", "vk_backend.c",
                   "vk_exec_draw.c", "vk_exec.c", "vk_exec.h", "vk_sync.c", "vk_texture_lifetime.h",
                   "vk_texture_uses.h", "vk_usnap.c", "vk.h"}
HEADER_EXTRAS = {"nvn_api.h", "vk.h", "vk_exec.h", "resource_command_effects.h", "vk_texture_lifetime.h", "vk_sampler_publication.h"}
DEPENDENT_UNITS = {"vk_texture.c", "vk_memory.c", "vk_pipeline.c", "vk_exec_xfer.c"}


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8", newline="\n")


def stage(table=None, companion=None, verified=None):
    baseline = read(PARENT / "verified-build.json")
    prior = read(TABLE_12B / "verified-build.json")
    assert sha(PARENT / "ocarina.exe") == baseline["sha256"] == EXPECTED
    assert prior["parent_exe_sha256"] == EXPECTED
    assert sha(TABLE_12B / "source-overlay.zip") == prior["archive_sha256"]
    assert sha(TABLE_12B / "input-manifest.json") == prior["input_manifest_sha256"]
    front = read(TABLE_12B / "frontend-proof.json")
    assert front["parent"] == EXPECTED
    with ZipFile(TABLE_12B / "source-overlay.zip") as source:
        payloads = {name: source.read(name) for name in front["outputs"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payloads.items()} == front["outputs"]

    if verified is not None:
        proof_path = verified / "composition-manifest.json"
        verified_sources = read(proof_path)
        assert verified_sources["parent_exe_sha256"] == EXPECTED and verified_sources["layout_changes"] is False
        assert set(verified_sources["files"]) == set(read(verified / "lane.json")["files"])
        payloads = {name: (verified / name).read_bytes() for name in verified_sources["files"]}
        assert {name: sha256(raw).hexdigest() for name, raw in payloads.items()} == {
            name: item["sha256"] for name, item in verified_sources["files"].items()}
        composition_origin = {"exact_verified_composition_sha256": sha(proof_path), "authority": "production"}
    else:
        table_files = {path.name: path for path in table.iterdir() if path.is_file()}
        companion_files = read(companion / "composition.json")
        assert set(table_files) == TABLE_NAMES
        assert set(companion_files) == COMPANION_NAMES
        for name, path in table_files.items():
            payloads["runtime/" + name] = path.read_bytes()
        for name, expected in companion_files.items():
            raw = (companion / "runtime" / name).read_bytes()
            assert sha256(raw).hexdigest() == expected
            payloads["runtime/" + name] = raw
        composition_origin = {"table_sha256": {name: sha(path) for name, path in table_files.items()},
                              "shared_prefix_sha256": companion_files, "authority": "development"}

    baseline_inputs = read(PARENT / "input-manifest.json")["effective_source_inputs"]
    inputs = {name: sha256(data).hexdigest() for name, data in payloads.items()}
    payloads = {name: raw for name, raw in payloads.items() if inputs[name] != baseline_inputs.get(name)}
    outputs = {name: inputs[name] for name in payloads}
    units = sorted({Path(name).name for name in outputs if name.endswith(".c")} | DEPENDENT_UNITS)
    key = sha256(json.dumps(outputs, sort_keys=True).encode()).hexdigest()[:16]
    root = HERE / "integrated-inputs" / key
    for name, raw in payloads.items():
        p = root / "lane" / name
        p.parent.mkdir(exist_ok=True, parents=True)
        if p.exists():
            assert sha(p) == outputs[name]
        else:
            p.write_bytes(raw)
    save(root / "lane.json", {"files": sorted(outputs), "layout_changes": False})
    save(root / "composition.json", {
        "parent": EXPECTED, "requirements_split_parent": prior["sha256"],
        "parent_input": baseline["input_manifest_sha256"], "parent_archive": baseline["archive_sha256"],
        "12b_exact_overlay": front["outputs"], **composition_origin, "planned_units": units, "effective_lane_sha256": outputs,
        "shared_abi": "Known companion headers add declarations only; VkExec and public Vulkan/NVN layouts remain unchanged",
    })

    recipe = (TABLE_12B / "build_candidate.py").read_text(encoding="utf-8")
    a, z = recipe.index("NATIVE_UNITS ="), recipe.index("\nOPTIONAL_UNITS")
    recipe = recipe[:a] + "NATIVE_UNITS = {" + ", ".join(json.dumps(n) for n in units) + "}" + recipe[z:]
    marker = "NATIVE_PRIVATE = {"
    assert recipe.count(marker) == 1
    additions = ", ".join(json.dumps("runtime/" + n) for n in sorted(HEADER_EXTRAS))
    recipe = recipe.replace(marker, marker + "\n    " + additions + ",", 1)
    recipe = recipe.replace("concrete authored texture table baseline", "prefix-retired named texture table baseline")
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(root)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("table", type=Path, nargs="?")
    parser.add_argument("companion", type=Path, nargs="?")
    parser.add_argument("--verified-compose", type=Path)
    args = parser.parse_args()
    if args.verified_compose:
        stage(verified=args.verified_compose.resolve(strict=True))
    elif args.table and args.companion:
        stage(args.table.resolve(strict=True), args.companion.resolve(strict=True))
    else:
        parser.error("Expected the final composed proof or the two development layers")
