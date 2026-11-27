"""Compose the independently owned native allocations onto one verified effective checkpoint."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one pinned allocation anchor: {old[:110]}")
    return source.replace(old, new, 1)


def native_calls(source, calls, frees):
    source = one(source, '#include "vk.h"', '#include "vk.h"\n#include "resource_core_vma.h"')
    for old, kind, producer, required in calls:
        call = "resource_core_vma_create_" + kind
        request = f"&(RcVmaRequest){{.producer = {producer}, .required = {required}}}"
        prefix, args = old.split("(", 1)
        sources = args[:-1]
        source = one(source, old, f"{call}({request}, {sources}, NULL)")
    for old in frees:
        source = one(source, old, old.replace("vmaDestroyBuffer", "resource_core_vma_destroy_buffer")
                                      .replace("vmaDestroyImage", "resource_core_vma_destroy_image"))
    return source


def draw(source):
    source = native_calls(source, [
        ("vmaCreateImage(c->vma, &ii, &ia, image, alloc, NULL)", "image", "RC_BUDGET_TEXTURE", 1),
        ("vmaCreateBuffer(c->vma, &bi, &ai, &Z.zbuf, &Z.zalloc, &info)", "buffer", "RC_BUDGET_BUFFER", 1),
        ("vmaCreateBuffer(c->vma, &sbi, &sai, &Z.sink, &Z.sink_alloc, NULL)", "buffer", "RC_BUDGET_BUFFER", 1),
        ("vmaCreateImage(c->vma, &ii, &ia, &img, &a, NULL)", "image", "RC_BUDGET_TEXTURE", 1),
    ], [
        "vmaDestroyImage(c->vma, Z.img[i].image, Z.img[i].alloc)",
        "vmaDestroyImage(c->vma, SD[i].image, SD[i].alloc)",
        "vmaDestroyBuffer(c->vma, Z.zbuf, Z.zalloc)",
        "vmaDestroyBuffer(c->vma, Z.sink, Z.sink_alloc)",
    ])
    marker = "    static struct { uint32_t w, h; VkFormat f; VkImage img; VmaAllocation a; } cache[8];"
    source = one(source, marker + "\n    static int n;\n", "")
    begin = source.index("static VkImage fallback_scratch(")
    end = source.index("\n}\n", begin) + 3
    fallback = source[begin:end]
    fallback = one(fallback, "static VkImage fallback_scratch(VkExec *ex,", "static VkImage fallback_scratch(")
    fallback = one(fallback, "for (int i = 0; i < n; i++)", "for (unsigned i = 0; i < fallback_count; ++i)")
    fallback = one(fallback, "if (n == 8)", "if (fallback_count == 8)")
    fallback = fallback.replace("cache[i]", "fallback_images[i]").replace("cache[n]", "fallback_images[fallback_count]")
    fallback = one(fallback, "    vkCmdPipelineBarrier2(ex->cb, &di);",
        """    // The preparation stays valid if the requesting render part is later abandoned.
    VkCommandBuffer upload = vk_upload_begin();
    vkCmdPipelineBarrier2(upload, &di);
    vk_upload_end();""")
    fallback = one(fallback, "a, n++", "a, fallback_count++")
    source = source[:begin] + fallback + source[end:]
    require_calls = source.count("fallback_scratch(ex, ")
    if not require_calls:
        raise ValueError("No verified fallback scratch consumers")
    source = source.replace("fallback_scratch(ex, ", "fallback_scratch(")
    begin = source.index("    for (int i = 0; i < DV_COUNT; i++) {", source.index("void vk_exec_draw_shutdown("))
    end = source.index("    nvn_hm_clear(&rs_lists", begin)
    images = source[begin:end]
    source = source[:begin] + source[end:]
    begin = source.index("    vkDestroyBufferView(c->device, Z.zview", source.index("void vk_exec_draw_shutdown("))
    end = source.index("\n}\n", begin)
    buffers = source[begin:end]
    source = source[:begin] + "    vk_exec_owned_allocations_shutdown();" + source[end:]
    marker = "void vk_exec_sizes(PerfSizes *s) {"
    source = one(source, marker, """void vk_exec_descriptor_census(uint64_t frame) {
    if (!plat_mutex_trylock(&pool_mt)) return;
    unsigned base = PL.dpool != VK_NULL_HANDLE;
    unsigned overflow = 0;
    for (int i = PL.regular_sets; i < PL.nsets; ++i)
        overflow += PL.overflow[i] != VK_NULL_HANDLE;
    const unsigned sets = (base ? PL.regular_sets : 0) + overflow;
    plat_mutex_unlock(&pool_mt);
    rt_log("resource-core opaque-descriptor-pools frame=%llu handles=%u overflow=%u sets=%u",
           (unsigned long long)frame, base + overflow, overflow, sets);
}

