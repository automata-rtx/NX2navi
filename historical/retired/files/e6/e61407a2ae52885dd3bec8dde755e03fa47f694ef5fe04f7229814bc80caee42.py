"""Pin the next authored table build to an explicitly selected verified Stage 11b artifact."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-11b"


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one inherited linker recipe anchor: {old}")
    return source.replace(old, new, 1)


def digest(path):
    with path.open("rb") as stream:
        from hashlib import file_digest
        return file_digest(stream, "sha256").hexdigest()


def stage(expected):
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    if (proof["sha256"] != expected or digest(PARENT / "ocarina.exe") != expected or
        digest(PARENT / "input-manifest.json") != proof["input_manifest_sha256"] or
        digest(PARENT / "source-overlay.zip") != proof["archive_sha256"]):
        raise ValueError("Selected Stage 11b pin did not verify")
    source = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    source = one(source, 'PREVIOUS = OUT.parent / "resource-core-hybrid-present"',
        'PRESENT = OUT.parent / "resource-core-hybrid-present"\nPREVIOUS = OUT.parent / "resource-core-hybrid-11b"')
    source = one(source, 'BASELINE = OUT / "baseline-fea898a1"', f'BASELINE = OUT / "baseline-{expected[:8]}"')
    for keyword, key, earlier in (
        ("SHA", "sha256", "fea898a1bd75b309bdcaa2f6bbb171887742afc9c2bf2be27004150489d50db7"),
        ("MANIFEST_SHA", "input_manifest_sha256", "9f387ef8b645c3a0737c6eec6c8035f486ecc4a2b943bad79afa850dd451460c"),
        ("ARCHIVE_SHA", "archive_sha256", "f504cc5412c0e9c40ce5247822d51646f7e118b71f5d1188dd64bc868f027f34"),
    ):
        source = one(source, f'PREVIOUS_{keyword} = "{earlier}"',
            f'PRESENT_{keyword} = "{earlier}"\nPREVIOUS_{keyword} = "{proof[key]}"')
    source = one(source, '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, REGULAR_MIRROR_SHA)''',
        '''    _, ordered, linked = verify_previous(hybrid, linked, ordered, PRESENT, PRESENT_SHA, PRESENT_MANIFEST_SHA,
                                         PRESENT_ARCHIVE_SHA, REGULAR_MIRROR_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, PRESENT_SHA)''')
    source = one(source, '''NATIVE_UNITS = {"resource_core_registry.c", "resource_command_effects.c", "tex_deswizzle.c", "vk_device.c",
                "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}''',
        '''NATIVE_UNITS = {"nvn_api_cmd.c", "nvn_api_obj.c", "resource_core_registry.c", "vk_exec.c",
                "vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c", "vk_texture.c"}''')
    source = one(source, 'require(name in {"gfx_present.c", "vk_color.c"', 
        'require(name in {"resource_core_registry.c", "tex_deswizzle.c", "vk_device.c", "gfx_present.c", "vk_color.c"')
    source = one(source, '    "runtime/resource_core_registry.h",', 
        '    "runtime/nvn_sampler_publication.h", "runtime/nvn_sampler_publication.inc",\n'
        '    "runtime/vk_sampler_publication_draw.inc", "runtime/vk_cpu_sample_source.inc",\n'
        '    "runtime/resource_core_registry.h",')
    source = source.replace("Shared GPU image-plane source checks passed", "Authored texture table source checks passed")
    source = source.replace("Verified shared GPU image-plane baseline", "Verified authored texture table baseline")
    (HERE / "build_candidate.py").write_text(source, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sha256", help="exact candidate authorized as the functional parent")
    stage(parser.parse_args().sha256)

