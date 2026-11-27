"""Verify the private numeric fixture and standalone segmented build use the same source."""
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PRIVATE = HERE.parent / "resource-core-hybrid-converted-segments"
DRIVER = PRIVATE / "native"
REVIEW = PRIVATE / "lane-on-24713"
HOOKS = {
    "runtime/vk_texture_layer_upload.h": b"        extern void focused_conversion_array_stage(void);\n"
                                         b"        focused_conversion_array_stage();\n",
    "runtime/vk_cpu_sample_draw.inc": b"    extern void focused_cpu_sample_before_issue(const VkCpuSampleRead *);\n"
                                     b"    for (uint32_t i = 0; i < draw->cpu_sample_count; ++i)\n"
                                     b"        focused_cpu_sample_before_issue(&draw->cpu_samples[i].read);\n",
    "runtime/vk_texture.c": b"\n#include \"focused_mip_evict.inc\"\n",
}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def main():
    source = REVIEW / "composition-manifest.json"
    spec = read(source)
    check = read(REVIEW / "source-check.json")
    normal = read(HERE / "verified-build.json")
    assert digest(source) == check["composition"] and check["parent"] == normal["parent_exe_sha256"]
    assert digest(HERE / "ocarina.exe") == normal["sha256"]
    assert digest(HERE / "input-manifest.json") == normal["input_manifest_sha256"]
    assert digest(HERE / "source-overlay.zip") == normal["archive_sha256"]
    assert (PRIVATE / "lane/composition-manifest.json").read_bytes() == source.read_bytes()
    proof = read(DRIVER / "verified-probe.json")
    test = read(DRIVER / "run.json")
    assert digest(DRIVER / "ocarina.exe") == test["executable"] == proof["exe_sha256"]
    assert proof["parent_exe_sha256"] == test["parent"] and test["passed"]
    with ZipFile(HERE / "source-overlay.zip") as actual:
        for name, expected in spec["files"].items():
            fixture = (DRIVER / "inputs" / name).read_bytes()
            assert sha256(fixture).hexdigest() == proof["source_overlay"][name]
            hook = HOOKS.get(name)
            if hook is not None:
                assert fixture.count(hook) == 1
                fixture = fixture.replace(hook, b"")
            assert actual.read(name) == fixture and sha256(fixture).hexdigest() == expected["candidate"], name
    receipt = {"candidate": normal["sha256"], "parent": normal["parent_exe_sha256"],
               "normal_source": normal["archive_sha256"], "composition": digest(source),
               "driver": proof["exe_sha256"], "driver_parent": proof["parent_exe_sha256"],
               "driver_result_sha256": digest(DRIVER / "run.json"), "same_segmented_sources": True}
    (HERE / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(normal["sha256"])


if __name__ == "__main__":
    main()