""" + marker)
    marker = "void vk_exec_draw_shutdown(void) {"
    return one(source, marker, """static struct { uint32_t w, h; VkFormat f; VkImage img; VmaAllocation a; } fallback_images[8];
static unsigned fallback_count;

void vk_tonemap_owned_allocations_shutdown(void);

void vk_exec_owned_allocations_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
#if NX2NAVI_TONEMAP_STANDIN
    vk_tonemap_owned_allocations_shutdown();
#endif
    for (unsigned i = 0; i < fallback_count; ++i)
        resource_core_vma_destroy_image(c->vma, fallback_images[i].img, fallback_images[i].a);
    fallback_count = 0;
    if (!Z.ready) return;
""" + images + buffers + "\n}\n\n" + marker)


def exec_state(source):
    source = native_calls(source, [
        ("vmaCreateImage(vk_ctx()->vma, &ci, &ai, &s.img, &s.alloc, NULL)", "image", "RC_BUDGET_TEXTURE", 1),
    ], [])
    marker = "void vk_exec_bc_gone(VkImage image) {"
    return one(source, marker, """void vk_exec_bc_owned_allocations_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    plat_mutex_lock(&bcs_lock);
    while (nbcs) {
        const BcStandIn *old = &bcs[--nbcs];
        resource_core_vma_destroy_image(c->vma, old->img, old->alloc);
    }
    plat_mutex_unlock(&bcs_lock);
}

""" + marker)


def crumbs(source):
    return native_calls(source, [
        ("vmaCreateBuffer(c->vma, &bi, &ai, &buf, &alloc, &info)", "buffer", "RC_BUDGET_BUFFER", 0),
    ], ["vmaDestroyBuffer(c->vma, buf, alloc)"])


def device(source):
    source = one(source, "    vk_crumbs_init(&g_vk);\n", "")
    marker = "        if (create_instance() && pick_device() && create_device()) g_ready = 1, vk_headroom_start(), vk_dlaa_init();"
    return one(source, marker, """        if (create_instance() && pick_device() && create_device()) {
            g_ready = 1;
            vk_headroom_start();
            vk_crumbs_init(&g_vk);
            vk_dlaa_init();
        }""")


def gpa(source):
    source = native_calls(source, [
        ("vmaCreateBuffer(c->vma, &bi, &ai, &G.buf, &G.alloc, &info)", "buffer", "RC_BUDGET_BUFFER", 1),
        ("vmaCreateBuffer(c->vma, &di, &ai, &G.dummy, &G.dummy_alloc, &dinfo)", "buffer", "RC_BUDGET_BUFFER", 1),
        ("vmaCreateBuffer(c->vma, &di, &si, &G.scratch, &G.scratch_alloc, NULL)", "buffer", "RC_BUDGET_BUFFER", 1),
    ], [
        "vmaDestroyBuffer(c->vma, G.buf, G.alloc)",
        "vmaDestroyBuffer(c->vma, G.dummy, G.dummy_alloc)",
        "vmaDestroyBuffer(c->vma, G.scratch, G.scratch_alloc)",
    ])
    source = one(source, "    VmaAllocation alloc, dummy_alloc, scratch_alloc;",
                 "    VmaAllocation alloc, dummy_alloc, scratch_alloc;\n    RcBudgetTicket host_storage;")
    marker = "static int create(void) {"
    begin = source.index(marker)
    end = source.index("\n}\n", begin) + 3
    create = source[begin:end]
    create = one(create, """    G.cpu = calloc(WORDS, 4);
    G.free_recs = malloc(RECS * sizeof *G.free_recs);
    if (!G.cpu || !G.free_recs) return 0;""", """    const uint64_t host_bytes = (uint64_t)WORDS * sizeof *G.cpu + (uint64_t)RECS * sizeof *G.free_recs;
    const RcAdmissionVector host = {.amount = {
        [RC_BUDGET_RAM] = host_bytes,
        [RC_BUDGET_COMMIT] = host_bytes,
    }};
    if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &host, &G.host_storage) != RC_ADMISSION_OK) return 0;
    G.cpu = calloc(WORDS, sizeof *G.cpu);
    G.free_recs = malloc(RECS * sizeof *G.free_recs);
    if (!G.cpu || !G.free_recs) {
        free(G.cpu); free(G.free_recs);
        G.cpu = NULL; G.free_recs = NULL;
        resource_core_budget_cancel(&G.host_storage);
        return 0;
    }
    if (resource_core_budget_materialize(&G.host_storage, &host) != RC_ADMISSION_OK)
        rt_fatal("vk_gpa: host table lost its shared budget reservation");""")
    gpu = create.index("    VkBufferCreateInfo bi")
    create = create[:gpu] + create[gpu:].replace("        return 0;\n", "        goto failed;\n")
    create = one(create, "    return 1;\n}", "    return 1;\n\nfailed:\n    destroy_storage(c);\n    return 0;\n}")
    source = source[:begin] + create + source[end:]
    start = source.index("    resource_core_vma_destroy_buffer(c->vma, G.buf", source.index("void vk_gpa_shutdown"))
    stop = source.index("    memset(&G, 0, sizeof G);", start)
    source = source[:start] + "    destroy_storage(c);\n" + source[stop:]
    return one(source, marker, """static void destroy_storage(VkCtx *c) {
    if (G.buf) resource_core_vma_destroy_buffer(c->vma, G.buf, G.alloc);
    if (G.dummy) resource_core_vma_destroy_buffer(c->vma, G.dummy, G.dummy_alloc);
    if (G.scratch) resource_core_vma_destroy_buffer(c->vma, G.scratch, G.scratch_alloc);
    G.buf = G.dummy = G.scratch = VK_NULL_HANDLE;
    G.alloc = G.dummy_alloc = G.scratch_alloc = NULL;
    G.gpu = NULL;
    free(G.cpu); free(G.free_recs);
    G.cpu = G.free_recs = NULL;
    if (G.host_storage.token.ledger) {
        if (resource_core_budget_retire(&G.host_storage) != RC_ADMISSION_OK ||
            resource_core_budget_destroyed(&G.host_storage) != RC_ADMISSION_OK)
            rt_fatal("vk_gpa: host table budget retirement failed");
    }
}

