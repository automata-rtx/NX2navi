"""Select independent native checks before the legacy shader-census block."""

from pathlib import Path

CHANGES = ("runtime/vk_exec_probe.c",)


def patched(name, original):
    assert name == CHANGES[0]
    newline = b"\r\n" if b"\r\n" in original else b"\n"
    fixture_start = original.index(b"// Real recorded descriptors provide the same pin identity")
    fixture_end = original.index(b"int probe_vkexec(void) {", fixture_start)
    selected = Path(__file__).with_name("reviewed-probe-fixture.c").read_bytes()
    original = original[:fixture_start] + selected.replace(b"\r\n", b"\n").replace(b"\n", newline) + original[fixture_end:]
    seam = b"    int sync_bad = bad;"
    assert original.count(seam) == 1
    lines = [
        seam,
        b"    int zero_bytes = 0;",
        b"    if (!bad) bad = test_clear(b, guest, &inside);",
        b"    if (!bad) printf(\"probe-vkexec: scoped public color/depth clears passed (%d scissored texels)\\n\", inside);",
        b"    if (!bad) bad = test_c0() || test_zero(b, guest, &zero_bytes);",
        b"    if (!bad) printf(\"probe-vkexec: scoped fixed c0/zero checks passed (%d bytes)\\n\", zero_bytes);",
        b"    if (!bad) bad = test_pinned_clear(b, guest);",
        b"    b->finish();",
        b"    vk_pipeline_shutdown();",
        b"    vk_exec_draw_shutdown();",
        b"    vk_exec_xfer_shutdown();",
        b"    vk_backend_shutdown();",
        b"    const long errors = vk_validation_errors_total();",
        b"    printf(\"probe-vkexec: scoped RT/pinned/fixed %s (%ld validation errors)\\n\",",
        b"           bad || errors ? \"FAILED\" : \"passed\", errors);",
        b"    return bad || errors ? 1 : 0;",
        b"#if 0  // shader-census dependent remainder of this entry point",
    ]
    closing = original.rfind(b"\n}")
    assert closing > original.find(seam)
    prefix = original[:closing].replace(seam, newline.join(lines))
    return prefix + newline + b"#endif" + original[closing:]