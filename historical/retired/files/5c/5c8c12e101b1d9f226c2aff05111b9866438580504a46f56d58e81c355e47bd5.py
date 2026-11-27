CHANGES = ("runtime/vk_exec_probe.c",)

def patched(name, original):
    assert name == CHANGES[0]
    newline = b"\r\n" if b"\r\n" in original else b"\n"
    seam = b"    if (bc_only) {" + newline + b"        bad = test_bc_pass(b, guest);"
    assert original.count(seam) == 1
    start = original.index(seam)
    patch = r'''
    // A probe-only selection for graphics providers independent of the old shader-census format.
    {
        bad = test_sync(b, guest, &first, &last);
        if (!bad) bad = test_clear(b, guest, &inside);
        if (!bad) printf("probe-vkexec: scoped public color/depth clears passed (%d scissored texels)\n", inside);
        if (!bad) bad = test_c0() || test_zero(b, guest, &zero_bytes);
        if (!bad) printf("probe-vkexec: scoped fixed c0/zero checks passed (%d bytes)\n", zero_bytes);
        if (!bad) bad = test_pinned_clear(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        const long errors = vk_validation_errors_total();
        printf("probe-vkexec: scoped RT/pinned/fixed %s (%ld validation errors)\n",
               bad || errors ? "FAILED" : "passed", errors);
        return bad || errors ? 1 : 0;
    }
'''[1:]
    return original[:start] + patch.encode().replace(b"\n", newline) + original[start:]