""" + marker)


def tonemap(source):
    source = one(source, "static int tm_out(VkCommandBuffer cb, uint32_t w, uint32_t h)",
                 "static int tm_out(uint32_t w, uint32_t h)")
    source = one(source, "tm_out(cb, dw, dh)", "tm_out(dw, dh)")
    source = one(source, "    uint32_t ow, oh;",
        """    uint32_t ow, oh, refused_w, refused_h;
    RcVmaDependency retry;""")
    source = one(source, '#include "vk.h"', '#include "vk.h"\n#include "resource_core_vma.h"')
    source = one(source, "    if (TM.out) vk_defer_view(TM.out_view), vk_defer_image(TM.out, TM.out_alloc), TM.out = VK_NULL_HANDLE;",
                 "    VkImage image;\n    VmaAllocation allocation;\n    VkImageView view;")
    source = one(source, "    if (vmaCreateImage(c->vma, &ii, &ai, &TM.out, &TM.out_alloc, NULL) != VK_SUCCESS) return TM.out = VK_NULL_HANDLE, 0;",
        """    if (TM.retry.selected && TM.refused_w == w && TM.refused_h == h) {
        RcBudgetReadiness current;
        resource_core_budget_readiness(0, &current);
        if (!resource_core_vma_dependency_ready(&TM.retry, &current)) return 0;
    }
    TM.retry = (RcVmaDependency){0};
    const RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 0, .dependency = &TM.retry};
    const VkResult result = resource_core_vma_create_image(&request, c->vma, &ii, &ai, &image, &allocation, NULL, NULL);
    if (result != VK_SUCCESS) {
        TM.refused_w = w;
        TM.refused_h = h;
        if (result != VK_NOT_READY) TM.retry = (RcVmaDependency){0};
        return 0;
    }
    TM.retry = (RcVmaDependency){0};""")
    source = one(source, ".image = TM.out,\n", ".image = image,\n")
    source = one(source, """    if (vkCreateImageView(c->device, &vi, NULL, &TM.out_view) != VK_SUCCESS) {
        vmaDestroyImage(c->vma, TM.out, TM.out_alloc);
        return TM.out = VK_NULL_HANDLE, 0;
    }""", """    if (vkCreateImageView(c->device, &vi, NULL, &view) != VK_SUCCESS) {
        resource_core_vma_destroy_image(c->vma, image, allocation);
        return 0;
    }""")
    source = one(source, ".image = TM.out, .subresourceRange", ".image = image, .subresourceRange")
    source = one(source, "    vkCmdPipelineBarrier2(cb, &d);\n    TM.ow",
        """    // The image layout is prepared in the upload prefix even if this render part is abandoned.
    VkCommandBuffer upload = vk_upload_begin();
    vkCmdPipelineBarrier2(upload, &d);
    vk_upload_end();
    TM.ow""")
    source = one(source, "    TM.ow = w, TM.oh = h;\n", """    if (TM.out) {
        vk_defer_view(TM.out_view);
        vk_defer_image(TM.out, TM.out_alloc);
    }
    TM.out = image;
    TM.out_alloc = allocation;
    TM.out_view = view;
    TM.ow = w;
    TM.oh = h;
