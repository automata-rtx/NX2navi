"""Compose the saved-free real pool-bound depth test from the exact resolved-copy probe."""
from argparse import ArgumentParser
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
PARENT = BUILD / "resource-core-hybrid-transfer-resolved"
REFERENCE = BUILD / "resource-core-hybrid-transfer/focused-native"


def one(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Expected one fixture anchor: {before[:100]}")
    return source.replace(before, after, 1)


def fixture():
    source = (REFERENCE / "transfer.inc").read_text(encoding="utf-8-sig")
    additions = (HERE / "placement.inc").read_text(encoding="utf-8-sig")
    anchor = "static int focused_transfer(const GfxBackend *b, uint8_t *guest, unsigned mode) {"
    source = one(source, anchor, additions + "\n" + anchor)
    source = one(source, "    transfer_probe_default_view = mode == 2;",
                 "    transfer_probe_default_view = mode == 2 || mode == 6;\n    const int placed = mode >= 4;")
    source = one(source, "    if (alias)\n        CHECK(b->pool_init(&other)",
                         "    if (alias || mode == 5)\n        CHECK(b->pool_init(&other)")
    source = one(source, "xi_init_texture(&source, &window, 0x10200,", "xi_init_texture(&source, &window, placed ? 0x10000 : 0x10200,")
    source = one(source, "xi_init_texture(&destination, &window, 0x40200,", "xi_init_texture(&destination, &window, mode == 4 || mode == 6 ? 0x40000 : 0x40200,")
    source = one(source, "alias ? 0x10200 : 0x60200,", "alias ? 0x10200 : placed && mode != 5 ? 0x60000 : 0x60200,")
    source = one(source, "*value = host.mem + 0x10000, *full = host.mem + 0x20000, *old = host.mem + 0x30000;",
                          "*value = host.mem + 0x20000, *full = host.mem + 0x40000, *old = host.mem + 0x60000;")
    source = one(source, "*selected = host.mem + 0x10000, *untouched = host.mem + 0x20000;",
                          "*selected = host.mem + 0x20000, *untouched = host.mem + 0x40000;")
    source = one(source, '    CHECK(copy_scene, "original same-format copy scene handed and completed");',
        '''    CHECK(copy_scene, "original same-format copy scene handed and completed");
    if (placed && fp_locations(&source, &destination, &whole, mode != 5)) return 1;''')
    source = one(source, "        if (ft_check(value, 1, 0)) return 1;",
        '''        if (ft_check(value, 1, 0)) return 1;
        if (mode == 5 && fp_alias(b, &source, &destination, &other, old)) return 1;''')
    source = one(source, "    if (alias) b->pool_fini(&other);",
        '''    if (mode == 6 && fp_remap(b, guest, &window, &physical, &source, old)) return 1;
    if (mode == 5 && fp_reverse(b, &whole, &source, old)) return 1;
    if (alias || mode == 5) b->pool_fini(&other);''')
    source = one(source, "    b->pool_fini(&window);\n    b->pool_fini(&physical);",
                          "    b->pool_fini(&window);\n    if (mode != 6) b->pool_fini(&physical);")
    (HERE / "transfer.inc").write_text(source, encoding="utf-8", newline="\n")


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    output = args.out.resolve() if args.out else HERE / ("syntax" if args.syntax else "driver")
    if not output.is_relative_to(HERE) or (output / "verified-build.json").exists() or any(output.glob("run-*")):
        raise ValueError("Use an unverified output under the private placed-image fixture")
    fixture()
    module = runpy.run_path(str(REFERENCE / "stage.py"))
    build = module["build"]
    state = build.__globals__
    inherited = state["augment_transfer"]

    def augment(out, original, put, one, payloads):
        inherited(out, original, put, one, payloads)
        original.__globals__["UNITS"].add("resource_core_registry.c")
        anchor = "XI_WIDTH = 37, XI_HEIGHT = 23"
        put("focused_plane_attachment.inc", one(original("focused_plane_attachment.inc"), anchor,
                                                "XI_WIDTH = 256, XI_HEIGHT = 64"))
        anchor = '!rt_knob("NATIVE_TRANSFER_TRACE", "0") || frame_step_world_us() < 0'
        xfer = one(original("vk_exec_xfer.c"), anchor, '!rt_knob("NATIVE_TRANSFER_TRACE", "0")')
        fill = "        focused_regular_gpu_fill(ex->fence, dst, &d, n);"
        xfer = one(xfer, fill, fill + """
        if (n == 256 && d.alloc && nvn_gpu_only(dst)) {
            VkMemSpan actual;
            const int exact_native = vk_mem_lookup(dst, n, &actual) && actual.alloc == d.alloc &&
                actual.buffer == d.buffer && actual.alloc_offset == d.alloc_offset;
            rt_log("focused-placement-fill: scene=%llu bytes=%llu address=%#llx buffer=%p actual=%d",
                (unsigned long long)ex->fence, (unsigned long long)n, (unsigned long long)dst, (void *)d.buffer, exact_native);
        }
""")
        put("vk_exec_xfer.c", xfer)

    state.update(HERE=HERE, augment_transfer=augment)
    build(PARENT, STAGE / "provisional-content-75b7499a", args.syntax, output)


if __name__ == "__main__":
    main()
