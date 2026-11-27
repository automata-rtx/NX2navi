"""Derive actual compatibility-window GPA controls from the verified implementation."""
from hashlib import sha256
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
OLD = ROOT.parent / "resource-core-hybrid-finite-gpa-footprint/focused-native"
REGISTERED = ROOT.parent / "resource-core-hybrid-bound-buffer-on-footprint"
PIN = json.loads((REGISTERED / "input-manifest.json").read_bytes())
COMPATIBILITY_WINDOW = "NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED"
TRACKED_PHYSICAL = ("NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE | "
                    "NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS")


def replace(body, old, new):
    assert body.count(old) == 1, (old, body.count(old))
    return body.replace(old, new)


def read(path):
    return path.read_bytes().decode("utf-8-sig").replace("\r\n", "\n")


def stage(production=None):
    def source(name):
        if production and (path := production / "inputs/runtime" / name).is_file():
            digest = json.loads((production / "input-manifest.json").read_bytes())["effective_source_inputs"]
        elif (path := ROOT / "lane/runtime" / name).is_file():
            digest = {member: meta["sha256"] for member, meta in json.loads((ROOT/"lane.json").read_bytes())["files"].items()}
        else:
            path = next(root / name for root in (REGISTERED / "inputs/runtime", REGISTERED /
                        f"baseline-{PIN['parent_exe_sha256'][:8]}/runtime") if (root / name).is_file())
            digest = PIN["effective_source_inputs"]
        assert sha256(path.read_bytes()).hexdigest() == digest[f"runtime/{name}"], path
        return read(path)

    # Keep the established exact shader, readback, remap/cancel lifecycle and native guard checks.
    original = read(OLD / "probe.inc")
    variant = replace(original, ".flags=0x189,.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+8*PAGE),",
                      f".flags={TRACKED_PHYSICAL},.mem=guest+0xa00000,")
    variant = replace(variant, ".flags=0x2a1,.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+PAGE),",
                      f".flags={COMPATIBILITY_WINDOW},.mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+PAGE),")
    probe = replace(source("vk_exec_probe.c"), "int probe_vkexec(void) {",
                    '#include "focused_gpa_probe.inc"\n\nint probe_vkexec(void) {')
    probe = replace(probe, "    uint64_t first = 0, last = 0;", """    if (rt_knob("PROBE_GPA_EFFECT_SCOPE", "0")) {
        int bad = focused_gpa_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    ex = replace(source("vk_exec.c"), "    return ex->recorded - part_start;   // what the last part holds",
                 """    extern int focused_gpa_finish_recording(int);
    return focused_gpa_finish_recording(ex->recorded - part_start);""")
    draw = source("vk_exec_draw.c")
    mark = """    native_dispatch_issued(ex, OP_DISPATCH);
    storage_images_written(ex, 1);"""
    draw = replace(draw, mark, mark + """
    extern void focused_gpa_after_dispatch(void);
    focused_gpa_after_dispatch();""")
    query = """                    if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);"""
    draw = replace(draw, query, query + """
                    if (status == RC_REGISTRY_OK) {
                        VkGpaNativeRange first;
                        if (!vk_gpa_footprint_range(scope, 0, &first) || first.external || first.size != 4 ||
                            !first.memory || first.offset > UINT64_MAX - 8 ||
                            vk_gpa_footprint_query(scope, first.memory, first.offset, 4, 1) != VK_GPA_FOOTPRINT_OVERLAP ||
                            vk_gpa_footprint_query(scope, first.memory, first.offset + 4, 4, 1) != VK_GPA_FOOTPRINT_DISJOINT)
                            rt_fatal("focused GPA: bound proof lost actual overlap/disjoint ownership");
                        rt_log("focused-gpa: physical-query scene=%llu ordinal=%llu part=%llu memory=%p offset=%llu",
                               (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                               (unsigned long long)part, (void *)first.memory, (unsigned long long)first.offset);
                    }""")
    return {"runtime/vk_exec_probe.c": probe.encode(), "runtime/vk_exec.c": ex.encode(),
            "runtime/vk_exec_draw.c": draw.encode(), "runtime/focused_gpa_probe.inc": variant.encode(),
            **{f"runtime/{name}": (OLD / name).read_bytes()
               for name in ("gpa_writer_spv.h", "gpa_long_writer_spv.h")}}


if __name__ == "__main__":
    output = HERE / "fixture"
    hashes = {}
    for name, raw in stage(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None).items():
        path = output / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
        hashes[name] = sha256(raw).hexdigest()
    (HERE / "manifest.json").write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
    print(len(hashes), "fixture-only overrides prepared")
