"""Reviewed probe-only additions for one exact archived source checkpoint."""
from pathlib import Path

CHANGES = {
    "runtime/vk_texture.c": [(
        "// WriteTexels: a mirrored texture gets the texels",
        """// Diagnostic read of the already-selected native image, without acquiring new bytes or changing authority.
int vk_texture_probe_selected_read(const tex_t *t, const NVNcopyRegion *r, uint8_t *dst,
                                   uint64_t row, uint64_t plane) {
    Region g;
    if (!region_of(t, NULL, r, row, plane, &g)) return 0;
    lock();
    TexKey key;
    make_key(t, &key);
    Tex *e = nvn_hm_get(&by_key, &key);
    int exact = e && e->t.serial == t->serial && e->pub.image;
    if (exact)
        rt_log("probe target: image %p serial %llu mirrored %d gpu_owned %d dirty %d last writer %llu",
               (void *)e->pub.image, (unsigned long long)e->t.serial, e->pub.mirrored, e->pub.gpu_owned,
               e->gpu_dirty, (unsigned long long)e->wr_fence);
    int read = exact && image_texels(e, &g, r, dst, 0);
    unlock();
    return read;
}

// WriteTexels: a mirrored texture gets the texels""",
    )],
    "runtime/vk_exec_probe.c": [(
        "    const uint8_t out_b[4] = {to_byte(0.2f)",
        """    extern int vk_texture_probe_selected_read(const tex_t *, const NVNcopyRegion *, uint8_t *, uint64_t, uint64_t);
    static uint32_t gpu_px[TEX_W * TEX_H];
    static float gpu_depth[TEX_W * TEX_H];
    int exact_color = vk_texture_probe_selected_read(&color, &r, (uint8_t *)gpu_px, TEX_W * 4, sizeof gpu_px);
    int exact_depth = vk_texture_probe_selected_read(&depth, &r, (uint8_t *)gpu_depth, TEX_W * 4, sizeof gpu_depth);
    int inner = SC_Y * TEX_W + SC_X;
    printf("native clear compare: color exact %d public %08x/%08x native %08x/%08x; depth exact %d public %g/%g native %g/%g\\n",
           exact_color, px[0], px[inner], gpu_px[0], gpu_px[inner], exact_depth,
           dpx[0], dpx[inner], gpu_depth[0], gpu_depth[inner]);
    const uint8_t out_b[4] = {to_byte(0.2f)""",
    ), (
        "    int sync_bad = bad;\n    if (!bad) bad = test_clear(b, guest, &inside);",
        """    int sync_bad = bad;
    const char *lane = cfg_get("NX2NAVI_NATIVE_PROBE_LANE");
    if (lane && !strcmp(lane, "pinned")) {
        if (!bad) bad = test_pinned_clear(b, guest);
        printf("native pinned compare: fixed draw resources ready %d\\n", vk_exec_draw_fixed_ready());
        int fixed_zero = 0;
        if (!bad) bad = test_c0() || test_zero(b, guest, &fixed_zero);
        if (!bad) printf("native fixed/c0: %d zero texture bytes with live native fixed resources\\n", fixed_zero);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        printf("native pinned/fixed diagnostic %s\\n", bad ? "failed" : "passed");
        return bad;
    }
    if (!bad) bad = test_clear(b, guest, &inside);""",
    )]
}

def patched(path: str, original: bytes) -> bytes:
    ending = "\r\n" if b"\r\n" in original else "\n"
    revised = original
    for before, after in CHANGES[path]:
        before = before.replace("\n", ending).encode()
        after = after.replace("\n", ending).encode()
        if revised.count(before) != 1:
            raise RuntimeError(f"Unexpected probe patch boundary in {path}")
        revised = revised.replace(before, after)
    return revised
