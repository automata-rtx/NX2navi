"""Compose and syntax-check the exact T2T fixture on the pinned native-transfer packet."""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
DEVICE = BUILD / "resource-core-hybrid-device-buffer-on-11d/focused-native"


def augment_transfer(out, original, put, one, payloads):
    data = (HERE / "transfer.inc").read_text(encoding="utf-8-sig")
    put("focused_transfer_probe.inc", data)
    name = "vk_exec_probe.c"
    src = original(name)
    anchor = "int probe_vkexec(void) {"
    src = one(src, anchor, '#include "focused_transfer_probe.inc"\n\n' + anchor)
    anchor = '    const char *ordered = getenv("NX2NAVI_PROBE_ATTACHMENT_ORDER");'
    src = one(src, anchor, """    const char *copy = getenv("NX2NAVI_PROBE_FOCUSED_TRANSFER");
    if (copy) {
        const int bad = focused_transfer(b, guest, (unsigned)atoi(copy));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
""" + anchor)
    put(name, src)
    src = original("vk_exec.c")
    old = "    return focused_compute_finish_recording(focused_sampler_finish_recording(focus, ex->fence));"
    src = one(src, old, """    extern int focused_transfer_disposition(uint64_t, int);
    return focused_transfer_disposition(ex->fence,
        focused_compute_finish_recording(focused_sampler_finish_recording(focus, ex->fence)));""")
    put("vk_exec.c", src)


def build(parent, assembly, syntax, output):
    device = (DEVICE / "build.py").read_text(encoding="utf-8")
    anchor = '    return device["augment"](out, original, put, replace, payloads)'
    assert device.count(anchor) == 1
    device = device.replace(anchor, '''    controls = device["augment"](out, original, put, replace, payloads)
    augment_transfer(out, original, put, replace, payloads)
    return controls''')
    anchor = '''    src = one(src, "STAGE = FOCUS.parent", "REFERENCE = FOCUS\\nFOCUS, STAGE = HERE, CANDIDATE")'''
    assert device.count(anchor) == 1
    device = device.replace(anchor, anchor + '''
    src = one(src, '    parent = RECIPE["PREVIOUS"] if syntax else STAGE', '    parent = STAGE')
    src = one(src, '    if syntax:\\n        for name in read(syntax_lane',
                   '    verify_assembly(manifest, syntax_lane)\\n    if True:\\n        for name in read(syntax_lane')
''')
    anchor = '"CUT": CUT, "augment": augment'
    assert device.count(anchor) == 1
    device = device.replace(anchor, '"CUT": CUT, "augment": augment, "verify_assembly": verify_assembly')
    anchor = '    env["stage"](HERE / "driver", False, STAGE)'
    assert device.count(anchor) == 1
    device = device.replace(anchor, '    env["stage"](OUTPUT, SYNTAX, ASSEMBLY)')
    env = {"__file__": str(HERE / "stage.py"), "__name__": "copy_native_witness",
           "augment_transfer": augment_transfer, "verify_assembly": verify_assembly, "PARENT": parent,
           "ASSEMBLY": assembly, "SYNTAX": syntax, "OUTPUT": output}
    device = device.replace("STAGE = HERE.parent", "STAGE = PARENT", 1)
    # Device archive retains the existing regression scripts, the fixture runtime and exact source hashes.
    device = device.replace('HERE / "build.py", HERE / "run.py", DEVICE / "build.py",',
                            'HERE / "stage.py", HERE / "run.py", HERE / "transfer.inc", DEVICE / "build.py",', 1)
    exec(compile(device, str(DEVICE / "build.py"), "exec"), env)
    env["main"]()


def verify_assembly(manifest, assembly):
    composition = json.loads((assembly / "composed.json").read_bytes())
    for name, checksum in composition["input_sha256"].items():
        assert checksum == manifest["effective_source_inputs"][name]
    for name, checksum in composition["output_sha256"].items():
        with (assembly / "lane" / name).open("rb") as f:
            assert file_digest(f, "sha256").hexdigest() == checksum


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("parent", type=Path)
    p.add_argument("assembly", type=Path)
    p.add_argument("--syntax", action="store_true")
    p.add_argument("--out", type=Path)
    args = p.parse_args()
    output = args.out.resolve() if args.out else HERE / ("syntax" if args.syntax else "driver")
    if not output.is_relative_to(HERE.parent.resolve(strict=True)):
        p.error("Focused output must remain inside the transfer leaf")
    build(args.parent.resolve(strict=True), args.assembly.resolve(strict=True), args.syntax, output)