""")
    return source + """
void vk_tonemap_owned_allocations_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    for (int i = 0; i < TM.nviews; ++i) vkDestroyImageView(c->device, TM.views[i].view, NULL);
    if (TM.out_view) vkDestroyImageView(c->device, TM.out_view, NULL);
    if (TM.out) resource_core_vma_destroy_image(c->vma, TM.out, TM.out_alloc);
    if (TM.pipe) vkDestroyPipeline(c->device, TM.pipe, NULL);
    if (TM.sampler) vkDestroySampler(c->device, TM.sampler, NULL);
    if (TM.layout) vkDestroyPipelineLayout(c->device, TM.layout, NULL);
    if (TM.dsl) vkDestroyDescriptorSetLayout(c->device, TM.dsl, NULL);
    memset(&TM, 0, sizeof TM);
}
"""


def memory(source):
    marker = "void vk_mem_census(uint64_t frame) {"
    source = one(source, marker, "void vk_exec_descriptor_census(uint64_t frame);\n\n" + marker)
    marker = "    uint64_t total[4] = {0}, count[4] = {0};"
    source = one(source, marker, marker + """
    uint64_t imported_handles = 0, covered_import_bytes = 0, through = 0;""")
    marker = "        total[r->kind] += r->size, count[r->kind]++;"
    source = one(source, marker, marker + """
        if (r->kind != POOL_IMPORT || !r->mem || r->smap || r->import_hi <= r->import_lo) continue;
        imported_handles++;
        // All direct imports use the same device alignment. Their rounded lows keep pool-index order.
        const uint64_t start = r->import_lo > through ? r->import_lo : through;
        if (r->import_hi > start) covered_import_bytes += r->import_hi - start;
        if (r->import_hi > through) through = r->import_hi;""")
    marker = "    static const char *const kinds[] ="
    source = one(source, marker, """    rt_log("resource-core external-import-coverage frame=%llu handles=%llu covered_va_bytes=%llu",
           (unsigned long long)frame, (unsigned long long)imported_handles,
           (unsigned long long)covered_import_bytes);
    vk_exec_descriptor_census(frame);
""" + marker)
    marker = "void vk_mem_shutdown(void) {"
    source = one(source, marker, """void vk_exec_owned_allocations_shutdown(void);
void vk_exec_bc_owned_allocations_shutdown(void);

""" + marker)
    return one(source, "    vk_texture_shutdown();\n", """    vk_exec_owned_allocations_shutdown();
    vk_texture_shutdown();
    vk_exec_bc_owned_allocations_shutdown();
""")


def compose(parent, output):
    manifest_file = parent / "input-manifest.json"
    proof = json.loads((parent / "verified-build.json").read_bytes())
    manifest = json.loads(manifest_file.read_bytes())
    source_zip = parent / "source-overlay.zip"
    assert sha256(manifest_file.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
    assert sha256(source_zip.read_bytes()).hexdigest() == proof["archive_sha256"]
    pure = next(parent.glob("baseline-*"))
    transforms = {
        "vk_crumbs.c": crumbs, "vk_device.c": device, "vk_exec.c": exec_state,
        "vk_exec_draw.c": draw, "vk_gpa.c": gpa, "vk_memory.c": memory, "vk_tonemap.c": tonemap,
    }
    before, after = {}, {}
    with ZipFile(source_zip) as archive:
        for name, transform in transforms.items():
            relative = "runtime/" + name
            raw = archive.read(relative) if relative in manifest["source_overlay"] else (pure / relative).read_bytes()
            before[relative] = sha256(raw).hexdigest()
            assert before[relative] == manifest["effective_source_inputs"][relative]
            content = transform(raw.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
            after[relative] = sha256(content).hexdigest()
            dest = output / "lane" / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(content)
    (output / "lane.json").write_text(json.dumps({"files": sorted(after), "layout_changes": False}, indent=2) + "\n")
    (output / "composed.json").write_text(json.dumps({
        "parent": proof["sha256"], "parent_archive": proof["archive_sha256"], "input_sha256": before, "output_sha256": after,
    }, indent=2) + "\n")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("parent", type=Path)
    ap.add_argument("--output", type=Path, default=HERE)
    args = ap.parse_args()
    compose(args.parent.resolve(strict=True), args.output)

