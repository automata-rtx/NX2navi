import sys
"""Stage only the reviewed draw fallback regions for syntax/fixture development."""
import difflib
from pathlib import Path

out = Path(__file__).resolve().parent
original = ((Path(sys.argv[1]) if len(sys.argv) > 1 else Path.cwd()) / "runtime/vk_exec_draw.c").read_text()
stock = (out / "vk_exec_draw-storage-draft.c").read_text()
part = (out / "twin-prerequisite.cpart").read_text().split("\n", 1)[1]
a = stock.index("#define TWINS 8")
b = stock.index("// The image descriptor of slot h;", a)
format_impl = stock[stock.index("static VkFormat twin_format(", a):stock.index("static void twins_release(VkCtx *c) {", a)]
s = stock[:a] + format_impl + part.strip() + "\n\n" + stock[b:]
a = s.index("    if (!twin_dispatch || storage || separate || !h || !(r->type & 0x400)) return;")
b = s.index("\n}", a)
s = s[:a] + s[b:]
def replace_once(old, new):
    global s
    if s.count(old) != 1:
        raise RuntimeError(f"Non-unique anchor {old[:60]}")
    s = s.replace(old, new)
replace_once("    TextureImagePublication *images; // exact sampled images retained by this descriptor-packet completion owner",
             "    struct TwinUse *compare_uses;\n    TextureImagePublication *images; // exact sampled images retained by this descriptor-packet completion owner")
replace_once("static void cb_finish(CbRes *r, int completed, int may_have_executed) {",
             "static void twin_use_release(struct TwinUse *use);\n\nstatic void cb_finish(CbRes *r, int completed, int may_have_executed) {")
replace_once("    vk_texture_publication_release(r->images);", "    twin_use_release(r->compare_uses);\n    vk_texture_publication_release(r->images);")
replace_once("static _Thread_local int twin_dispatch;", """static _Thread_local int twin_dispatch;
static void twin_capture_view(const VkTexImage *, const view_t *, int, uint64_t, const GfxShaderRes *,
                              VkTextureReadKey, int, VkDescriptorImageInfo *);
static int twin_compare_resource(const GfxShaderRes *resource) {
    VkImageViewType type = res_view_type(resource->type);
    return (resource->type & 0x400) && !resource->separate &&
        (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
}""")
replace_once("            if (r->exact || vk_dlaa_swap_img || twin_dispatch || ex->dc->mo_ovr_on) flags |= VK_TEXTURE_READ_FORCE_COMPAT;",
             "            if (r->exact || vk_dlaa_swap_img || (twin_dispatch && !twin_compare_resource(r)) || ex->dc->mo_ovr_on)\n"
             "                flags |= VK_TEXTURE_READ_FORCE_COMPAT;")
replace_once("        if (view && !storage && !historical) {",
             "        if (view && !storage && *image == img->image)\n"
             "            twin_capture_view(img, &v, hv, h, r, key, historical, out);\n"
             "        if (view && !storage && !historical) {")
replace_once("static void twin_bind_cleanup(TwinPlan **plan) {", """static int twin_may_bind(const VkPipeInfo *info) {
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (binding->kind != GFX_RES_TEX || binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) continue;
        if (twin_compare_resource(binding->res)) return 1;
    }
    return 0;
}

static void twin_bind_cleanup(TwinPlan **plan) {""")
replace_once("static void bind_resources(VkExec *ex, const VkPipeInfo *info) {\n    if (vk_exec_recording_failed()) return;",
             """static void bind_resources(VkExec *ex, const VkPipeInfo *info) {
    if (vk_exec_recording_failed()) return;
    int compare = twin_dispatch && twin_may_bind(info);
    TwinPlan *twins_to_prepare __attribute__((cleanup(twin_bind_cleanup))) = NULL;
    if (compare) twin_capture = &twins_to_prepare;""")
replace_once("    int exact_inputs=graphics_samples_active() || vk_texture_registration_scope_token()!=0 ||",
             "    int exact_inputs=compare || graphics_samples_active() || vk_texture_registration_scope_token()!=0 ||")
replace_once("    // Acquire native-owner and actual-batch holds before installing any descriptor bytes.",
             """    if (!twin_plan_record(ex, twins_to_prepare)) {
        binding_manifest_cancel(ex);
        PC_END(cx, prep_bind_start);
        return;
    }
    // Acquire native-owner and actual-batch holds before installing any descriptor bytes.""")
replace_once("static void twins_release(VkCtx *c);", """static void twins_release(VkCtx *c);

void vk_exec_draw_fallback_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c || vk_device_is_lost()) return;
    twins_release(c);
    storage_standins_shutdown(c);
}""")
replace_once("    twins_release(c);\n    storage_standins_shutdown(c);\n    nvn_hm_clear",
             "    vk_exec_draw_fallback_shutdown();\n    nvn_hm_clear")
replace_once("    if (!vk_exec_gpa_dispatch_binding(ex, cs, p, info, d->ind, &ip, repeatable, dispatch_current != NULL)) return;\n",
    """    if (!vk_exec_gpa_dispatch_binding(ex, cs, p, info, d->ind, &ip, repeatable, dispatch_current != NULL)) return;
    TwinIndirectReceipt indirect __attribute__((cleanup(twin_indirect_end))) = {0};
    if (twin_may_bind(info)) {
        indirect.selected = ip;
        indirect.capture = vk_mem_span_capture(d->ind, sizeof(VkDispatchIndirectCommand), &ip);
        twin_indirect = &indirect;
    }
""")
replace_once("        view = storage ? storage_dummy(di, r->format) : Z.img[di].view;",
    """        view = storage ? storage_dummy(di, r->format) : Z.img[di].view;
        if (!view && storage) {
            vk_exec_required_graphics_unavailable(ex, 0, "typed storage stand-in is unavailable");
            return 0;
        }""")
replace_once("            choice->descriptor=(VkDescriptorImageInfo){VK_NULL_HANDLE,\n                view?view:storage_dummy(dummy_index(res_view_type(r->type),(r->type&0x200)!=0),r->format),\n                VK_IMAGE_LAYOUT_GENERAL};",
    """            VkImageView selected_view = view ? view :
                storage_dummy(dummy_index(res_view_type(r->type), (r->type & 0x200) != 0), r->format);
            if (!selected_view) {
                vk_exec_required_graphics_unavailable(ex, 0, "typed storage stand-in is unavailable");
                goto done;
            }
            choice->descriptor = (VkDescriptorImageInfo){VK_NULL_HANDLE, selected_view, VK_IMAGE_LAYOUT_GENERAL};""")
replace_once("            c->image.image=VK_NULL_HANDLE;fixed_require();view=storage_dummy(dummy_index(res_view_type(r->type),(r->type&0x200)!=0),r->format);",
    """            c->image.image = VK_NULL_HANDLE;
            fixed_require();
            view = storage_dummy(dummy_index(res_view_type(r->type), (r->type & 0x200) != 0), r->format);
            if (!view) {
                vk_exec_required_graphics_unavailable(ex, d->opcode, "typed storage stand-in is unavailable");
                break;
            }""")
(out / "vk_exec_draw-fallback-draft.c").write_bytes(s.encode())
(out / "draw-fallback.partial.patch").write_text("".join(difflib.unified_diff(
    original.splitlines(True), s.splitlines(True), "a/runtime/vk_exec_draw.c", "b/runtime/vk_exec_draw.c")))
