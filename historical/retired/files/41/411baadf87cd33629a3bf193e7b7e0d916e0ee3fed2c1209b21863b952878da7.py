"""Select independent native checks before the legacy shader-census block."""

CHANGES = ("runtime/vk_texture.c", "runtime/vk_exec_probe.c")


def patched(name, original):
    if name == CHANGES[0]:
        return trace_texture(original)
    assert name == CHANGES[1]
    newline = b"\r\n" if b"\r\n" in original else b"\n"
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

def trace_texture(original):
    newline = b"\r\n" if b"\r\n" in original else b"\n"
    source = original.replace(b"\r\n", b"\n")
    start = source.index(b"static void texture_source_report_locked(int logical) {")
    stop = source.index(b"static void source_commit(", start)
    block = source[start:stop]
    entry = block.index(b"    if (!e->source_canonical) return;")
    signature = b"static void texture_source_report_entry_locked(const Tex *e) {\n"
    factored = block[:entry] + b"    texture_source_report_entry_locked(e);\n}\n\n"
    trace = signature + block[entry:]
    source = source[:start] + trace + factored + source[stop:]
    check = (b"    if (e && e->source_canonical && !e->pub.gpu_owned && "
             b"(e->source_blocked || !source_permission_current(e))) e=NULL;")
    assert source.count(check) == 1
    instrumented = check.removesuffix(b" e=NULL;") + b" {\n        texture_source_report_entry_locked(e);\n        e=NULL;\n    }"
    return source.replace(check, instrumented).replace(b"\n", newline)