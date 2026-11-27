"""Link the verified GPA envelope to an ordinary placed depth-copy consumer."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent
BUILD = PARENT.parent
BASE = BUILD / "resource-core-hybrid-placed-opaque/focused-native/stage.py"
GPA = BUILD / "resource-core-hybrid-native-effect-origin/focused-native"
PARENT_SHA = "d66757710bbee15376965460a0199f2cc863408d2826610bcff68e661b513aeb"
SEGMENTED = BUILD / "resource-core-hybrid-native-physical-guards-on-segments"
EXPLICIT = BUILD / "resource-core-hybrid-native-physical-guards-on-segments-buffer-output"
SEGMENTED_PARENT_SHA = "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955"


def one(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after, 1)


def merge(parent, original, payloads):
    source = runpy.run_path(str(GPA / "stage.py"))["stage"](parent)
    for name, raw in source.items():
        if name not in {"runtime/vk_exec.c", "runtime/vk_exec_probe.c"}:
            payloads[name] = raw
    payloads["runtime/focused_gpa_placed.inc"] = (GPA / "placed_probe.inc").read_bytes()
    text = original("vk_exec_probe.c")
    text = one(text, '#include "focused_placed_attachment.inc"', '''#include "focused_placed_attachment.inc"
#include "focused_gpa_probe.inc"
#include "focused_gpa_placed.inc"''')
    text = one(text, '    const char *placed = getenv("NX2NAVI_PLACED_PROBE");', '''    const char *gpa_mode = getenv("NX2NAVI_GPA_PLACED_PROBE");
    const unsigned gpa_placed = gpa_mode ? (unsigned)atoi(gpa_mode) : 0;
    if (gpa_placed) {
        const int bad = focused_gpa_placed_test(b, guest, gpa_placed);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    const char *placed = getenv("NX2NAVI_PLACED_PROBE");''')
    payloads["runtime/vk_exec_probe.c"] = text.encode()
    text = one(original("vk_exec.c"), "    return focused_transfer_disposition(ex->fence, ex->recorded - part_start);",
        "    extern int focused_gpa_finish_recording(int);\n"
        "    return focused_gpa_finish_recording(focused_transfer_disposition(ex->fence, ex->recorded - part_start));")
    payloads["runtime/vk_exec.c"] = text.encode()
    anchor = """        if (decline) transfer_plane_decline(decline, p, &s, &d, &cp);
    }
    if (s.img->samples > 1 && d.img->samples == 1) {"""
    text = one(original("vk_exec_xfer.c"), anchor, """        if (decline) transfer_plane_decline(decline, p, &s, &d, &cp);
    }
    extern int focused_gpa_placed_before_copy(const tex_t *, int);
    if (focused_gpa_placed_before_copy(p->src, output.native != NULL)) return;
    if (s.img->samples > 1 && d.img->samples == 1) {""")
    payloads["runtime/vk_exec_xfer.c"] = text.encode()
    if parent == PARENT:
        text = one(original("vk_native_image_plane_memory.inc"),
            "    const int trace = (world || setting == 2) && __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16;",
            "    const int trace = setting && __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16;")
        payloads["runtime/vk_native_image_plane_memory.inc"] = text.encode()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("name")
    parser.add_argument("--syntax", action="store_true")
    lineage = parser.add_mutually_exclusive_group()
    lineage.add_argument("--on-segments", action="store_true")
    lineage.add_argument("--on-explicit-output", action="store_true")
    args = parser.parse_args()
    out = (HERE / args.name).resolve()
    assert out.parent == HERE
    parent = EXPLICIT if args.on_explicit_output else SEGMENTED if args.on_segments else PARENT
    verified = json.loads((parent / "verified-build.json").read_bytes())
    pin = verified["sha256"]
    if parent != PARENT:
        assert verified["parent_exe_sha256"] == SEGMENTED_PARENT_SHA
    else:
        assert pin == PARENT_SHA
    receipt_dir = HERE / ("verified-" + pin[:16])
    receipt_dir.mkdir(exist_ok=True)
    receipt = receipt_dir / "composition-manifest.json"
    data = {"parent_exe_sha256": pin, "files": {},
            "source_overlay_sha256": verified["archive_sha256"],
            "receiver_fixture_sha256": sha256((GPA / "placed_probe.inc").read_bytes()).hexdigest()}
    frozen = (json.dumps(data, indent=2) + "\n").encode()
    if receipt.is_file():
        assert receipt.read_bytes() == frozen
    else:
        receipt.write_bytes(frozen)
    wrapper = BASE.read_text(encoding="utf-8")
    units = {"vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_exec_xfer.c", "vk_texture.c"}
    if parent == PARENT:
        units.add("vk_memory.c")
    wrapper = one(wrapper, 'UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}',
                  "UNITS = {" + ", ".join(map(repr, sorted(units))) + "}")
    wrapper = one(wrapper, 'assert out.parent == HERE and not (out / "verified-build.json").exists()',
                           'assert out.parent == TARGET and not (out / "verified-build.json").exists()')
    wrapper = one(wrapper, "    fixture_parent, shaders = fixture(out, original, payloads)",
                  "    fixture_parent, shaders = fixture(out, original, payloads)\n    merge(original, payloads)")
    wrapper = one(wrapper, '        bundle.write(source_path, "composition-manifest.json")',
        '''        bundle.write(source_path, "composition-manifest.json")
        bundle.write(TARGET / "stage_placed.py", "probe/stage_placed.py")
        bundle.write(TARGET / "run_placed.py", "probe/run_placed.py")''')
    scope = {"__file__": str(BASE), "__name__": "combined_placed_gpa", "TARGET": HERE,
             "merge": lambda original, payloads: merge(parent, original, payloads)}
    exec(compile(wrapper, str(BASE), "exec"), scope)
    scope["CHECK"]["PINS"]["PARENTS"][parent.name.removeprefix("resource-core-hybrid-")] = pin
    scope["build"](parent, receipt_dir, out, args.syntax)


if __name__ == "__main__":
    main()
